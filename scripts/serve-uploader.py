"""Provide HTTP and UDP relay endpoints for the ESP32-hosted uploader."""

import argparse
import http.client
import json
import math
import socket
import threading
from contextlib import closing
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, urlsplit

from udp_image import FRAME_SIZES, JPEG, PACKET_SIZES, PORT, Transfer, TransferError


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--device", default="http://192.168.4.1", help="ESP32 HTTP origin")
    parser.add_argument("--port", type=int, default=8080, help="companion HTTP port")
    parser.add_argument("--udp-port", type=int, default=PORT)
    parser.add_argument("--datagram", type=int, choices=PACKET_SIZES, default=1200)
    parser.add_argument("--window", type=int, choices=(16, 32, 64), default=32)
    parser.add_argument("--rate", type=float, default=20, help="UDP offered rate in Mbit/s")
    options = parser.parse_args()
    device = urlsplit(options.device)
    if (device.scheme != "http" or not device.hostname or device.username or device.password or
            device.path not in ("", "/") or device.query or device.fragment):
        parser.error("--device must be an HTTP origin such as http://192.168.4.1")
    if not math.isfinite(options.rate) or not 1 <= options.rate <= 100:
        parser.error("--rate must be between 1 and 100 Mbit/s")
    if not 1 <= options.port <= 65535 or not 1 <= options.udp_port <= 65535:
        parser.error("Ports must be between 1 and 65535")
    origin = f"http://{device.netloc}"
    web_root = Path(__file__).resolve().parents[1] / "data"
    try:
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as route:
            route.connect((device.hostname, options.udp_port))
            bind_address = route.getsockname()[0]
            device_address = route.getpeername()[0]
    except OSError as error:
        parser.error(f"Could not find a network route to the ESP32: {error}")
    device_origins = {origin, f"http://{device_address}" + (f":{device.port}" if device.port else "")}
    loopback_origins = {f"http://127.0.0.1:{options.port}", f"http://localhost:{options.port}"}
    stopping = threading.Event()

    def register():
        connected = False
        while not stopping.is_set():
            try:
                with closing(http.client.HTTPConnection(device.hostname, device.port, timeout=3)) as upstream:
                    upstream.request("POST", "/api/companion", headers={"X-Uploader-Companion": str(options.port)})
                    response = upstream.getresponse()
                    response.read()
                    if response.status != 204:
                        raise OSError(f"registration returned HTTP {response.status}")
                if not connected:
                    print(f"Companion registered. Open the ESP32 page at {origin}", flush=True)
                connected = True
            except (OSError, http.client.HTTPException) as error:
                if connected is not None:
                    print(f"Waiting for the ESP32 at {origin} ({error})", flush=True)
                connected = None
            stopping.wait(5)

    class Handler(SimpleHTTPRequestHandler):
        def __init__(self, *args, **kwargs):
            super().__init__(*args, directory=web_root, **kwargs)

        def send_json(self, status, value):
            body = json.dumps(value).encode()
            self.send_response(status)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.allow_device_origin()
            self.end_headers()
            self.wfile.write(body)

        def allow_device_origin(self):
            request_origin = self.headers.get("Origin")
            if request_origin in device_origins:
                self.send_header("Access-Control-Allow-Origin", request_origin)
                self.send_header("Vary", "Origin")

        def is_loopback(self):
            return self.server.server_address[0] == "127.0.0.1"

        def do_OPTIONS(self):
            if (urlsplit(self.path).path not in ("/api/relay/image", "/api/udp/image") or
                    self.headers.get("Origin") not in device_origins):
                self.send_error(403)
                return
            self.send_response(204)
            self.allow_device_origin()
            self.send_header("Access-Control-Allow-Methods", "POST, OPTIONS")
            self.send_header("Access-Control-Allow-Headers", "Content-Type")
            self.end_headers()

        def relay_http(self, method, path, length=0):
            with closing(http.client.HTTPConnection(device.hostname, device.port, timeout=80)) as upstream:
                headers = {}
                if length:
                    headers = {"Content-Length": str(length), "Content-Type": self.headers["Content-Type"]}
                upstream.request(method, path, body=self.browser_body(length) if length else None, headers=headers)
                response = upstream.getresponse()
                return response.status, json.loads(response.read(4096))

        def browser_body(self, length):
            while length:
                chunk = self.rfile.read(min(16384, length))
                if not chunk:
                    raise TransferError("The browser sent an incomplete image.")
                yield chunk
                length -= len(chunk)

        def do_GET(self):
            if not self.is_loopback():
                self.send_error(404)
                return
            path = urlsplit(self.path).path
            if path == "/api/companion":
                self.send_json(200, {"deviceOrigin": origin})
            elif path == "/api/status":
                try:
                    status, result = self.relay_http("GET", "/api/status")
                except (OSError, ValueError, http.client.HTTPException):
                    status, result = 502, {"ok": False, "error": "Could not reach the ESP32."}
                self.send_json(status, result)
            else:
                super().do_GET()

        def do_POST(self):
            route = urlsplit(self.path)
            if route.path not in ("/api/relay/image", "/api/udp/image"):
                self.send_error(404)
                return
            request_origin = self.headers.get("Origin")
            allowed = request_origin in device_origins
            if self.is_loopback():
                allowed = allowed or request_origin is None or request_origin in loopback_origins
            if not allowed:
                self.send_error(403)
                return
            self.connection.settimeout(10)
            try:
                length = int(self.headers.get("Content-Length", "0"))
                if not 0 < length <= FRAME_SIZES[-1] + 2048:
                    raise ValueError("Invalid upload length.")
                media_type = self.headers.get_content_type()
                if route.path == "/api/relay/image":
                    if media_type != "multipart/form-data":
                        raise ValueError("HTTP relay expects a multipart image.")
                    status, result = self.relay_http("POST", "/api/image?" + route.query, length)
                else:
                    if media_type not in ("application/octet-stream", "image/jpeg"):
                        raise ValueError("UDP expects a binary image.")
                    query = parse_qs(route.query)
                    animal = int(query.get("animal", ["-1"])[0])
                    if query.get("format") == ["jpeg"]:
                        format_id = JPEG
                        valid_length = 4 <= length <= FRAME_SIZES[-1] and query.get("bytes") == [str(length)]
                    else:
                        format_id = int(query.get("depth", ["0"])[0])
                        valid_length = format_id in (16, 24) and length == 320 * 320 * (format_id // 8)
                    if not valid_length or not 0 <= animal <= 3:
                        raise ValueError("Invalid UDP image format, size, or animal.")
                    with Transfer(device.hostname, options.udp_port) as transfer:
                        result = transfer.upload(self.rfile, length, format_id, animal,
                                                 options.datagram, options.window, options.rate)
                    status = 200 if result.get("ok") else 502
            except ValueError as error:
                status, result = 400, {"ok": False, "error": str(error)}
            except TransferError as error:
                status, result = 502, {"ok": False, "error": str(error)}
            except (OSError, http.client.HTTPException):
                status, result = 502, {"ok": False, "error": "Could not complete the transfer to the ESP32."}
            self.send_json(status, result)

    with ThreadingHTTPServer((bind_address, options.port), Handler) as server:
        loopback_server = None
        if bind_address != "127.0.0.1":
            loopback_server = ThreadingHTTPServer(("127.0.0.1", options.port), Handler)
            threading.Thread(target=loopback_server.serve_forever, daemon=True).start()
        print(f"Companion listening at http://{bind_address}:{options.port}", flush=True)
        threading.Thread(target=register, daemon=True).start()
        try:
            server.serve_forever()
        except KeyboardInterrupt:
            pass
        finally:
            stopping.set()
            if loopback_server:
                loopback_server.shutdown()
                loopback_server.server_close()


if __name__ == "__main__":
    main()
