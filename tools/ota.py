#!/usr/bin/env python3
"""Upload an Orion-FC ESP32-P4 application image over Wi-Fi."""

import argparse
import getpass
import hashlib
import hmac
import http.client
from pathlib import Path
import socket
import sys
import time

OTA_PORT = 8266
MAX_IMAGE_SIZE = 0x3F0000
MIN_CHUNK_SIZE = 4096
START_CHUNK_SIZE = 8192
DEFAULT_CHUNK_SIZE = 32768
APP_DESCRIPTION_OFFSET = 24 + 8
APP_DESCRIPTION_MAGIC = b"\x32\x54\xcd\xab"
PROJECT_NAME = b"espfc_p4_port"


def image_elf_hash(image):
    description = image[APP_DESCRIPTION_OFFSET:APP_DESCRIPTION_OFFSET + 256]
    if (len(description) != 256 or image[0] != 0xE9 or description[:4] != APP_DESCRIPTION_MAGIC
            or description[48:80].split(b"\0", 1)[0] != PROJECT_NAME):
        raise ValueError("expected the Orion-FC application .bin from the ESP-IDF build")
    return description[144:176].hex()


def decode_hex(value):
    if len(value) != 64 or any(c not in "0123456789abcdef" for c in value):
        raise ValueError("expected 64 lowercase hexadecimal digits")
    return bytes.fromhex(value)


def authorization(key, operation, nonce, image_hash=None):
    message = f"{operation}:{nonce}"
    if image_hash is not None:
        message += f":{image_hash}"
    return hmac.new(key, message.encode("ascii"), hashlib.sha256).hexdigest()


class HttpError(ValueError):
    def __init__(self, status, detail):
        super().__init__(f"controller returned HTTP {status}: {detail}")
        self.status = status


class LinkStalled(TimeoutError):
    pass


class SlowLinkConnection(http.client.HTTPConnection):
    def connect(self):
        sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        try:
            sock.settimeout(self.timeout)
            sock.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 2048)
            sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            if hasattr(socket, "TCP_MAXSEG"):
                sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_MAXSEG, 536)
            if hasattr(socket, "TCP_USER_TIMEOUT"):
                sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_USER_TIMEOUT, 12000)
            sock.connect((self.host, self.port))
        except OSError:
            sock.close()
            raise
        self.sock = sock


def paced_chunks(image):
    chunk_size = 512
    for offset in range(0, len(image), chunk_size):
        if offset and offset % (128 * 1024) == 0:
            print(f"Sent {offset:,}/{len(image):,} bytes", flush=True)
        yield image[offset:offset + chunk_size]
        time.sleep(0.032)


class Controller:
    def __init__(self, host, port, slow_link=False, chunk_size=None):
        self.host = host
        self.port = port
        self.slow_link = slow_link
        self.chunk_size = chunk_size
        self.chunk_delay = 0.0

    def request(self, method, suffix, body=None, headers=None, timeout=4):
        connection_type = http.client.HTTPConnection
        if self.slow_link and suffix in ("firmware", "chunk"):
            headers = {**(headers or {}), "Content-Length": str(len(body))}
            body = paced_chunks(body)
            connection_type = SlowLinkConnection
        connection = connection_type(self.host, self.port, timeout=timeout)
        try:
            connection.request(method, f"/ota/{suffix}", body=body, headers=headers or {})
            response = connection.getresponse()
            detail = response.read(512).decode("ascii", errors="replace")
            if response.status not in (200, 202):
                raise HttpError(response.status, detail)
            return detail
        finally:
            connection.close()

    def status(self):
        mode, nonce, elf_hash = self.request("GET", "challenge").split()
        if mode not in ("run", "maintenance", "pending"):
            raise ValueError(f"unrecognized controller state: {mode}")
        decode_hex(nonce)
        decode_hex(elf_hash)
        return mode, nonce, elf_hash

    def wait_reachable(self, timeout):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            try:
                return self.status()
            except (OSError, http.client.HTTPException):
                time.sleep(1)
        raise LinkStalled("controller did not return to Wi-Fi")

    def wait_for(self, mode, timeout, image_hash=None):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            try:
                state, nonce, installed = self.status()
                if state == mode and (image_hash is None or image_hash == installed):
                    return nonce
            except (OSError, http.client.HTTPException):
                pass
            time.sleep(1)
        raise TimeoutError(f"controller did not reach verified {mode} state for this update")


def confirmed_offset(reply, image, digest, accept_different=False):
    fields = reply.split()
    if len(fields) != 3:
        raise ValueError("controller sent invalid OTA progress")
    offset, total = map(int, fields[:2])
    if total == 0 and offset == 0:
        return 0
    if not 0 <= offset <= total:
        raise ValueError("controller sent an invalid OTA offset")
    if total != len(image) or fields[2] != digest:
        if accept_different:
            return 0
        raise ValueError("controller is receiving a different firmware image")
    return offset


