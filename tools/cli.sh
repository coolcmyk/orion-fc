#!/usr/bin/env bash
# Send one CLI command to the FC over Wi-Fi, discovering its address each time
# (the hotspot hands out a new subnet/lease often).
#   ./cli.sh "bench arm"
#   HOST=10.187.204.113 ./cli.sh status
set -euo pipefail

find_fc() {
  python3 - <<'PY'
import concurrent.futures
import socket

s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
try:
    s.connect(("8.8.8.8", 80))
    prefix = s.getsockname()[0].rsplit(".", 1)[0]
finally:
    s.close()

def probe(args):
    ip, port = args
    try:
        socket.create_connection((ip, port), timeout=0.35).close()
        return ip
    except OSError:
        return None

# 8266 first: it answers even when the MSP listener is down.
for port in (8266, 5760):
    targets = [(f"{prefix}.{i}", port) for i in range(1, 255)]
    with concurrent.futures.ThreadPoolExecutor(max_workers=160) as pool:
        for hit in pool.map(probe, targets):
            if hit:
                print(hit)
                raise SystemExit(0)
raise SystemExit(1)
PY
}

host="${HOST:-}"
if [ -z "$host" ]; then
  host="$(find_fc)" || { echo "no FC on this network" >&2; exit 1; }
fi

key="$(cat "$HOME/.config/orion-ota.key")"
exec curl -sS --max-time 8 -X POST --data-binary "$*" \
     -H "X-Orion-Key: ${key}" "http://${host}:8266/cli"
