#!/usr/bin/env python3
"""Bridge the App's WebSocket transport to the flight controller's TCP MSP port.

The browser Configurator can speak ws:// but not raw TCP, and the FC exposes MSP
on TCP 5760 over Wi-Fi. This relays one WebSocket client per FC connection.

    python3 tools/ws_bridge.py                 # auto-discover the FC
    python3 tools/ws_bridge.py 10.143.165.113  # fixed address
"""
import argparse
import asyncio
import pathlib
import sys

PORT = 8766


def discover():
    sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
    import concurrent.futures
    import find_fc

    prefix = find_fc.local_prefix()
    hosts = [f"{prefix}.{i}" for i in range(1, 255)]
    with concurrent.futures.ThreadPoolExecutor(max_workers=128) as pool:
        for result in pool.map(lambda ip: find_fc.probe(ip, 0.35), hosts):
            if result:
                return result["ip"]
    return None


async def pump(reader, writer):
    try:
        while True:
            data = await reader.read(4096)
            if not data:
                break
            writer.write(data)
            await writer.drain()
    except (ConnectionError, asyncio.IncompleteReadError):
        pass
    finally:
        try:
            writer.close()
        except Exception:
            pass


async def handle(ws, target):
    try:
        reader, writer = await asyncio.open_connection(*target)
    except OSError as error:
        print(f"cannot reach the FC at {target[0]}:{target[1]}: {error}", flush=True)
        await ws.close()
        return
    print(f"App connected, relaying to {target[0]}:{target[1]}", flush=True)
    await asyncio.gather(
        pump_as_ws(ws, writer),
        pump_from_ws(ws, reader),
    )
    await ws.close()


async def pump_as_ws(ws, writer):
    try:
        while True:
            data = await ws.recv()
            if isinstance(data, str):
                data = data.encode()
            writer.write(data)
            await writer.drain()
    except Exception:
        pass


async def pump_from_ws(ws, reader):
    try:
        while True:
            data = await reader.read(4096)
            if not data:
                break
            await ws.send(data)
    except Exception:
        pass


async def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("host", nargs="?", help="FC address (default: auto-discover)")
    ap.add_argument("--fc-port", type=int, default=5760)
    ap.add_argument("--listen-port", type=int, default=PORT)
    args = ap.parse_args()

    import websockets

    host = args.host or discover()
    if not host:
        raise SystemExit("no FC found on this network")
    print(f"bridging ws://127.0.0.1:{args.listen_port} -> {host}:{args.fc_port}", flush=True)

    async def handler(ws):
        await handle(ws, (host, args.fc_port))

    async with websockets.serve(handler, "127.0.0.1", args.listen_port, max_size=None):
        await asyncio.Future()


if __name__ == "__main__":
    try:
        asyncio.run(main())
    except KeyboardInterrupt:
        pass
