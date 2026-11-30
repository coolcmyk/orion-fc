#!/usr/bin/env python3
"""Hover test THROUGH the PID loop (not the open-loop motor test).

The FC only runs its rate controller when armed, and arming needs a live RC
stream (otherwise InputMsp reports RX_FAILSAFE after 500 ms). This script holds
that stream at 50 Hz over Wi-Fi and lets you arm and raise throttle by hand, so
the PID loop is what keeps the quad level.

    ./hover_pid.py                 # auto-discover the FC
    ./hover_pid.py --host 10.143.165.113

Keys:  a = arm    d = disarm    +/- throttle 25 us    s = throttle 0    q = quit
Safety: on any exit the script disarms, sets throttle to 1000 and streams for
another half second before closing; if the link dies the FC failsafe-disarms.
"""
import argparse
import socket
import struct
import sys
import threading
import time

CHANNELS = 16
THROTTLE_IDLE = 1000
AUX_ARM_HIGH = 1800
AUX_ARM_LOW = 1000


def discover():
    import concurrent.futures
    import pathlib
    sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
    import find_fc

    prefix = find_fc.local_prefix()
    hosts = [f"{prefix}.{i}" for i in range(1, 255)]
    with concurrent.futures.ThreadPoolExecutor(max_workers=128) as pool:
        for result in pool.map(lambda ip: find_fc.probe(ip, 0.35), hosts):
            if result:
                return result["ip"]
    return None


def msp_v1(cmd, payload=b""):
    body = bytes([len(payload), cmd]) + payload
    crc = 0
    for b in body:
        crc ^= b
    return b"$M<" + body + bytes([crc])


class Fc:
    """One MSP connection; the 50 Hz stream shares it, so replies interleave and
    every read must skip frames belonging to other commands."""

    def __init__(self, host, port):
        self.sock = socket.create_connection((host, port), timeout=4)
        self.sock.settimeout(2)
        self.lock = threading.Lock()
        self.buf = bytearray()

    def ask(self, cmd, timeout=2.0):
        self.sock.sendall(msp_v1(cmd))
        deadline = time.time() + timeout
        while time.time() < deadline:
            with self.lock:
                data = bytes(self.buf)
            i = 0
            while True:
                j = data.find(b"$M>", i)
                if j < 0 or j + 5 > len(data):
                    break
                size, reply_cmd = data[j + 3], data[j + 4]
                if j + 5 + size >= len(data):
                    break
                if reply_cmd == cmd:
                    payload = data[j + 5:j + 5 + size]
                    with self.lock:
                        del self.buf[:j + 5 + size + 1]
                    return payload
                i = j + 1
            try:
                chunk = self.sock.recv(4096)
            except socket.timeout:
                continue
            if not chunk:
                raise ConnectionError("FC closed the connection")
            with self.lock:
                self.buf.extend(chunk)
        return None

    def send_sticks(self, channels):
        self.sock.sendall(msp_v1(200, struct.pack("<16H", *channels)))

    def arming_flags(self):
        try:
            status = self.ask(101)
            return struct.unpack_from("<I", status, 16)[0]
        except (OSError, struct.error):
            return None

    def armed(self):
        try:
            status = self.ask(101)
            modes = struct.unpack_from("<I", status, 6)[0]
            return bool(modes & 1)
        except (OSError, struct.error):
            return None


def flag_names(mask):
    names = ["NO_GYRO", "FAILSAFE", "RX_FAILSAFE", "BAD_RX_RECOVERY", "BOXFAILSAFE",
             "RUNAWAY_TAKEOFF", "CRASH_DETECTED", "THROTTLE", "ANGLE", "BOOT_GRACE_TIME",
             "NOPREARM", "LOAD", "CALIBRATING", "CLI", "CMS_MENU", "BST", "MSP",
             "PARALYZE", "GPS", "RESC", "RPMFILTER", "REBOOT_REQUIRED", "DSHOT_BITBANG",
             "ACC_CALIBRATION", "MOTOR_PROTOCOL", "CRASHFLIP", "ALTHOLD", "POSHOLD", "AUTOPILOT"]
    return [n for i, n in enumerate(names) if mask & (1 << i)]


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--host", default="auto")
    ap.add_argument("--port", type=int, default=5760)
    ap.add_argument("--step", type=int, default=25, help="throttle step in us")
    args = ap.parse_args()

    host = args.host if args.host != "auto" else discover()
    if not host:
        sys.exit("no FC found")

    fc = Fc(host, args.port)
    channels = [1500, 1500, THROTTLE_IDLE, 1500] + [AUX_ARM_LOW] + [1000] * (CHANNELS - 5)
    state = {"throttle": THROTTLE_IDLE, "armed": False, "run": True}

    def stream():
        while state["run"]:
            channels[2] = state["throttle"]
            channels[4] = AUX_ARM_HIGH if state["armed"] else AUX_ARM_LOW
            try:
                fc.send_sticks(channels)
            except OSError:
                state["run"] = False
                return
            time.sleep(0.02)          # 50 Hz keeps InputMsp alive

    print(f"streaming RC to {host}:{args.port} at 50 Hz")
    print(f"arming flags: {flag_names(fc.arming_flags() or 0)}")
    t = threading.Thread(target=stream, daemon=True)
    t.start()
    time.sleep(0.6)
    print(f"after 0.6 s: flags={flag_names(fc.arming_flags() or 0)} armed={fc.armed()}")
    print("a=arm  d=disarm  +/- throttle 25us  s=stop  q=quit")

    try:
        while state["run"]:
            cmd = input("> ").strip().lower()
            if cmd == "a":
                state["throttle"] = THROTTLE_IDLE     # arm only with throttle low
                state["armed"] = True
                time.sleep(0.5)
                print(f"armed={fc.armed()} flags={flag_names(fc.arming_flags() or 0)}")
            elif cmd == "d":
                state["armed"] = False
                state["throttle"] = THROTTLE_IDLE
                print("disarmed")
            elif cmd in ("+", ""):
                state["throttle"] = min(2000, state["throttle"] + args.step)
                print(f"throttle {state['throttle']}")
            elif cmd == "-":
                state["throttle"] = max(THROTTLE_IDLE, state["throttle"] - args.step)
                print(f"throttle {state['throttle']}")
            elif cmd == "s":
                state["throttle"] = THROTTLE_IDLE
                print("throttle 1000")
            elif cmd == "q":
                break
    except (KeyboardInterrupt, EOFError):
        pass
    finally:
        state["armed"] = False
        state["throttle"] = THROTTLE_IDLE
        time.sleep(0.5)
        state["run"] = False
        t.join(timeout=1)
        fc.sock.close()
        print("disarmed, throttle 1000")


if __name__ == "__main__":
    main()
