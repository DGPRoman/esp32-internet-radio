#!/usr/bin/python3
"""Keep /dev/ttyACM0 open, log every device line with a host timestamp, and
forward lines written to a FIFO back to the device.

  logs/serial.log   - everything the device prints (tail -f it)
  logs/cmd.fifo     - write a line here to send it (scripts/send.sh)
  logs/.pause       - while this file exists the port is released (flashing)

Special FIFO commands: '!reset' pulses EN via RTS.
"""
import os, re, sys, time, threading, datetime, argparse
import serial

ap = argparse.ArgumentParser()
ap.add_argument("--port", default="/dev/ttyACM0")
ap.add_argument("--baud", type=int, default=115200)
ap.add_argument("--dir", default=os.path.join(os.path.dirname(__file__), "..", "logs"))
a = ap.parse_args()
d = os.path.abspath(a.dir)
os.makedirs(d, exist_ok=True)
log_path, fifo_path, pause_path = (os.path.join(d, n) for n in ("serial.log", "cmd.fifo", ".pause"))
if not os.path.exists(fifo_path):
    os.mkfifo(fifo_path)

def redact(text):
    # never write Wi-Fi passwords or the OTA key to the log
    text = re.sub(r"((?:^|> )wifi\s+\S+\s+)\S.*", r"\1***", text)
    return re.sub(r"((?:^|> )otakey\s+)\S.*", r"\1***", text)

ser = None
lock = threading.Lock()
logf = open(log_path, "a", buffering=1)

def note(msg):
    ts = datetime.datetime.now().strftime("%H:%M:%S.%f")[:-3]
    logf.write(f"{ts} ## {redact(msg)}\n")

def reset():
    with lock:
        if ser:
            ser.rts = True; time.sleep(0.1); ser.rts = False

def fifo_reader():
    while True:
        with open(fifo_path) as f:          # blocks until a writer appears
            for line in f:
                line = line.rstrip("\n")
                if line == "!reset":
                    note("host: reset"); reset(); continue
                with lock:
                    if ser:
                        ser.write((line + "\n").encode()); note(f"host> {line}")
                    else:
                        note(f"host> {line} (DROPPED, port closed)")

threading.Thread(target=fifo_reader, daemon=True).start()
note("bridge started")
buf = b""
while True:
    if os.path.exists(pause_path):
        with lock:
            if ser: ser.close(); ser = None; note("port released (pause)")
        time.sleep(0.2); continue
    if ser is None:
        try:
            s = serial.Serial()
            s.port, s.baudrate, s.timeout = a.port, a.baud, 0.05
            s.dtr = False; s.rts = False     # don't reset / enter bootloader on open
            s.open()
            with lock: ser = s
            note("port open")
        except Exception as e:
            time.sleep(0.5); continue
    try:
        chunk = ser.read(4096)
    except Exception as e:
        note(f"port error: {e}")
        with lock:
            try: ser.close()
            except Exception: pass
            ser = None
        continue
    if not chunk: continue
    buf += chunk
    while b"\n" in buf:
        line, buf = buf.split(b"\n", 1)
        ts = datetime.datetime.now().strftime("%H:%M:%S.%f")[:-3]
        logf.write(f"{ts} {redact(line.decode(errors='replace').rstrip())}\n")
