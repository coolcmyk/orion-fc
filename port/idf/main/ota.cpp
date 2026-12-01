#include "ota.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cstring>

#include "Model.hpp"
#include "Connect/Cli.hpp"
#include "Stream/ReadWritable.hpp"
#include "bootloader_random.h"
#include "esp_app_desc.h"
#include "esp_attr.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mbedtls/md.h"
#include "mbedtls/sha256.h"
#include "nvs.h"
#include "sdkconfig.h"
#include "wifi_bridge.h"

extern "C" {
#include "mbedtls/constant_time.h"
}

namespace {

constexpr char TAG[] = "orion_ota";

// CLI over the OTA transport: the MSP TCP listener can die, the HTTP server keeps
// running, so bench commands (motor test, PID set) stay reachable either way.
class MemoryStream : public Espfc::Stream::ReadWritable {
public:
  void begin(const Hal::SerialDeviceConfig &) override {}
  void updateBaudRate(int) override {}
  int available() override { return 0; }
  int read() override { return -1; }
  size_t readMany(uint8_t *, size_t) override { return 0; }
  int peek() override { return -1; }
  size_t write(uint8_t c) override { out.push_back(char(c)); return 1; }
  size_t write(const uint8_t *data, size_t len) override {
    out.append(reinterpret_cast<const char *>(data), len);
    return len;
  }
  int availableForWrite() override { return 512; }
  void flush() override {}
  bool isTxFifoEmpty() override { return true; }
  std::string out;
};

Espfc::Model *cliModel = nullptr;
Espfc::Connect::Cli *cliInstance = nullptr;
constexpr int SERVER_PORT = 8266;
constexpr int64_t SECOND = 1000000;
constexpr TickType_t MAINTENANCE_IDLE_TICKS = pdMS_TO_TICKS(120000);
constexpr size_t MAX_CHUNK_SIZE = 32768;
constexpr size_t CHECKPOINT_INTERVAL = 32768;
constexpr char CHECKPOINT_NAMESPACE[] = "orion_ota";
constexpr char CHECKPOINT_KEY[] = "upload_v1";
constexpr int64_t UPLOAD_TIMEOUT = 120 * SECOND;
constexpr uint32_t MAINTENANCE_MAGIC = 0x4f544150;

using Digest = std::array<unsigned char, 32>;
using HexDigest = std::array<char, 65>;

enum class Prepare { Idle, Requested, Accepted, Rejected };
enum class Upload { Idle, Receiving, Expired };

RTC_NOINIT_ATTR uint32_t maintenanceMarker;
bool maintenance = false;
std::atomic<bool> pendingBoot{false};
std::atomic<Prepare> prepare{Prepare::Idle};
std::atomic<Upload> upload{Upload::Idle};
Digest key{};
HexDigest challenge{};
std::atomic<TickType_t> lastProgress{0};

struct ChunkTransfer {
  esp_ota_handle_t handle{};
  size_t offset{};
  size_t total{};
  size_t checkpoint{};
  Digest expected{};
  mbedtls_sha256_context sha{};
};

ChunkTransfer transfer{};
std::array<unsigned char, MAX_CHUNK_SIZE> chunkBuffer{};

int hexValue(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  return -1;
}

bool decodeHex(const char* hex, Digest& out) {
  if (std::strlen(hex) != out.size() * 2) return false;
  for (size_t i = 0; i < out.size(); ++i) {
    const int hi = hexValue(hex[2 * i]);
    const int lo = hexValue(hex[2 * i + 1]);
    if (hi < 0 || lo < 0) return false;
    out[i] = (hi << 4) | lo;
  }
  return true;
}

HexDigest encodeHex(const unsigned char* bytes) {
  constexpr char hex[] = "0123456789abcdef";
  HexDigest encoded{};
  for (size_t i = 0; i < Digest{}.size(); ++i) {
    encoded[2 * i] = hex[bytes[i] >> 4];
    encoded[2 * i + 1] = hex[bytes[i] & 15];
  }
  return encoded;
}

void refreshChallenge() {
  Digest next{};
  const auto* sha256 = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
  const auto* current = reinterpret_cast<const unsigned char*>(challenge.data());
  if (!sha256 || mbedtls_md_hmac(sha256, key.data(), key.size(), current, next.size() * 2, next.data()) != 0) {
    challenge = {};
    return;
  }
  challenge = encodeHex(next.data());
}

bool authenticate(httpd_req_t* req, const char* operation, const char* details = nullptr, bool consume = true) {
  HexDigest header{};
  Digest supplied{};
  if (!challenge[0] ||
      httpd_req_get_hdr_value_str(req, "X-Orion-Auth", header.data(), header.size()) != ESP_OK ||
      !decodeHex(header.data(), supplied)) {
    return false;
  }

  char message[240]{};
  const int size = std::snprintf(message, sizeof(message), "%s:%s%s%s", operation, challenge.data(),
                                 details ? ":" : "", details ? details : "");
  Digest expected{};
  const auto* sha256 = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
  const auto* bytes = reinterpret_cast<const unsigned char*>(message);
  if (!sha256 || size < 0 || static_cast<size_t>(size) >= sizeof(message) ||
      mbedtls_md_hmac(sha256, key.data(), key.size(), bytes, size, expected.data()) != 0 ||
      mbedtls_ct_memcmp(expected.data(), supplied.data(), supplied.size()) != 0) {
    return false;
  }
  if (consume) refreshChallenge();
  return true;
}

esp_err_t reject(httpd_req_t* req, const char* status, const char* message) {
  httpd_resp_set_status(req, status);
  httpd_resp_set_hdr(req, "Connection", "close");
  httpd_resp_sendstr(req, message);
  return ESP_FAIL;
}

esp_err_t showChallenge(httpd_req_t* req) {
  if (!challenge[0]) return reject(req, "503 Service Unavailable", "OTA challenge unavailable");
  const auto image = encodeHex(esp_app_get_description()->app_elf_sha256);
  const char* mode = maintenance ? "maintenance" : pendingBoot.load() ? "pending" : "run";
  char response[sizeof("maintenance ") + 64 + 1 + 64]{};
  std::snprintf(response, sizeof(response), "%s %s %s", mode, challenge.data(), image.data());
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_sendstr(req, response);
}

esp_err_t requestMaintenance(httpd_req_t* req) {
  if (maintenance || pendingBoot.load()) {
    return reject(req, "409 Conflict", "Controller is in maintenance mode or confirming its boot");
  }
  if (req->content_len != 0) return reject(req, "400 Bad Request", "Expected an empty request");
  if (!authenticate(req, "prepare")) return reject(req, "401 Unauthorized", "Invalid OTA authorization");

  prepare.store(Prepare::Requested);
  const int64_t deadline = esp_timer_get_time() + SECOND;
  while (prepare.load() == Prepare::Requested && esp_timer_get_time() < deadline) {
    vTaskDelay(1);
  }

  auto requested = Prepare::Requested;
  if (prepare.compare_exchange_strong(requested, Prepare::Idle)) {
    return reject(req, "503 Service Unavailable", "Flight controller did not acknowledge the request");
  }
  if (prepare.load() != Prepare::Accepted) {
    prepare.store(Prepare::Idle);
    return reject(req, "409 Conflict", "Disarm and stop motor tests before updating");
  }

  httpd_resp_set_status(req, "202 Accepted");
  httpd_resp_sendstr(req, "Restarting in OTA maintenance mode");
  maintenanceMarker = MAINTENANCE_MAGIC;
  vTaskDelay(pdMS_TO_TICKS(200));
  esp_restart();
}

esp_err_t finishImage(esp_ota_handle_t handle, const esp_partition_t* target) {
  esp_err_t status = esp_ota_end(handle);
  if (status != ESP_OK) return status;
  esp_app_desc_t description{};
  status = esp_ota_get_partition_description(target, &description);
  if (status != ESP_OK) return status;
  if (std::strncmp(description.project_name, esp_app_get_description()->project_name,
                   sizeof(description.project_name)) != 0) {
    return ESP_ERR_INVALID_ARG;
  }
  return esp_ota_set_boot_partition(target);
}

esp_err_t writeImage(httpd_req_t* req, const esp_partition_t* target, const Digest& expected) {
  esp_ota_handle_t handle{};
  esp_err_t status = esp_ota_begin(target, OTA_WITH_SEQUENTIAL_WRITES, &handle);
  if (status != ESP_OK) return status;

  unsigned char buffer[2048];
  mbedtls_sha256_context sha256;
  mbedtls_sha256_init(&sha256);
  status = mbedtls_sha256_starts(&sha256, 0) == 0 ? ESP_OK : ESP_FAIL;
  const int64_t deadline = esp_timer_get_time() + UPLOAD_TIMEOUT;
  size_t remaining = req->content_len;
  while (status == ESP_OK && remaining != 0) {
    if (esp_timer_get_time() >= deadline) {
      status = ESP_ERR_TIMEOUT;
      break;
    }
    const int size = httpd_req_recv(req, reinterpret_cast<char*>(buffer), std::min(remaining, sizeof(buffer)));
    if (size <= 0) {
      status = size == HTTPD_SOCK_ERR_TIMEOUT ? ESP_ERR_TIMEOUT : ESP_FAIL;
      break;
    }
    if (mbedtls_sha256_update(&sha256, buffer, size) != 0) {
      status = ESP_FAIL;
      break;
    }
    status = esp_ota_write(handle, buffer, size);
    remaining -= size;
  }

  Digest actual{};
  if (status == ESP_OK &&
      (mbedtls_sha256_finish(&sha256, actual.data()) != 0 || actual != expected)) {
    status = ESP_ERR_INVALID_CRC;
  }
  mbedtls_sha256_free(&sha256);
  if (status != ESP_OK) {
    esp_ota_abort(handle);
    return status;
  }

  return finishImage(handle, target);
}

esp_err_t uploadFirmware(httpd_req_t* req) {
  if (transfer.total) return reject(req, "409 Conflict", "A chunked update is in progress");
  if (!maintenance) return reject(req, "409 Conflict", "Enter OTA maintenance mode first");

  const auto* target = esp_ota_get_next_update_partition(nullptr);
  if (!target) return reject(req, "503 Service Unavailable", "OTA partition unavailable");
  if (req->content_len == 0 || req->content_len > target->size) {
    return reject(req, "413 Content Too Large", "Firmware image size does not fit the OTA partition");
  }

  HexDigest imageHash{};
  Digest expected{};
  if (httpd_req_get_hdr_value_str(req, "X-Orion-SHA256", imageHash.data(), imageHash.size()) != ESP_OK ||
      !decodeHex(imageHash.data(), expected)) {
    return reject(req, "400 Bad Request", "Expected X-Orion-SHA256");
  }
  if (!authenticate(req, "firmware", imageHash.data())) {
    return reject(req, "401 Unauthorized", "Invalid OTA authorization");
  }

  auto idle = Upload::Idle;
  if (!upload.compare_exchange_strong(idle, Upload::Receiving)) {
    return reject(req, "409 Conflict", "OTA maintenance window expired");
  }

  const esp_err_t status = writeImage(req, target, expected);
  if (status != ESP_OK) {
    ESP_LOGW(TAG, "Firmware upload rejected: %s", esp_err_to_name(status));
    upload.store(Upload::Idle);
    return reject(req, "400 Bad Request", "Firmware upload failed validation or did not finish");
  }

  httpd_resp_sendstr(req, "Firmware accepted. Rebooting.");
  vTaskDelay(pdMS_TO_TICKS(200));
  esp_restart();
}


bool sizeHeader(httpd_req_t* req, const char* name, size_t& out) {
  char value[10]{};
  if (httpd_req_get_hdr_value_str(req, name, value, sizeof(value)) != ESP_OK || !value[0]) return false;
  for (const char* digit = value; *digit; ++digit) {
    if (*digit < '0' || *digit > '9') return false;
  }
  out = std::strtoul(value, nullptr, 10);
  return true;
}

esp_err_t showProgress(httpd_req_t* req) {
  const auto digest = encodeHex(transfer.expected.data());
  char value[100]{};
  std::snprintf(value, sizeof(value), "%zu %zu %s", transfer.offset, transfer.total, digest.data());
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_sendstr(req, value);
}

void clearTransfer(bool abort) {
  if (abort) esp_ota_abort(transfer.handle);
  mbedtls_sha256_free(&transfer.sha);
  transfer = {};
}

struct Checkpoint {
  uint32_t address;
  uint32_t total;
  uint32_t offset;
  Digest expected;
};

esp_err_t saveCheckpoint(const Checkpoint* checkpoint) {
  nvs_handle_t nvs{};
  auto status = nvs_open(CHECKPOINT_NAMESPACE, NVS_READWRITE, &nvs);
  if (status != ESP_OK) return status;
  status = checkpoint ? nvs_set_blob(nvs, CHECKPOINT_KEY, checkpoint, sizeof(*checkpoint))
                      : nvs_erase_key(nvs, CHECKPOINT_KEY);
  if (!checkpoint && status == ESP_ERR_NVS_NOT_FOUND) status = ESP_OK;
  if (status == ESP_OK) status = nvs_commit(nvs);
  nvs_close(nvs);
  return status;
}

void restoreCheckpoint() {
  const auto* target = esp_ota_get_next_update_partition(nullptr);
  nvs_handle_t nvs{};
  if (!target || nvs_open(CHECKPOINT_NAMESPACE, NVS_READONLY, &nvs) != ESP_OK) return;
  Checkpoint checkpoint{};
  size_t length = sizeof(checkpoint);
  const auto read = nvs_get_blob(nvs, CHECKPOINT_KEY, &checkpoint, &length);
  nvs_close(nvs);
  if (read != ESP_OK || length != sizeof(checkpoint) || checkpoint.address != target->address ||
      !checkpoint.offset || checkpoint.offset >= checkpoint.total || checkpoint.total > target->size ||
      checkpoint.offset % target->erase_size != 0) {
    return;
  }

  if (esp_ota_resume(target, OTA_WITH_SEQUENTIAL_WRITES, checkpoint.offset, &transfer.handle) != ESP_OK) return;

  mbedtls_sha256_init(&transfer.sha);
  if (mbedtls_sha256_starts(&transfer.sha, 0) != 0) {
    clearTransfer(true);
    return;
  }
  for (size_t offset = 0; offset < checkpoint.offset;) {
    const size_t size = std::min<size_t>(chunkBuffer.size(), checkpoint.offset - offset);
    if (esp_partition_read(target, offset, chunkBuffer.data(), size) != ESP_OK ||
        mbedtls_sha256_update(&transfer.sha, chunkBuffer.data(), size) != 0) {
      clearTransfer(true);
      return;
    }
    offset += size;
  }

  transfer.offset = transfer.checkpoint = checkpoint.offset;
  transfer.total = checkpoint.total;
  transfer.expected = checkpoint.expected;
  ESP_LOGI(TAG, "Restored OTA checkpoint at %zu bytes", transfer.offset);
}


esp_err_t receiveChunk(httpd_req_t* req) {
  if (!maintenance) return reject(req, "409 Conflict", "Enter OTA maintenance mode first");
  const auto* target = esp_ota_get_next_update_partition(nullptr);
  size_t offset{};
  size_t total{};
  const size_t size = req->content_len;
  if (!target || !sizeHeader(req, "X-Orion-Offset", offset) || !sizeHeader(req, "X-Orion-Size", total) ||
      total > target->size || offset >= total || !size || size > MAX_CHUNK_SIZE || size > total - offset) {
    // Read the body before closing; otherwise the socket is reset mid-send and the
    // client never sees which limit it hit.
    unsigned char discard[1024];
    size_t unread = req->content_len;
    const int64_t drainDeadline = esp_timer_get_time() + 3 * SECOND / 1000;
    while (unread && esp_timer_get_time() < drainDeadline) {
      const int got = httpd_req_recv(req, reinterpret_cast<char*>(discard),
                                     std::min(unread, sizeof(discard)));
      if (got <= 0) break;
      unread -= got;
    }
    return reject(req, "400 Bad Request", "Invalid firmware chunk range");
  }

  HexDigest imageHash{};
  HexDigest chunkHash{};
  Digest expectedImage{};
  Digest expectedChunk{};
  if (httpd_req_get_hdr_value_str(req, "X-Orion-SHA256", imageHash.data(), imageHash.size()) != ESP_OK ||
      httpd_req_get_hdr_value_str(req, "X-Orion-Chunk-SHA256", chunkHash.data(), chunkHash.size()) != ESP_OK ||
      !decodeHex(imageHash.data(), expectedImage) || !decodeHex(chunkHash.data(), expectedChunk)) {
    return reject(req, "400 Bad Request", "Invalid firmware digest");
  }

  char details[162]{};
  std::snprintf(details, sizeof(details), "%s:%zu:%zu:%zu:%s", imageHash.data(), total, offset, size, chunkHash.data());
  if (!authenticate(req, "chunk", details, false)) {
    return reject(req, "401 Unauthorized", "Invalid OTA authorization");
  }

  const bool replace = offset == 0 && transfer.total &&
                       (transfer.total != total || transfer.expected != expectedImage);
  if (!replace && transfer.total && (transfer.total != total || transfer.expected != expectedImage)) {
    return reject(req, "409 Conflict", "A different image is already being uploaded");
  }
  if (!replace && offset != transfer.offset) return reject(req, "409 Conflict", "Read the last confirmed offset and retry");

  auto idle = Upload::Idle;
  if (!upload.compare_exchange_strong(idle, Upload::Receiving)) {
    return reject(req, "409 Conflict", "OTA maintenance window expired");
  }

  const int64_t deadline = esp_timer_get_time() + 12 * SECOND;
  size_t received = 0;
  while (received < size && esp_timer_get_time() < deadline) {
    const int count = httpd_req_recv(req, reinterpret_cast<char*>(chunkBuffer.data() + received), size - received);
    if (count <= 0) break;
    received += count;
  }
  if (received != size) {
    upload.store(Upload::Idle);
    return reject(req, "408 Request Timeout", "Incomplete chunk. Retry from the confirmed offset");
  }
  Digest chunkDigest{};
  if (mbedtls_sha256(chunkBuffer.data(), size, chunkDigest.data(), 0) != 0 || chunkDigest != expectedChunk) {
    upload.store(Upload::Idle);
    return reject(req, "400 Bad Request", "Chunk digest mismatch");
  }

  if (replace) {
    if (saveCheckpoint(nullptr) != ESP_OK) {
      upload.store(Upload::Idle);
      return reject(req, "500 Internal Server Error", "Could not clear the previous OTA checkpoint");
    }
    clearTransfer(true);
  }
  if (!transfer.total) {
    const esp_err_t started = esp_ota_begin(target, OTA_WITH_SEQUENTIAL_WRITES, &transfer.handle);
    if (started != ESP_OK) {
      upload.store(Upload::Idle);
      return reject(req, "500 Internal Server Error", "Could not open the inactive OTA slot");
    }
    transfer.total = total;
    transfer.expected = expectedImage;
    mbedtls_sha256_init(&transfer.sha);
    if (mbedtls_sha256_starts(&transfer.sha, 0) != 0) {
      clearTransfer(true);
      upload.store(Upload::Idle);
      return reject(req, "500 Internal Server Error", "Could not initialize OTA digest");
    }
  }

  if (esp_ota_write(transfer.handle, chunkBuffer.data(), size) != ESP_OK ||
      mbedtls_sha256_update(&transfer.sha, chunkBuffer.data(), size) != 0) {
    clearTransfer(true);
    upload.store(Upload::Idle);
    return reject(req, "500 Internal Server Error", "Flash write failed");
  }

  transfer.offset += size;
  lastProgress.store(xTaskGetTickCount());
  // Flash writes hold the CPU long enough to stall the C6 SDIO link; yield a tick.
  vTaskDelay(1);
  if (transfer.offset < transfer.total) {
    const size_t aligned = transfer.offset - transfer.offset % target->erase_size;
    if (aligned - transfer.checkpoint >= CHECKPOINT_INTERVAL) {
      const Checkpoint checkpoint{
          .address = target->address,
          .total = transfer.total,
          .offset = aligned,
          .expected = transfer.expected,
      };
      if (saveCheckpoint(&checkpoint) == ESP_OK) {
        transfer.checkpoint = aligned;
      } else {
        ESP_LOGW(TAG, "Could not persist OTA checkpoint at %zu bytes", aligned);
      }
    }
    upload.store(Upload::Idle);
    return showProgress(req);
  }

  Digest actual{};
  if (mbedtls_sha256_finish(&transfer.sha, actual.data()) != 0 || actual != transfer.expected) {
    clearTransfer(true);
    saveCheckpoint(nullptr);
    upload.store(Upload::Idle);
    return reject(req, "400 Bad Request", "Full firmware digest mismatch");
  }
  const esp_err_t status = finishImage(transfer.handle, target);
  if (status != ESP_OK) {
    ESP_LOGW(TAG, "Firmware validation failed: %s", esp_err_to_name(status));
    clearTransfer(false);
    saveCheckpoint(nullptr);
    upload.store(Upload::Idle);
    return reject(req, "400 Bad Request", "Firmware validation failed");
  }

  if (saveCheckpoint(nullptr) != ESP_OK) ESP_LOGW(TAG, "Could not clear completed OTA checkpoint");
  showProgress(req);
  vTaskDelay(pdMS_TO_TICKS(350));
  esp_restart();
}

esp_err_t runCliCommand(httpd_req_t* req) {
  if (!cliModel) return reject(req, "503 Service Unavailable", "CLI is not ready yet");
  if (!key.size()) return reject(req, "503 Service Unavailable", "OTA key not provisioned");

  HexDigest supplied{};
  Digest given{};
  if (httpd_req_get_hdr_value_str(req, "X-Orion-Key", supplied.data(), supplied.size()) != ESP_OK ||
      !decodeHex(supplied.data(), given) || mbedtls_ct_memcmp(given.data(), key.data(), given.size()) != 0) {
    return reject(req, "401 Unauthorized", "Invalid key");
  }
  if (req->content_len == 0 || req->content_len > 256) {
    return reject(req, "413 Content Too Large", "Command must be 1..256 bytes");
  }

  char command[257]{};
  int received = 0;
  while (received < int(req->content_len)) {
    const int got = httpd_req_recv(req, command + received, req->content_len - received);
    if (got <= 0) return reject(req, "408 Request Timeout", "Incomplete command");
    received += got;
  }
  for (int i = 0; i < received; ++i) {
    if (command[i] < 0x20 || command[i] > 0x7e) return reject(req, "400 Bad Request", "Printable ASCII only");
  }

  MemoryStream stream;
  Espfc::CliCmd cmd;
  Espfc::Stream::Printer printer(stream);
  // STX ... LF ... ETX, the same framing the App uses: it opens and closes a
  // non-interactive CLI session without the banner, without the "leaving CLI"
  // message, and without setting ARMING_DISABLED_CLI.
  const char stx = 0x02;
  cliInstance->process(stx, cmd, printer);
  for (const char c : std::string(command) + "\n") {
    cliInstance->process(c, cmd, printer);
  }
  const char etx = 0x03;
  cliInstance->process(etx, cmd, printer);
  // Drop the framing bytes from the response.
  stream.out.erase(std::remove_if(stream.out.begin(), stream.out.end(),
                                  [](char c) { return c == 0x02 || c == 0x03; }),
                   stream.out.end());
  httpd_resp_set_type(req, "text/plain");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_send(req, stream.out.data(), stream.out.size());
}

esp_err_t showDiagnostics(httpd_req_t* req) {
  char text[512]{};
  const int size = std::snprintf(
      text, sizeof(text),
      "image %s\nuptime %lld ms\nheap %u free, %u min\nlistener %s, last_errno %d, recreations %u\n"
      "client_fd %d\nwifi %s\ncli %s\n",
      encodeHex(esp_app_get_description()->app_elf_sha256).data(),
      static_cast<long long>(esp_timer_get_time() / 1000),
      static_cast<unsigned>(esp_get_free_heap_size()),
      static_cast<unsigned>(esp_get_minimum_free_heap_size()),
      wifi_bridge_listener_state() ? "listening" : "down", wifi_bridge_last_error(),
      wifi_bridge_attempts(), wifi_bridge_client_fd(),
      wifi_bridge_has_ip() ? "joined" : "not joined", cliModel ? "ready" : "not ready");
  httpd_resp_set_type(req, "text/plain");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_send(req, text, size > 0 ? size : 0);
}

void showText(httpd_req_t* req, int status, const char* body) {
  httpd_resp_set_status(req, status == 200 ? "200 OK" : "409 Conflict");
  httpd_resp_set_type(req, "text/plain");
  httpd_resp_sendstr(req, body);
}

} // namespace

