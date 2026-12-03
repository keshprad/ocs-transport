#!/usr/bin/env python3
"""Independent Ethernet, IP, UDP, BTH, RETH, AETH and ICRC vectors."""

import ipaddress
import struct
import subprocess
from pathlib import Path

from roce_wire_reference import ipv4_checksum, ipv4_icrc

CLI = Path(__file__).with_name("roce_wire_cli")
PAYLOAD = bytes.fromhex("2435465768")
OPCODES = (0x0A, 0x06, 0x07, 0x08, 0x11, 0x0C, 0x0D, 0x0E, 0x0F, 0x10)
WITH_RETH = (0x0A, 0x06, 0x0C)
WITH_AETH = (0x11, 0x0D, 0x0F, 0x10)
HEADER_ONLY = (0x11, 0x0C)


def fixture(opcode, *, tos=0, ttl=64, payload=PAYLOAD):
    data = b"" if opcode in HEADER_ONLY else payload
    pad = (-len(data)) % 4
    bth = struct.pack(
        "!BBHII", opcode, pad << 4, 0xFFFF, 0x123456, (int(opcode < 0x0D) << 31) | 0xABCDEF
    )
    ext = b""
    if opcode in WITH_RETH:
        ext = struct.pack("!QII", 0xFEDCBA9876543210, 0x10A0B0C0, len(payload))
    elif opcode in WITH_AETH:
        ext = struct.pack("!I", 0x60C0FFEE if opcode == 0x11 else 0x1FC0FFEE)
    tail = ext + data + bytes(pad)
    udp_size = 8 + len(bth) + len(tail) + 4
    udp = struct.pack("!4H", 0xC123, 4791, udp_size, 0)
    ip = bytearray(
        struct.pack("!BBHHHBBH", 0x45, tos, udp_size + 20, 0, 0x4000, ttl, 17, 0)
        + ipaddress.ip_address("192.0.2.1").packed
        + ipaddress.ip_address("192.0.2.2").packed
    )
    struct.pack_into("!H", ip, 10, ipv4_checksum(ip))
    protected = ip + udp + bth + tail
    return bytes.fromhex("0200000000020200000000010800") + protected + ipv4_icrc(protected)


def decode(frame):
    return subprocess.run([CLI, "decode"], input=frame, capture_output=True, check=False)


def main():
    jumbo_payload = bytes(range(256)) * 16
    for index, opcode in enumerate(OPCODES):
        expected = fixture(opcode)
        result = subprocess.check_output([CLI, str(index)])
        assert result == expected, (hex(opcode), result.hex(), expected.hex())
        gathered = subprocess.check_output([CLI, str(index), "split"])
        assert gathered == expected, (hex(opcode), gathered.hex(), expected.hex())
        jumbo = subprocess.check_output([CLI, str(index), "split-jumbo"])
        assert jumbo == fixture(opcode, payload=jumbo_payload), hex(opcode)
        header = (opcode, 0x123456, 0xABCDEF, int(opcode < 0x0D))
        reth = (0xFEDCBA9876543210, 0x10A0B0C0, 5) if opcode in WITH_RETH else (0, 0, 0)
        aeth = (0x60 if opcode == 0x11 else 0x1F, 0xC0FFEE) if opcode in WITH_AETH else (0, 0)
        payload_len = 0 if opcode in HEADER_ONLY else len(PAYLOAD)
        for frame in (expected, fixture(opcode, tos=0x2B, ttl=31), expected + bytes(8)):
            result = decode(frame)
            assert result.returncode == 0 and tuple(map(int, result.stdout.split())) == header + reth + aeth + (payload_len,)
        jumbo_result = decode(jumbo)
        jumbo_reth = reth[:2] + (len(jumbo_payload) if reth[2] else 0,)
        jumbo_len = len(jumbo_payload) if payload_len else 0
        assert jumbo_result.returncode == 0
        assert tuple(map(int, jumbo_result.stdout.split())) == header + jumbo_reth + aeth + (jumbo_len,)
        if jumbo_len:
            damaged_payload = bytearray(jumbo)
            damaged_payload[-5] ^= 1
            assert decode(damaged_payload).returncode == 1, hex(opcode)
        for length in range(len(expected)):
            assert decode(expected[:length]).returncode == 1, (hex(opcode), length)
        for offset in (14, 16, 20, 23, 24, 36, 39, 42, len(expected) - 1):
            damaged = bytearray(expected)
            damaged[offset] ^= 1
            assert decode(damaged).returncode == 1, (hex(opcode), offset)
    print("independent RoCEv2 frame vectors passed")


if __name__ == "__main__":
    main()
