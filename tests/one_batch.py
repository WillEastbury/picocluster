import sys
sys.path.insert(0, "/mnt/c/source/picowal")
from udp_client import UdpWalClient, UDUR_ACK_QUEUED, build_card
c = UdpWalClient("127.0.0.1", 18002)
sid = c.hello()
print(f"HELLO ok sid={sid:016x} epoch={c.epoch}")
card = build_card("x", 1)
seq, bm, err = c.batch_write([(10, 0, card)], UDUR_ACK_QUEUED)
print(f"BATCH seq={seq} bm={bm:08x} err={err}")
