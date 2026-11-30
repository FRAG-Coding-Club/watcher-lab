"""Watcher Lab Protocol (WLP v1) client. See protocol/PROTOCOL.md.

Transports: a serial port (real Watcher), TCP (QEMU's serial socket or the simulator).
"""
from __future__ import annotations

import base64
import json
import queue
import socket
import threading
import time
from dataclasses import dataclass, field
from typing import Callable, Optional

PREFIX = b"WLP1 "


class Transport:
    def write(self, data: bytes) -> None: ...
    def read(self) -> bytes: ...  # returns b"" on timeout, raises on close
    def close(self) -> None: ...
    def set_baud(self, rate: int) -> None: ...
    name = "?"


class TcpTransport(Transport):
    def __init__(self, host: str, port: int, timeout: float = 10.0):
        deadline = time.time() + timeout
        while True:
            try:
                self.sock = socket.create_connection((host, port), timeout=2)
                break
            except OSError:
                if time.time() > deadline:
                    raise
                time.sleep(0.3)
        self.sock.settimeout(0.2)
        self.name = f"tcp://{host}:{port}"

    def write(self, data: bytes) -> None:
        self.sock.sendall(data)

    def read(self) -> bytes:
        try:
            d = self.sock.recv(65536)
        except socket.timeout:
            return b""
        if not d:
            raise ConnectionError("connection closed")
        return d

    def close(self) -> None:
        self.sock.close()

    def set_baud(self, rate: int) -> None:
        pass  # baud is meaningless over TCP


class SerialTransport(Transport):
    def __init__(self, port: str, baud: int = 115200):
        import serial  # pyserial

        # Don't toggle DTR/RTS on open: on the Watcher's USB-UART bridge they drive reset/boot.
        self.ser = serial.Serial()
        self.ser.port = port
        self.ser.baudrate = baud
        self.ser.timeout = 0.2
        self.ser.dtr = False
        self.ser.rts = False
        self.ser.open()
        self.name = port

    def write(self, data: bytes) -> None:
        self.ser.write(data)

    def read(self) -> bytes:
        return self.ser.read(self.ser.in_waiting or 1)

    def close(self) -> None:
        self.ser.close()

    def set_baud(self, rate: int) -> None:
        time.sleep(0.05)
        self.ser.baudrate = rate


def open_transport(spec: str) -> Transport:
    """spec: 'tcp://host:port', 'qemu' (= tcp://127.0.0.1:5555), 'sim' (= tcp://127.0.0.1:5556), or a serial port path."""
    if spec == "qemu":
        spec = "tcp://127.0.0.1:5555"
    elif spec == "sim":
        spec = "tcp://127.0.0.1:5556"
    if spec.startswith("tcp://"):
        host, port = spec[6:].rsplit(":", 1)
        return TcpTransport(host, int(port))
    return SerialTransport(spec)


@dataclass
class RunOutcome:
    result: dict
    events: list = field(default_factory=list)
    blobs: dict = field(default_factory=dict)  # (stream, frame) -> bytes


