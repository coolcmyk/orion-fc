#!/usr/bin/env bash
# Send one CLI command to the FC over Wi-Fi (HTTP/8266), avoiding shell-quoting issues.
#   ./cli.sh "bench arm"
#   ./cli.sh "bench throttle 1450"
#   HOST=10.143.165.113 ./cli.sh status
set -euo pipefail
host="${HOST:-10.143.165.113}"
key="$(cat "$HOME/.config/orion-ota.key")"
exec curl -sS --max-time 8 -X POST --data-binary "$*" \
     -H "X-Orion-Key: ${key}" "http://${host}:8266/cli"
