"""UDP-only stress: N cards via M parallel sessions, ACK_QUEUED."""
import sys, time, threading
sys.path.insert(0, "/mnt/c/source/picowal")
from udp_client import UdpWalClient, UDUR_ACK_QUEUED, UDUR_FIRE_AND_FORGET, build_card

HOST = "127.0.0.1"
PORT = 18002
TOTAL = int(sys.argv[1]) if len(sys.argv) > 1 else 1000
CONNS = int(sys.argv[2]) if len(sys.argv) > 2 else 4

per_conn = TOTAL // CONNS
errors = [0] * CONNS
ok     = [0] * CONNS

def worker(idx):
    c = UdpWalClient(HOST, PORT)
    c.hello()
    base = idx * per_conn
    for i in range(per_conn):
        card = build_card(f"k{base+i}", base+i)
        seq, bm, err = c.batch_write([(10 + idx, base + i, card)], UDUR_ACK_QUEUED)
        if err or bm != 1:
            errors[idx] += 1
        else:
            ok[idx] += 1
    c.close()

t0 = time.perf_counter()
ts = [threading.Thread(target=worker, args=(i,)) for i in range(CONNS)]
for t in ts: t.start()
for t in ts: t.join()
dt = time.perf_counter() - t0

print(f"total ok={sum(ok)} err={sum(errors)} in {dt:.2f}s = {sum(ok)/dt:.0f} writes/sec")
if sum(errors): sys.exit(1)
