#!/usr/bin/env python3
"""gossip_attack.py — send one hand-built membership-gossip UDP packet.

Used by tests/e2e_membership_gossip.sh to prove a gossip peer rejects
packets signed with the wrong key (or otherwise malformed) even when
sent directly at a live node's gossip port. Mirrors the wire format
documented in picohost/include/gossip.h's GOSSIP_WIRE_* constants —
kept in sync by hand since this is a black-box test client, not a
second production implementation.

Usage: gossip_attack.py HOST PORT CLUSTER_DOMAIN KEY NODE_ID ADDRESS GOSSIP_PORT
"""
import hashlib
import hmac
import socket
import struct
import sys

HDR_SIZE = 92
NODE_ID_SIZE = 64
ADDRESS_SIZE = 46
ENTRY_SIZE = NODE_ID_SIZE + ADDRESS_SIZE + 2 + 2 + 4 + 4  # 122
MEMBER_COUNT = 8
MAC_SIZE = 32
TOTAL_SIZE = HDR_SIZE + MEMBER_COUNT * ENTRY_SIZE + MAC_SIZE


def fnv1a64(s: str) -> int:
    h = 0xcbf29ce484222325
    for b in s.encode("ascii"):
        h ^= b
        h = (h * 0x100000001b3) & 0xFFFFFFFFFFFFFFFF
    return h


def fixed(s: str, size: int) -> bytes:
    b = s.encode("ascii")[: size - 1]
    return b + b"\x00" * (size - len(b))


def build(cluster_domain, key, sender_id, address, port, incarnation, timestamp, sequence):
    buf = bytearray(TOTAL_SIZE)
    struct.pack_into("<I", buf, 0, 0x504F4753)
    buf[4] = 1  # version
    buf[5] = 1  # msg type: digest
    struct.pack_into("<H", buf, 6, 1)  # count
    struct.pack_into("<Q", buf, 8, fnv1a64(cluster_domain))
    buf[16:16 + NODE_ID_SIZE] = fixed(sender_id, NODE_ID_SIZE)
    struct.pack_into("<Q", buf, 80, timestamp)
    struct.pack_into("<I", buf, 88, sequence)

    off = HDR_SIZE
    buf[off:off + NODE_ID_SIZE] = fixed(sender_id, NODE_ID_SIZE)
    off += NODE_ID_SIZE
    buf[off:off + ADDRESS_SIZE] = fixed(address, ADDRESS_SIZE)
    off += ADDRESS_SIZE
    struct.pack_into("<H", buf, off, 0)  # reserved
    off += 2
    struct.pack_into("<H", buf, off, port)
    off += 2
    struct.pack_into("<I", buf, off, incarnation)
    off += 4
    struct.pack_into("<I", buf, off, 0)  # age

    mac = hmac.new(key, bytes(buf[: TOTAL_SIZE - MAC_SIZE]), hashlib.sha256).digest()
    buf[TOTAL_SIZE - MAC_SIZE:] = mac
    return bytes(buf)


def main():
    host, port, domain, key, node_id, address, gport = sys.argv[1:8]
    pkt = build(domain, key.encode("ascii"), node_id, address, int(gport),
               1, 1700000000, 1)
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.sendto(pkt, (host, int(port)))


if __name__ == "__main__":
    main()
