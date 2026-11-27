#!/usr/bin/env python3
"""Find the flight controller on the local network.

The FC only carries MSP over TCP 5760, so sweep the /24 for anything that
answers MSP_API_VERSION. Handles the DHCP address changing between sessions.

    ./find_fc.py              # sweep the current /24
    ./find_fc.py --timeout 0.4
"""
import argparse
import concurrent.futures
import socket
import struct
import time


def local_prefix():
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect(("8.8.8.8", 80))          # no packet is sent
        ip = s.getsockname()[0]
    finally:
        s.close()
    return ip.rsplit(".", 1)[0]


def msp1(cmd, payload=b""):
    body = bytes([len(payload), cmd]) + payload
    crc = 0
    for b in body:
        crc ^= b
    return b"$M<" + body + bytes([crc])


def probe(ip, timeout):
    try:
        sock = socket.create_connection((ip, 5760), timeout=timeout)
    except OSError:
        return None
    try:
        sock.settimeout(timeout + 0.5)
        sock.sendall(msp1(1))               # MSP_API_VERSION
        buf = b""
        end = time.time() + timeout + 0.5
        while time.time() < end:
            buf += sock.recv(256)
            j = buf.find(b"$M>")
            if j >= 0 and j + 7 <= len(buf):
                return {"ip": ip, "protocol": buf[j + 5], "api": f"{buf[j + 6]}.{buf[j + 7]}"}
    except OSError:
        return None
    finally:
        sock.close()
    return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--timeout", type=float, default=0.35)
    args = ap.parse_args()

    prefix = local_prefix()
    print(f"sweeping {prefix}.0/24 on port 5760 ...")
    hosts = [f"{prefix}.{i}" for i in range(1, 255)]
    found = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=128) as pool:
        for res in pool.map(lambda ip: probe(ip, args.timeout), hosts):
            if res:
                found.append(res)
    if not found:
        print("no FC answered - is it powered and joined to this network?")
        return 1
    for f in found:
        print(f"FC at {f['ip']}  (MSP protocol {f['protocol']}, API {f['api']})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
