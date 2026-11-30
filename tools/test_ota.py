import hashlib
import hmac
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from threading import Thread
import unittest
from unittest.mock import patch

import ota


def image_fixture():
    image = bytearray(300)
    image[0] = 0xE9
    image[32:36] = b"\x32\x54\xcd\xab"
    image[80:93] = b"espfc_p4_port"
    image[176:208] = b"\x42" * 32
    return bytes(image)


class OtaClientTest(unittest.TestCase):
    def setUp(self):
        self.image = image_fixture()
        self.digest = hashlib.sha256(self.image).hexdigest()
        self.key = bytes(range(32))
        self.state = "run"
        self.requests = []
        self.uploaded = False
        self.boot_reads = 0
        self.interrupt_responses = False
        self.chunked = False
        self.chunk_offsets = []
        self.received = bytearray()
        self.drop_chunk_ack = False
        self.reboot_at = None
        fixture = self

        class Handler(BaseHTTPRequestHandler):
            def log_message(self, *_args):
                pass

            def respond(self, code, text):
                self.send_response(code)
                self.end_headers()
                self.wfile.write(text.encode("ascii"))

            def progress(self):
                if not fixture.received or fixture.state == "run":
                    return f"0 0 {'0' * 64}"
                return f"{len(fixture.received)} {len(fixture.image)} {fixture.digest}"

            def do_GET(self):
                if self.path == "/ota/progress":
                    self.respond(200, self.progress()) if fixture.chunked else self.respond(404, "No chunk API")
                    return
                if fixture.uploaded:
                    fixture.boot_reads += 1
                    fixture.state = "pending" if fixture.boot_reads == 1 else "run"
                nonce = {"run": "1", "maintenance": "2", "pending": "3"}[fixture.state] * 64
                installed = ("42" if fixture.boot_reads > 1 else "00") * 32
                self.respond(200, f"{fixture.state} {nonce} {installed}")

            def do_POST(self):
                fixture.requests.append(self.path)
                operation = self.path.rpartition("/")[2]
                expected_nonce = ("1" if operation == "prepare" else "2") * 64
                message = f"{operation}:{expected_nonce}"
                if operation == "firmware":
                    message += f":{fixture.digest}"
                if operation == "chunk":
                    message += ":" + ":".join((
                        fixture.digest, self.headers["X-Orion-Size"], self.headers["X-Orion-Offset"],
                        self.headers["Content-Length"], self.headers["X-Orion-Chunk-SHA256"],
                    ))
                signature = hmac.new(fixture.key, message.encode("ascii"), "sha256").hexdigest()
                if self.headers["X-Orion-Auth"] != signature:
                    self.respond(401, "Invalid OTA authorization")
                    return
                size = int(self.headers["Content-Length"])
                if operation == "prepare" and size == 0:
                    fixture.state = "maintenance"
                    if not fixture.interrupt_responses:
                        self.respond(202, "Restarting")
                elif (operation == "firmware" and fixture.state == "maintenance"
                      and self.headers["X-Orion-SHA256"] == fixture.digest
                      and self.rfile.read(size) == fixture.image):
                    fixture.uploaded = True
                    if not fixture.interrupt_responses:
                        self.respond(200, "Firmware accepted")
                elif operation == "chunk" and fixture.chunked:
                    offset = int(self.headers["X-Orion-Offset"])
                    fixture.chunk_offsets.append(offset)
                    body = self.rfile.read(size)
                    if offset == fixture.reboot_at:
                        fixture.reboot_at = None
                        fixture.state = "run"
                        return
                    if (offset != len(fixture.received) or body != fixture.image[offset:offset + size]
                            or hashlib.sha256(body).hexdigest() != self.headers["X-Orion-Chunk-SHA256"]):
                        self.respond(400, "Bad chunk")
                        return
                    fixture.received.extend(body)
                    if fixture.drop_chunk_ack:
                        fixture.drop_chunk_ack = False
                        return
                    fixture.uploaded = len(fixture.received) == len(fixture.image)
                    self.respond(200, self.progress())
                else:
                    self.respond(400, "Unexpected upload")

        server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        thread = Thread(target=server.serve_forever, daemon=True)
        thread.start()
        self.addCleanup(thread.join)
        self.addCleanup(server.server_close)
        self.addCleanup(server.shutdown)
        self.controller = ota.Controller(*server.server_address)

    @patch("ota.time.sleep")
    def test_upload_verifies_new_image_after_pending_boot(self, _sleep):
        ota.update(self.controller, self.image, self.key)
        self.assertEqual(self.requests, ["/ota/prepare", "/ota/firmware"])
        self.assertGreaterEqual(self.boot_reads, 2)

    def test_wrong_key_cannot_enter_maintenance_or_upload(self):
        with self.assertRaisesRegex(ValueError, "HTTP 401"):
            ota.update(self.controller, self.image, bytes(32))
        self.assertEqual(self.requests, ["/ota/prepare"])
        self.assertFalse(self.uploaded)

    @patch("ota.time.sleep")
    def test_checks_board_state_when_reboot_interrupts_http_responses(self, _sleep):
        self.interrupt_responses = True
        ota.update(self.controller, self.image, self.key)
        self.assertEqual(self.requests, ["/ota/prepare", "/ota/firmware"])
        self.assertGreaterEqual(self.boot_reads, 2)

    @patch("ota.time.sleep")
    def test_paced_upload_sends_a_fixed_length_body(self, _sleep):
        self.controller.slow_link = True
        ota.update(self.controller, self.image, self.key)
        self.assertTrue(self.uploaded)

    @patch("ota.time.sleep")
    def test_resumes_from_confirmed_offset_after_a_lost_ack(self, _sleep):
        self.chunked = True
        self.drop_chunk_ack = True
        self.controller.slow_link = True
        self.image += b"\0" * 9000
        self.digest = hashlib.sha256(self.image).hexdigest()
        ota.update(self.controller, self.image, self.key)
        self.assertEqual(self.received, self.image)
        self.assertEqual(self.chunk_offsets[0], 0)
        self.assertEqual(self.chunk_offsets[-1], 8192)
        self.assertEqual(len(self.chunk_offsets), len(set(self.chunk_offsets)) + 0)

    @patch("ota.time.sleep")
    def test_reenters_maintenance_and_resumes_after_board_reboots(self, _sleep):
        # Larger than one fast-path chunk (32 KB) so the reboot lands mid-upload.
        self.chunked = True
        self.image += b"\0" * 100000
        self.digest = hashlib.sha256(self.image).hexdigest()
        self.reboot_at = 32768
        ota.update(self.controller, self.image, self.key)
        self.assertEqual(self.requests.count("/ota/prepare"), 2)
        self.assertEqual(self.received, self.image)
        self.assertEqual(self.chunk_offsets.count(32768), 2)

    def test_rejects_non_application_image_before_contacting_controller(self):
        with self.assertRaisesRegex(ValueError, "application .bin"):
            ota.update(self.controller, b"not an app image", self.key)
        self.assertEqual(self.requests, [])
