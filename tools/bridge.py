#!/usr/bin/env python3
"""Serve the Watcher Lab dashboard and relay its WebSocket to a device.

  bridge.py --to sim                     # starts the simulator in-process
  bridge.py --to qemu                    # tools/lab.sh qemu must be running
  bridge.py --to /dev/cu.usbmodemXXXX    # real Watcher over USB serial

Then open http://localhost:8800. (Chrome can also talk to a real Watcher directly over
Web Serial without this bridge.)

The bridge is line-transparent: every device line (WLP or log) goes to every browser as
one WebSocket text message, and browser messages go to the device unchanged. It only
inspects traffic to follow baud-rate switches on serial ports.
"""
from __future__ import annotations

import argparse
import asyncio
import json
import pathlib
import sys
import threading

from aiohttp import WSMsgType, web

sys.path.insert(0, str(pathlib.Path(__file__).parent))
from wlp import PREFIX, open_transport  # noqa: E402

ROOT = pathlib.Path(__file__).resolve().parent.parent
CONSOLE = ROOT / "console"
EMULATOR = ROOT / "emulator" / "web"


class Hub:
    def __init__(self, target: str):
        self.target = target
        self.clients: set[web.WebSocketResponse] = set()
        self.loop: asyncio.AbstractEventLoop | None = None
        self.transport = None
        self.pending_baud: dict[int, int] = {}
        self.status = "connecting"

    def start(self, loop):
        self.loop = loop
        threading.Thread(target=self._reader, daemon=True).start()

    def _broadcast(self, text: str):
        if self.loop:
            asyncio.run_coroutine_threadsafe(self._send_all(text), self.loop)

    async def _send_all(self, text: str):
        for ws in list(self.clients):
            try:
                await ws.send_str(text)
            except ConnectionError:
                self.clients.discard(ws)

    def _reader(self):
        import time
        while True:
            try:
                self.transport = open_transport(self.target)
                self.status = f"connected to {self.transport.name}"
                self._broadcast("#bridge " + json.dumps({"status": self.status, "target": self.target}))
                buf = b""
                while True:
                    data = self.transport.read()
                    if not data:
                        continue
                    buf += data
                    while b"\n" in buf:
                        line, buf = buf.split(b"\n", 1)
                        text = line.rstrip(b"\r").decode(errors="replace")
                        self._watch_baud(text)
                        self._broadcast(text)
            except Exception as e:  # noqa: BLE001
                self.status = f"disconnected: {e}"
                self._broadcast("#bridge " + json.dumps({"status": self.status, "target": self.target}))
                time.sleep(1.5)

    def _watch_baud(self, text: str):
        i = text.find(PREFIX.decode())
        if i < 0 or not self.pending_baud:
            return
        try:
            m = json.loads(text[i + len(PREFIX):])
        except json.JSONDecodeError:
            return
        if m.get("t") == "res" and m.get("id") in self.pending_baud:
            rate = self.pending_baud.pop(m["id"])
            if m.get("ok") and self.transport:
                self.transport.set_baud(rate)

    def write(self, text: str):
        i = text.find(PREFIX.decode())
        if i >= 0:
            try:
                m = json.loads(text[i + len(PREFIX):])
                if m.get("op") == "baud":
                    self.pending_baud[m.get("id")] = int(m.get("rate", 0))
            except (json.JSONDecodeError, ValueError):
                pass
        if self.transport:
            try:
                self.transport.write(text.encode() + b"\n")
            except OSError as e:  # device went away; the reader thread reconnects
                self.status = f"disconnected: {e}"


async def ws_handler(request):
    hub: Hub = request.app["hub"]
    ws = web.WebSocketResponse(max_msg_size=16 * 1024 * 1024)
    await ws.prepare(request)
    hub.clients.add(ws)
    await ws.send_str("#bridge " + json.dumps({"status": hub.status, "target": hub.target}))
    async for msg in ws:
        if msg.type == WSMsgType.TEXT:
            hub.write(msg.data)
    hub.clients.discard(ws)
    return ws


async def index(request):
    return web.FileResponse(CONSOLE / "index.html")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--to", default="sim", help="'sim', 'qemu', tcp://host:port, or a serial port")
    ap.add_argument("--port", type=int, default=8800)
    a = ap.parse_args()

    app = web.Application()
    hub = Hub(a.to)
    app["hub"] = hub
    app.router.add_get("/", index)
    app.router.add_get("/ws", ws_handler)
    if EMULATOR.exists():
        app.router.add_get("/emulator", lambda r: web.HTTPFound("/emulator/"))
        app.router.add_get("/emulator/", lambda r: web.FileResponse(EMULATOR / "index.html"))
        app.router.add_static("/emulator/", EMULATOR)
    app.router.add_static("/", CONSOLE)

    async def on_startup(app):
        loop = asyncio.get_running_loop()
        if a.to == "sim":
            import labsim
            loop.create_task(labsim.serve(5556))
            await asyncio.sleep(0.3)
        hub.start(loop)

    app.on_startup.append(on_startup)
    print(f"Watcher Lab console: http://localhost:{a.port}  emulator: http://localhost:{a.port}/emulator/  (device: {a.to})")
    web.run_app(app, host="127.0.0.1", port=a.port, print=None)


if __name__ == "__main__":
    main()
