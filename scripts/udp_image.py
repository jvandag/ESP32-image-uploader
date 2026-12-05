"""Sender for the ESP32 image datagram protocol (AIU1, UDP port 42032)."""

import json
import secrets
import socket
import struct
import time
import zlib


PORT = 42032
PACKET_SIZES = (1200, 1472)
FRAME_SIZES = (204800, 307200)
HEADER = struct.Struct("!4sIB")
START, DATA, STATUS, COMMIT, STARTED, BITMAP, RESULT, REJECTED = range(1, 9)
JPEG = 1


class TransferError(Exception):
    pass


class Transfer:
    def __init__(self, host, port=PORT):
        self.id = secrets.randbelow(0xFFFFFFFF) + 1
        self.socket = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        try:
            self.socket.connect((host, port))
        except OSError:
            self.socket.close()
            raise

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.socket.close()

    def packet(self, kind, body=b""):
        return HEADER.pack(b"AIU1", self.id, kind) + body

    def request(self, packet, expected, timeout, interval, matches=lambda _: True):
        deadline = time.monotonic() + timeout
        next_send = 0
        while (now := time.monotonic()) < deadline:
            if now >= next_send:
                self.socket.send(packet)
                next_send = now + interval
            self.socket.settimeout(max(0.001, min(next_send, deadline) - now))
            try:
                reply = self.socket.recv(1472)
            except socket.timeout:
                continue
            if len(reply) < HEADER.size:
                continue
            magic, transfer_id, kind = HEADER.unpack_from(reply)
            if magic != b"AIU1" or transfer_id != self.id:
                continue
            body = reply[HEADER.size:]
            if kind == REJECTED:
                raise TransferError(json.loads(body)["error"])
            if kind == expected and matches(body):
                return body
        raise TransferError("The ESP32 did not respond to the UDP transfer.")

    def begin(self, total, datagram, format_id, animal):
        chunk_size = datagram - HEADER.size - 2
        self.request(self.packet(START, struct.pack("!IHBB", total, chunk_size, format_id, animal)),
                     STARTED, timeout=1.5, interval=0.1)
        return chunk_size

    def send_packets(self, packets, rate_mbps):
        # A short burst amortizes timer overhead, especially on Windows.
        # The rate includes UDP application headers and excludes IP/Wi-Fi framing.
        started = time.perf_counter()
        sent = 0
        for first in range(0, len(packets), 4):
            for packet in packets[first:first + 4]:
                self.socket.send(packet)
                sent += len(packet)
            remaining = started + sent * 8 / (rate_mbps * 1_000_000) - time.perf_counter()
            if remaining > 0:
                time.sleep(remaining)

    def send_window(self, first, packets, rate_mbps, deadline):
        group = struct.pack("!HB", first, len(packets))
        query = self.packet(STATUS, group)
        missing = list(range(len(packets)))
        for _ in range(8):
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                break
            self.send_packets([packets[index] for index in missing], rate_mbps)
            bitmap = self.request(query, BITMAP, timeout=min(remaining, 0.4), interval=0.03,
                                  matches=lambda body: len(body) == 11 and body[:3] == group)
            missing = [index for index in missing if not bitmap[3 + index // 8] & (1 << (index % 8))]
            if not missing:
                return
        raise TransferError("UDP packets kept dropping. Try a lower send rate or a smaller window.")

    def finish(self, crc, timeout=75):
        return json.loads(self.request(self.packet(COMMIT, struct.pack("!I", crc)), RESULT,
                                       timeout=timeout, interval=0.10))

    def upload(self, source, total, format_id, animal, datagram, window, rate_mbps):
        chunk_size = self.begin(total, datagram, format_id, animal)
        remaining, first, crc = total, 0, 0
        deadline = time.monotonic() + 12
        while remaining:
            length = min(remaining, chunk_size * window)
            data = source.read(length)
            if len(data) != length:
                raise TransferError("The browser sent an incomplete image.")
            crc = zlib.crc32(data, crc)
            packets = [self.packet(DATA, struct.pack("!H", first + index) + data[offset:offset + chunk_size])
                       for index, offset in enumerate(range(0, length, chunk_size))]
            self.send_window(first, packets, rate_mbps, deadline)
            remaining -= length
            first += len(packets)
        return self.finish(crc)