namespace Orion {

void setCliModel(Espfc::Model* model) {
  cliModel = model;
  if (model && !cliInstance) cliInstance = new Espfc::Connect::Cli(*model);
}

bool startOta() {
  maintenance = esp_reset_reason() == ESP_RST_SW && maintenanceMarker == MAINTENANCE_MAGIC;
  maintenanceMarker = 0;
  esp_ota_img_states_t state{};
  pendingBoot.store(esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) == ESP_OK &&
                    state == ESP_OTA_IMG_PENDING_VERIFY);
#ifndef CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE
  ESP_LOGW(TAG, "OTA disabled until bootloader app rollback is enabled");
  return false;
#endif
  const auto* provisionedKey = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "ota_key");
  if (!provisionedKey || esp_partition_read(provisionedKey, 0, key.data(), key.size()) != ESP_OK ||
      std::all_of(key.begin(), key.end(), [](auto byte) { return byte == 0xff; }) ||
      std::all_of(key.begin(), key.end(), [](auto byte) { return byte == 0; })) {
    ESP_LOGI(TAG, "OTA disabled until a key is provisioned over USB");
    return false;
  }

  // The radio is on the C6. Seed the P4 RNG before the flight controller starts its ADC.
  Digest seed{};
  bootloader_random_enable();
  esp_fill_random(seed.data(), seed.size());
  bootloader_random_disable();
  challenge = encodeHex(seed.data());

  if (maintenance) restoreCheckpoint();

  httpd_config_t config = HTTPD_DEFAULT_CONFIG();
  config.server_port = SERVER_PORT;
  config.stack_size = 8192;
  config.recv_wait_timeout = 10;
  config.lru_purge_enable = true;
  config.send_wait_timeout = 5;

  lastProgress.store(xTaskGetTickCount());
  httpd_handle_t server{};
  if (httpd_start(&server, &config) != ESP_OK) return false;

  const httpd_uri_t routes[] = {
      {.uri = "/ota/challenge", .method = HTTP_GET, .handler = showChallenge, .user_ctx = nullptr},
      {.uri = "/ota/prepare", .method = HTTP_POST, .handler = requestMaintenance, .user_ctx = nullptr},
      {.uri = "/ota/progress", .method = HTTP_GET, .handler = showProgress, .user_ctx = nullptr},
          {.uri = "/cli", .method = HTTP_POST, .handler = runCliCommand, .user_ctx = nullptr},
          {.uri = "/diag", .method = HTTP_GET, .handler = showDiagnostics, .user_ctx = nullptr},
      {.uri = "/ota/chunk", .method = HTTP_POST, .handler = receiveChunk, .user_ctx = nullptr},
      {.uri = "/ota/firmware", .method = HTTP_POST, .handler = uploadFirmware, .user_ctx = nullptr},
  };
  for (const auto& route : routes) {
    if (httpd_register_uri_handler(server, &route) != ESP_OK) {
      httpd_stop(server);
      return false;
    }
  }
  ESP_LOGI(TAG, "%s OTA service on port %d", maintenance ? "Maintenance" : "Running", SERVER_PORT);
  return true;
}

