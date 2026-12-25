#!/usr/bin/env python3
"""FC simulator for the blackbox logger, using a USB-serial adapter (FT232RL etc.).

Wiring: adapter TX -> logger IO1, adapter GND -> logger GND. 3.3 V logic, do NOT connect VCC.

  python tools/fc_sim.py send   --port COM9 --baud 2000000 --seconds 60 [--rate-kbps 200]
                                [--header inav|betaflight|none] [--craft NAME] [--noise BYTES]
  python tools/fc_sim.py verify bb_0001_NAME.bbl      # compare a downloaded log with header + pattern

--header none sends the pattern without a blackbox header: a logger with "Header check" on must NOT
create a file for it. --noise sends random bytes before the header (they must be dropped).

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

def build_header(kind, craft):
    """Blackbox log header text in the style of INAV / Betaflight (first lines of every log)."""
    if kind == "none": return b""
    fields = "loopIteration,time,axisP[0],axisP[1],axisP[2],axisI[0],axisI[1],axisI[2],axisD[0],axisD[1],axisD[2],axisF[0],axisF[1],axisF[2],rcCommand[0],rcCommand[1],rcCommand[2],rcCommand[3],gyroADC[0],gyroADC[1],gyroADC[2],motor[0],motor[1],motor[2],motor[3]"
    L = ["H Product:Blackbox flight data recorder by Nicholas Sherlock", "H Data version:2",
         "H I interval:32", "H P interval:1/2", "H P ratio:16",
         "H Field I name:" + fields, "H Field I signed:0,0,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,0,1,1,1,0,0,0,0",
         "H Field I predictor:0,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,11,11,11,11",
         "H Field I encoding:1,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,0,0,0,1,1,1,1",
         "H Field P name:" + fields, "H Field P predictor:6,2,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1",
         "H Field P encoding:9,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0"]
    if kind == "inav":
        L += ["H Firmware type:Cleanflight", "H Firmware revision:INAV 7.1.2 (e1b4e5d) MATEKF405",
              "H Firmware date:Mar 12 2024 10:15:42"]
    else:
        L += ["H Firmware type:Cleanflight", "H Firmware revision:Betaflight 4.4.2 (c1a1e1b) STM32F7X2",
              "H Firmware date:Jan  5 2024 08:30:11", "H Board information:SPKY SPEEDYBEEF7V3"]
    L += ["H Log start datetime:0000-01-01T00:00:00.000+00:00", "H Craft name:" + craft,
          "H minthrottle:1070", "H maxthrottle:2000", "H gyro_scale:0x3a83126f", "H looptime:500"]
    return ("\n".join(L) + "\n").encode()

def send(a):
    import serial
    ser = serial.Serial(a.port, a.baud, timeout=1, write_timeout=30)
    try: ser.set_buffer_size(tx_size=1 << 20)       # big driver TX buffer (Windows): no gaps between writes
    except Exception: pass
    print(f"{a.port} @ {a.baud} baud, {a.seconds}s, " + (f"{a.rate_kbps} kB/s" if a.rate_kbps else "full wire speed"))
    time.sleep(1.0)                       # quiet line first, like an FC before arming
    if a.noise:
        ser.write(bytes((i * 131 + 17) & 0x7F | 0x20 for i in range(a.noise)))   # printable junk, no header marker
        time.sleep(0.2)
    header = build_header(a.header, a.craft)
    if header: ser.write(header)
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
    json.dump({"sent": sent, "header": a.header, "craft": a.craft}, open(STATE, "w"))
    print(f"done: {sent} bytes in {dt:.1f}s ({sent/dt/1000:.0f} kB/s). Logger closes the file after its idle time.")

def verify(a):
    sent, st = None, {}
    if os.path.exists(STATE):
        st = json.load(open(STATE)); sent = st.get("sent")
    header = build_header(st.get("header", "none"), st.get("craft", "")) if st else b""
    size = os.path.getsize(a.file)
    bad, first, pos = 0, None, 0
    with open(a.file, "rb") as f:
        got = f.read(len(header))
        if got != header:
            print("header does not match what was sent"); print("FAIL"); sys.exit(1)
        if header: print(f"header OK ({len(header)} bytes)")
        size -= len(header)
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
s.add_argument("--header", choices=["inav", "betaflight", "none"], default="inav")
s.add_argument("--craft", default="TESTQUAD"); s.add_argument("--noise", type=int, default=0)
v = sub.add_parser("verify"); v.add_argument("file")
a = p.parse_args()
send(a) if a.cmd == "send" else verify(a)
