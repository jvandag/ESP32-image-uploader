"""UDP sender regression test over a real loopback socket."""

import collections
import io
import json
from pathlib import Path
import socket
import struct
import sys
import threading
import unittest
import zlib

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "scripts"))
from udp_image import BITMAP, COMMIT, DATA, HEADER, RESULT, START, STARTED, STATUS, Transfer


class UdpSenderTest(unittest.TestCase):
    def test_selective_retry_and_lost_receipt(self):
        data = bytes(range(256)) * 800
        packet_counts = collections.Counter()
        chunks = {}
        commits = []
        test_errors = []

        def receive(peer):
            try:
                while True:
                    packet, remote = peer.recvfrom(1472)
                    magic, transfer_id, kind = HEADER.unpack_from(packet)
                    self.assertEqual(magic, b"AIU1")
                    body = packet[HEADER.size:]
                    if kind == START:
                        self.assertEqual(struct.unpack("!IHBB", body), (len(data), 1461, 16, 2))
                        response, payload = STARTED, b""
                    elif kind == DATA:
                        index = struct.unpack_from("!H", body)[0]
                        packet_counts[index] += 1
                        if index != 3 or packet_counts[index] > 1:
                            chunks[index] = body[2:]
                        continue
                    elif kind == STATUS:
                        first, count = struct.unpack("!HB", body)
                        bitmap = sum(1 << offset for offset in range(count) if first + offset in chunks)
                        response, payload = BITMAP, body + bitmap.to_bytes(8, "little")
                    elif kind == COMMIT:
                        commits.append(struct.unpack("!I", body)[0])
                        if len(commits) == 1:
                            continue
                        response, payload = RESULT, json.dumps({"ok": True, "spiBytes": len(data)}).encode()
                    else:
                        self.fail(f"Unexpected packet type {kind}")
                    peer.sendto(HEADER.pack(magic, transfer_id, response) + payload, remote)
                    if response == RESULT:
                        return
            except (AssertionError, OSError) as error:
                test_errors.append(error)

        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as receiver:
            receiver.bind(("127.0.0.1", 0))
            receiver.settimeout(2)
            worker = threading.Thread(target=receive, args=(receiver,), daemon=True)
            worker.start()
            with Transfer("127.0.0.1", receiver.getsockname()[1]) as transfer:
                result = transfer.upload(io.BytesIO(data), len(data), 16, 2, 1472, 32, 20)
            worker.join(2)

        self.assertFalse(worker.is_alive())
        self.assertFalse(test_errors)
        self.assertEqual(result, {"ok": True, "spiBytes": len(data)})
        self.assertEqual(commits, [zlib.crc32(data)] * 2)
        self.assertEqual(b"".join(chunks[index] for index in sorted(chunks)), data)
        self.assertEqual([index for index, count in packet_counts.items() if count > 1], [3])


if __name__ == "__main__":
    unittest.main()
