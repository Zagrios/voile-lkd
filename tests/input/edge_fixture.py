#!/usr/bin/env python3
"""Test-only peer for edge_probe.exe --fixture in a private test directory."""
import os
import select
import socket
import struct

def packet(kind, payload):
    return struct.pack("<II", kind, len(payload)) + payload


def send_fixture():
    added_type = 113 if os.getenv("OBELISK_CONTROLLER_MODE") == "dualsense" else 110
    # Deliberately minimal test descriptor: six axes, buttons, padding,
    # a volatile output and two static feature reports. No Sony data.
    desc = bytes.fromhex(
        "05 01 09 05 a1 01 85 01 15 00 26 ff 00 75 08 95 06 "
        "09 30 09 31 09 32 09 35 09 33 09 34 81 02 95 01 81 03 "
        "05 09 19 01 29 08 25 01 75 01 95 08 81 02 75 08 95 37 81 03 "
        "06 00 ff 26 ff 00 85 02 09 01 95 3f 91 02 "
        "85 05 09 02 95 28 b1 02 85 20 09 03 95 3f b1 02 c0"
    )
    announcement = struct.pack("<IHHHHI128s64sI512s41s20s64s3x", 1, 0x054c, 0x0df2,
                               0x100, 1, 0, b"USB test fixture", b"", len(desc),
                               desc, bytes([5, 1]), b"", bytes([32]) + b"rl-mac-test-only")
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as server:
        server.bind("sockets/input.sock")
        server.listen(1)
        while True:
            client, _ = server.accept()
            with client:
                try:
                    hello = client.recv(16, socket.MSG_WAITALL)
                    if len(hello) != 16 or struct.unpack("<III", hello[:12]) != (1, 8, 1):
                        continue
                    client.sendall(packet(101, struct.pack("<II", 1, os.getpid())))
                    client.sendall(packet(added_type, announcement))
                    import time
                    seq = echo = 0
                    while True:
                        if select.select([client], [], [], 0)[0]:
                            reply = client.recv(76, socket.MSG_WAITALL)
                            if not reply:
                                break
                            if reply != packet(112, struct.pack("<IB", 1, 2) + bytes(62) + bytes([87])):
                                raise ValueError("Unexpected output from Wine")
                            echo = reply[-1]
                        report = bytes([1, 128, 127, 128, 127, 0, 0, seq]) + bytes(55) + bytes([echo])
                        client.sendall(packet(111, struct.pack("<I", 1) + report))
                        seq = (seq + 1) % 256
                        time.sleep(.008)  # Simulated 125 Hz reports
                except (BrokenPipeError, ConnectionResetError):
                    pass


if __name__ == "__main__":
    os.mkdir("sockets", 0o700)
    send_fixture()