class Client:
    """Line-oriented WLP client. Non-WLP lines are passed to on_log."""

    def __init__(self, transport: Transport, on_log: Optional[Callable[[str], None]] = None):
        self.t = transport
        self.on_log = on_log or (lambda s: None)
        self.on_message: Optional[Callable[[dict], None]] = None
        self._next_id = 1
        self._msgs: "queue.Queue[dict]" = queue.Queue()
        self._stop = False
        self._buf = b""
        self._rx = threading.Thread(target=self._reader, daemon=True)
        self._rx.start()

    # -------------------------------------------------------------- plumbing
    def _reader(self):
        while not self._stop:
            try:
                data = self.t.read()
            except Exception as e:  # noqa: BLE001
                self.on_log(f"[transport closed: {e}]")
                self._msgs.put({"t": "_closed"})
                return
            if not data:
                continue
            self._buf += data
            while b"\n" in self._buf:
                line, self._buf = self._buf.split(b"\n", 1)
                line = line.rstrip(b"\r")
                idx = line.find(PREFIX)
                if idx >= 0:
                    if idx > 0:
                        self.on_log(line[:idx].decode(errors="replace"))
                    try:
                        msg = json.loads(line[idx + len(PREFIX):])
                    except json.JSONDecodeError:
                        self.on_log("[bad WLP line] " + line.decode(errors="replace"))
                        continue
                    if self.on_message:
                        self.on_message(msg)
                    self._msgs.put(msg)
                elif line:
                    self.on_log(line.decode(errors="replace"))

    def close(self):
        self._stop = True
        self.t.close()

    def send(self, op: str, **kw) -> int:
        rid = self._next_id
        self._next_id += 1
        msg = {"id": rid, "op": op, **kw}
        self.t.write(PREFIX + json.dumps(msg, separators=(",", ":")).encode() + b"\n")
        return rid

    def _wait(self, pred, timeout: float, keep: Optional[list] = None) -> dict:
        deadline = time.time() + timeout
        while True:
            left = deadline - time.time()
            if left <= 0:
                raise TimeoutError("timed out waiting for device")
            try:
                m = self._msgs.get(timeout=min(left, 0.5))
            except queue.Empty:
                continue
            if m.get("t") == "_closed":
                raise ConnectionError("device connection closed")
            if pred(m):
                return m
            if keep is not None:
                keep.append(m)

    def request(self, op: str, timeout: float = 5.0, retries: int = 0, **kw) -> dict:
        """Send one request. `retries` re-sends on timeout: only use it for idempotent ops.
        A lost or corrupted line (dropped serial bytes) shows up as a timeout."""
        for attempt in range(retries + 1):
            rid = self.send(op, **kw)
            try:
                res = self._wait(lambda m: m.get("t") == "res" and m.get("id") == rid, timeout)
                break
            except TimeoutError:
                if attempt == retries:
                    raise
                self.on_log(f"[{op} timed out; retrying]")
        if not res.get("ok"):
            raise RuntimeError(f"{op} failed: {res.get('err')}")
        return res.get("data") or {}

    def sync(self) -> None:
        """Flush any half-received line on the device and confirm it is answering."""
        self.t.write(b"\n")
        self.request("hello", timeout=2.0, retries=4)

    # -------------------------------------------------------------- API
    def hello(self, retries: int = 5) -> dict:
        last = None
        for _ in range(retries):
            try:
                return self.request("hello", timeout=2.0)
            except TimeoutError as e:
                last = e
        raise last  # type: ignore[misc]

    def list_tests(self) -> list:
        return self.request("list")["tests"]

    def set_baud(self, rate: int) -> None:
        self.request("baud", rate=rate)
        self.t.set_baud(rate)

    def run(self, test: str, args: Optional[dict] = None, timeout: float = 120.0,
            on_event: Optional[Callable[[dict], None]] = None) -> RunOutcome:
        self.request("run", test=test, args=args or {})
        out = RunOutcome(result={})
        partial: dict = {}
        deadline = time.time() + timeout
        while True:
            m = self._wait(lambda m: True, max(0.1, deadline - time.time()))
            t = m.get("t")
            if t == "result" and m.get("test") == test:
                out.result = m
                return out
            if t == "evt":
                out.events.append(m)
                if on_event:
                    on_event(m)
            elif t == "blob":
                key = (m["stream"], m["frame"])
                partial.setdefault(key, {})[m["seq"]] = m["b64"]
                if len(partial[key]) == m["n"]:
                    out.blobs[key] = base64.b64decode("".join(partial[key][i] for i in range(m["n"])))
                    del partial[key]
                if on_event:
                    on_event(m)

    def upload(self, pcm: bytes, chunk: int = 1536) -> None:
        """Send a 16 kHz mono PCM16 clip to the device's clip slot (used by wake.eval).
        Chunks are idempotent by seq, so timeouts are retried."""
        n = max(1, (len(pcm) + chunk - 1) // chunk)
        for attempt in range(2):
            try:
                for seq in range(n):
                    part = pcm[seq * chunk:(seq + 1) * chunk]
                    self.request("upload", timeout=5.0, retries=3, seq=seq, n=n,
                                 b64=base64.b64encode(part).decode())
                return
            except RuntimeError as e:
                # The device lost its place (e.g. it rebooted mid-clip): start the clip over once.
                if "out-of-order" not in str(e) or attempt:
                    raise
                self.on_log("[upload restarted from seq 0]")

    def stop(self) -> None:
        self.request("stop")
