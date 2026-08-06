#!/usr/bin/env python3
"""Mock picodns for picocluster tests.

HTTP side (unchanged wire behavior from the original fixture used by
tests/e2e_dns_registration.sh): POST/DELETE /v1/records, bearer-token
checked against $MOCK_PICODNS_TOKEN, one log line per request in the
exact format existing tests already grep for:
    "{METHOD} {PATH} auth_ok={true|false} body={body}"

New for membership-gossip tests: successful POSTs/DELETEs also update
an in-memory record store, and (when a third argv is given) a UDP
thread answers minimal standard DNS A/AAAA queries against that same
store — this is the "picodns has no HTTP GET, so cluster bootstrap
must query the resolver directly over UDP" path (see picohost's
dns_resolve.c). Both sides share one lock so an HTTP-registered record
is immediately visible to the UDP resolver.

Usage: mock_picodns.py HTTP_PORT LOG_PATH [UDP_DNS_PORT]
"""
import http.server
import json
import os
import socket
import struct
import sys
import threading

records_lock = threading.Lock()
records = {}  # name (lowercase) -> {"type": "A"|"AAAA", "address": str}


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def handle_record(self):
        length = int(self.headers.get("Content-Length", "0"))
        body = self.rfile.read(length).decode("utf-8")
        expected = "Bearer " + os.environ["MOCK_PICODNS_TOKEN"]
        auth_ok = self.headers.get("Authorization") == expected
        with open(sys.argv[2], "a", encoding="utf-8") as log:
            log.write(f"{self.command} {self.path} auth_ok={str(auth_ok).lower()} body={body}\n")
        if not auth_ok:
            payload = b'{"error":"invalid_token"}'
            self.send_response(401)
        else:
            self._apply(body)
            payload = b'{"ok":true}'
            self.send_response(201 if self.command == "POST" else 200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(payload)))
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(payload)

    def _apply(self, body):
        try:
            parsed = json.loads(body) if body else {}
        except ValueError:
            return
        name = parsed.get("name")
        if not name:
            return
        name = name.lower()
        if self.command == "DELETE":
            with records_lock:
                records.pop(name, None)
            return
        rtype = parsed.get("type", "A").upper()
        address = parsed.get("address")
        if rtype not in ("A", "AAAA") or not address:
            return
        with records_lock:
            records[name] = {"type": rtype, "address": address}

    do_POST = handle_record
    do_DELETE = handle_record

    def log_message(self, _format, *_args):
        pass


def decode_name(data, offset):
    labels = []
    while True:
        length = data[offset]
        if length == 0:
            offset += 1
            break
        offset += 1
        labels.append(data[offset:offset + length].decode("ascii", "replace"))
        offset += length
    return ".".join(labels), offset


def encode_name(name):
    out = b""
    for label in name.split("."):
        out += bytes([len(label)]) + label.encode("ascii")
    return out + b"\x00"


def build_dns_reply(query):
    if len(query) < 12:
        return None
    txid = query[0:2]
    qdcount = struct.unpack(">H", query[4:6])[0]
    if qdcount != 1:
        return None
    name, off = decode_name(query, 12)
    if off + 4 > len(query):
        return None
    qtype, _qclass = struct.unpack(">HH", query[off:off + 4])
    off += 4
    with records_lock:
        rec = records.get(name.lower())
    ancount = 0
    answer = b""
    if rec and ((qtype == 1 and rec["type"] == "A") or (qtype == 28 and rec["type"] == "AAAA")):
        ancount = 1
        rtype = 1 if rec["type"] == "A" else 28
        rdata = socket.inet_pton(socket.AF_INET if rtype == 1 else socket.AF_INET6, rec["address"])
        answer = encode_name(name) + struct.pack(">HHIH", rtype, 1, 60, len(rdata)) + rdata
    rcode = 0 if ancount else 3  # NXDOMAIN when we have nothing to offer
    flags = 0x8000 | rcode
    header = txid + struct.pack(">HHHHH", flags, 1, ancount, 0, 0)
    question = query[12:off]
    return header + question + answer


def udp_dns_serve(port):
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind(("127.0.0.1", port))
    while True:
        try:
            data, addr = sock.recvfrom(512)
        except OSError:
            return
        reply = build_dns_reply(data)
        if reply is not None:
            sock.sendto(reply, addr)


http_port = int(sys.argv[1])
if len(sys.argv) > 3:
    udp_port = int(sys.argv[3])
    threading.Thread(target=udp_dns_serve, args=(udp_port,), daemon=True).start()

server = http.server.ThreadingHTTPServer(("127.0.0.1", http_port), Handler)
server.serve_forever()