def send_chunks(controller, image, key, digest, nonce, offset):
    chunk_size = controller.chunk_size or (4096 if controller.slow_link else START_CHUNK_SIZE)
    good_chunks = 0
    last_advance = time.monotonic()
    while offset < len(image):
        data = image[offset:offset + chunk_size]
        chunk_hash = hashlib.sha256(data).hexdigest()
        details = f"{digest}:{len(image)}:{offset}:{len(data)}:{chunk_hash}"
        headers = {
            "Content-Type": "application/octet-stream",
            "X-Orion-SHA256": digest,
            "X-Orion-Chunk-SHA256": chunk_hash,
            "X-Orion-Offset": str(offset),
            "X-Orion-Size": str(len(image)),
            "X-Orion-Auth": authorization(key, "chunk", nonce, details),
        }
        try:
            reply = controller.request("POST", "chunk", data, headers, timeout=20)
        except HttpError as error:
            if error.status == 400 and chunk_size > MIN_CHUNK_SIZE:
                # Older firmware caps the chunk size: back off and retry this offset.
                chunk_size = max(MIN_CHUNK_SIZE, chunk_size // 2)
                print(f"Controller refused a {len(data):,}-byte chunk; retrying at {chunk_size:,}", flush=True)
                continue
            if error.status not in (408, 409, 503):
                raise
            if offset + len(data) == len(image):
                # A successful final write can reset the controller before the response arrives.
                try:
                    mode, _, _ = controller.status()
                    if mode in ("run", "pending"):
                        return
                except (OSError, http.client.HTTPException):
                    pass
            try:
                reply = controller.request("GET", "progress")
            except (OSError, http.client.HTTPException):
                if time.monotonic() - last_advance > 15:
                    raise LinkStalled(f"connection stalled at {offset:,} bytes") from error
                time.sleep(0.5)
                continue
            chunk_size = max(1024, chunk_size // 2)

        next_offset = confirmed_offset(reply, image, digest)
        if next_offset < offset:
            if offset + len(data) == len(image):
                return  # The firmware has rebooted. Verify its image before reporting success.
            raise LinkStalled("controller restarted during the upload")
        if next_offset == offset:
            if time.monotonic() - last_advance > 15:
                raise LinkStalled(f"update stalled at {offset:,} bytes")
            time.sleep(0.5)
            continue
        if next_offset // (128 * 1024) != offset // (128 * 1024) or next_offset == len(image):
            print(f"Confirmed {next_offset:,}/{len(image):,} bytes", flush=True)
        offset = next_offset
        last_advance = time.monotonic()


def send_image(controller, image, key, digest, nonce):
    try:
        progress = controller.request("GET", "progress")
    except HttpError as error:
        if error.status != 404:
            raise
    else:
        offset = confirmed_offset(progress, image, digest, accept_different=True)
        if offset:
            print(f"Resuming at confirmed offset {offset:,}/{len(image):,} bytes", flush=True)
        send_chunks(controller, image, key, digest, nonce, offset)
        return

    try:
        reply = controller.request("POST", "firmware", body=image, headers={
            "Content-Type": "application/octet-stream",
            "X-Orion-SHA256": digest,
            "X-Orion-Auth": authorization(key, "firmware", nonce, digest),
        }, timeout=125)
        print(reply, flush=True)
    except (OSError, http.client.HTTPException):
        print("Connection interrupted during upload. Checking which image boots.", flush=True)


def enter_maintenance(controller, key, nonce):
    try:
        reply = controller.request("POST", "prepare", body=b"", headers={
            "X-Orion-Auth": authorization(key, "prepare", nonce),
        })
        print(reply, flush=True)
    except (OSError, http.client.HTTPException):
        print("Connection interrupted during restart. Checking for maintenance mode.", flush=True)
    return controller.wait_for("maintenance", timeout=60)


def update(controller, image, key):
    if len(image) > MAX_IMAGE_SIZE:
        raise ValueError(f"application image exceeds the {MAX_IMAGE_SIZE}-byte OTA slot")
    elf_hash = image_elf_hash(image)
    digest = hashlib.sha256(image).hexdigest()

    for attempt in range(8):
        mode, nonce, installed = controller.wait_reachable(75)
        if (mode == "run" and attempt and installed == elf_hash) or mode == "pending":
            break
        try:
            if mode == "run":
                nonce = enter_maintenance(controller, key, nonce)
            print(f"Uploading {len(image):,} bytes", flush=True)
            send_image(controller, image, key, digest, nonce)
        except (OSError, http.client.HTTPException) as error:
            print(f"{error}. Reconnecting to resume the update.", flush=True)
        else:
            break
    else:
        raise LinkStalled("could not finish the update after reconnecting")

    controller.wait_for("run", timeout=90, image_hash=elf_hash)
    print(f"Verified the controller booted the uploaded image ({elf_hash[:12]}).")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("host", help="controller IPv4 address on the same network")
    parser.add_argument("image", type=Path, help="ESP-IDF espfc_p4_port.bin")
    parser.add_argument("--port", type=int, default=OTA_PORT)
    parser.add_argument("--key-file", type=Path, help="read the key from this file instead of prompting")
    parser.add_argument("--slow-link", action="store_true", help="pace the upload in small packets")
    parser.add_argument("--chunk-size", type=int, help="fixed chunk size in bytes (default: ramp 8K to 32K)")
    parser.add_argument("--chunk-delay-ms", type=float, help="gap between chunks in ms (default 0)")
    args = parser.parse_args()

    try:
        image = args.image.read_bytes()
        secret = args.key_file.read_text() if args.key_file else getpass.getpass("OTA key: ")
        controller = Controller(args.host, args.port, args.slow_link, args.chunk_size)
        if args.chunk_delay_ms:
            controller.chunk_delay = args.chunk_delay_ms / 1000.0
        update(controller, image, decode_hex(secret.strip()))
    except (OSError, ValueError, http.client.HTTPException) as error:
        print(f"OTA failed: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
