#!/usr/bin/env python3
"""FC simulator for the blackbox logger, using a USB-serial adapter (FT232RL etc.).

Wiring: adapter TX -> logger IO1, adapter GND -> logger GND. 3.3 V logic, do NOT connect VCC.

  python tools/fc_sim.py send   --port COM9 --baud 2000000 --seconds 60 [--rate-kbps 200]
  python tools/fc_sim.py verify bb_0001.bbl           # compare a downloaded log with the pattern

The stream is a known byte pattern, so `verify` can find lost, duplicated or corrupted bytes.
Needs: pip install pyserial   (PlatformIO's python already has it)
"""
import argparse, json, os, sys, time

STATE = os.path.join(os.path.dirname(os.path.abspath(__file__)), "fc_sim_last.json")

def pattern(start, n):
    # same pattern as the firmware self-test: (i*31 + (i>>8)*7 + 5) & 0xFF
    return bytes(((i * 31 + (i >> 8) * 7 + 5) & 0xFF) for i in range(start, start + n))

# The pattern repeats every 65536 bytes, so build one block and reuse it: no per-chunk Python work.
PERIOD = 65536
BLOCK = pattern(0, PERIOD)

def send(a):
    import serial
    ser = serial.Serial(a.port, a.baud, timeout=1, write_timeout=30)
    try: ser.set_buffer_size(tx_size=1 << 20)       # big driver TX buffer (Windows): no gaps between writes
    except Exception: pass
    print(f"{a.port} @ {a.baud} baud, {a.seconds}s, " + (f"{a.rate_kbps} kB/s" if a.rate_kbps else "full wire speed"))
    time.sleep(1.0)                       # quiet line first, like an FC before arming
    sent = 0
    t0 = time.time()
    last = t0
    while time.time() - t0 < a.seconds:
        ser.write(BLOCK)                  # always whole blocks, so the pattern stays aligned
        sent += PERIOD
        if a.rate_kbps:                   # pace to the requested rate
            ahead = sent / (a.rate_kbps * 1000.0) - (time.time() - t0)
            if ahead > 0: time.sleep(ahead)
        if time.time() - last >= 10:
            last = time.time()
            print(f"  {last-t0:5.0f}s  {sent/1e6:.1f} MB queued", flush=True)
    ser.flush()                           # wait until everything left the adapter
    dt = time.time() - t0
    ser.close()
    json.dump({"sent": sent}, open(STATE, "w"))
    print(f"done: {sent} bytes in {dt:.1f}s ({sent/dt/1000:.0f} kB/s). Logger closes the file after its idle time.")

def verify(a):
    sent = None
    if os.path.exists(STATE): sent = json.load(open(STATE)).get("sent")
    size = os.path.getsize(a.file)
    bad, first, pos = 0, None, 0
    with open(a.file, "rb") as f:
        while True:
            b = f.read(1 << 16)
            if not b: break
            exp = BLOCK[pos % PERIOD:][:len(b)] if pos % PERIOD == 0 else pattern(pos, len(b))
            if b != exp:
                for i, (x, y) in enumerate(zip(b, exp)):
                    if x != y:
                        bad += 1
                        if first is None: first = pos + i
            pos += len(b)
    print(f"file size {size}" + (f", sent {sent}, missing {sent - size}" if sent else ""))
    print(f"mismatching bytes: {bad}" + (f" (first at {first})" if bad else ""))
    ok = bad == 0 and (sent is None or size == sent)
    print("PASS" if ok else "FAIL")
    sys.exit(0 if ok else 1)

p = argparse.ArgumentParser()
sub = p.add_subparsers(dest="cmd", required=True)
s = sub.add_parser("send"); s.add_argument("--port", required=True); s.add_argument("--baud", type=int, default=2000000)
s.add_argument("--seconds", type=float, default=60); s.add_argument("--rate-kbps", type=float, default=0)
v = sub.add_parser("verify"); v.add_argument("file")
a = p.parse_args()
send(a) if a.cmd == "send" else verify(a)