void enterOtaMaintenanceIfRequested() {
  if (!maintenance) return;
  for (;;) {
    auto idle = Upload::Idle;
    if (xTaskGetTickCount() - lastProgress.load() >= MAINTENANCE_IDLE_TICKS &&
        upload.compare_exchange_strong(idle, Upload::Expired)) {
      esp_restart();
    }
    vTaskDelay(pdMS_TO_TICKS(100));
  }
}

void pollOtaPrepare(const Espfc::Model& model) {
  if (prepare.load() != Prepare::Requested) return;

  auto requested = Prepare::Requested;
  bool busy = model.isModeActive(Espfc::MODE_ARMED) || model.areMotorsRunning() || model.state.output.seqActive;
  for (size_t i = 0; !busy && i < model.state.currentMixer.count; ++i) {
    busy = !model.config.output.channel[i].servo && model.state.output.us[i] > model.config.output.minCommand;
  }
  if (prepare.compare_exchange_strong(requested, busy ? Prepare::Rejected : Prepare::Accepted) && !busy) {
    // Hold the control loop after approving maintenance so it cannot arm before restarting.
    for (;;) vTaskDelay(1);
  }
}

void verifyOtaBoot(bool controllerReady, bool serverReady) {
  if (!pendingBoot.load()) return;

  const int64_t deadline = esp_timer_get_time() + 60 * SECOND;
  while (controllerReady && serverReady && esp_timer_get_time() < deadline) {
    if (wifi_bridge_has_ip() && esp_ota_mark_app_valid_cancel_rollback() == ESP_OK) {
      ESP_LOGI(TAG, "OTA boot verified: controller initialized and Wi-Fi connected");
      pendingBoot.store(false);
      return;
    }
    vTaskDelay(pdMS_TO_TICKS(100));
  }
  ESP_LOGE(TAG, "OTA boot did not pass its health check");
  esp_ota_mark_app_invalid_rollback_and_reboot();
  esp_restart();
}

} // namespace Orion
