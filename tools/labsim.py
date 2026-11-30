#!/usr/bin/env python3
"""Simulated Watcher speaking WLP v1 over TCP (default port 5556).

Every number it produces is invented. Responses carry platform "sim", which the dashboard
and report generator always flag. Its only purpose is to develop and demo the host-side UI
before hardware arrives.
"""
from __future__ import annotations

import argparse
import asyncio
import base64
import io
import json
import math
import pathlib
import random
import time

ROOT = pathlib.Path(__file__).resolve().parent.parent
CATALOG = json.loads((ROOT / "protocol/catalog.json").read_text())
PREFIX = b"WLP1 "


def face_frame(t: float, w: int = 240, h: int = 240) -> tuple[bytes, list]:
    """A synthetic frame with a cartoon face drifting around (for the face-ID tests)."""
    from PIL import Image, ImageDraw

    img = Image.new("RGB", (w, h), (36, 44, 58))
    d = ImageDraw.Draw(img)
    cx, cy = int(w / 2 + 45 * math.sin(t * 0.6)), int(h / 2 + 15 * math.sin(t * 0.9))
    d.ellipse([cx - 45, cy - 58, cx + 45, cy + 58], fill=(232, 192, 160))
    for ex in (-17, 17):
        d.ellipse([cx + ex - 6, cy - 18, cx + ex + 6, cy - 8], fill=(40, 40, 40))
    d.arc([cx - 20, cy + 5, cx + 20, cy + 35], 20, 160, fill=(150, 60, 60), width=4)
    d.text((6, 6), "SIMULATED", fill=(255, 80, 200))
    buf = io.BytesIO()
    img.save(buf, "JPEG", quality=70)
    return buf.getvalue(), [{"x": cx, "y": cy, "w": 96, "h": 124}]


def jpeg_frame(t: float, w: int = 240, h: int = 240) -> tuple[bytes, list]:
    """A synthetic camera frame: gradient background and a moving 'person' blob."""
    from PIL import Image, ImageDraw

    img = Image.new("RGB", (w, h))
    d = ImageDraw.Draw(img)
    for y in range(0, h, 4):
        c = int(40 + 30 * math.sin(y / 30 + t))
        d.rectangle([0, y, w, y + 4], fill=(c, c + 10, c + 25))
    cx = int(w / 2 + 70 * math.sin(t * 0.8))
    cy = int(h / 2 + 30 * math.sin(t * 1.3))
    bw, bh = 60, 110
    d.ellipse([cx - 16, cy - bh // 2, cx + 16, cy - bh // 2 + 32], fill=(230, 190, 160))
    d.rounded_rectangle([cx - bw // 2, cy - bh // 2 + 30, cx + bw // 2, cy + bh // 2], 10, fill=(70, 120, 200))
    d.text((6, 6), "SIMULATED", fill=(255, 80, 200))
    buf = io.BytesIO()
    img.save(buf, "JPEG", quality=70)
    boxes = [{"x": cx, "y": cy, "w": bw, "h": bh, "score": random.randint(80, 95), "target": 0}]
    return buf.getvalue(), boxes



def mirror_frame(t: float, size: int) -> tuple[bytes, list]:
    """A synthetic raw camera frame for toy.mirror: a room with a waving figure, so the effects have edges,
    colours and motion to work on."""
    from PIL import Image, ImageDraw

    img = Image.new("RGB", (size, size), (52, 60, 72))
    d = ImageDraw.Draw(img)
    k = size / 240
    d.rectangle([0, int(170 * k), size, size], fill=(120, 96, 70))  # floor
    d.rectangle([int(150 * k), int(30 * k), int(225 * k), int(110 * k)], fill=(150, 200, 235))  # window
    d.line([int(187 * k), int(30 * k), int(187 * k), int(110 * k)], fill=(70, 70, 80), width=max(1, int(3 * k)))
    d.rectangle([int(15 * k), int(120 * k), int(60 * k), int(200 * k)], fill=(200, 60, 50))  # chair
    cx = int(size / 2 + 50 * k * math.sin(t * 0.7))
    d.ellipse([cx - int(18 * k), int(55 * k), cx + int(18 * k), int(93 * k)], fill=(230, 190, 160))  # head
    d.rounded_rectangle([cx - int(30 * k), int(92 * k), cx + int(30 * k), int(200 * k)], int(10 * k), fill=(60, 110, 200))
    ang = math.sin(t * 4) * 0.9  # waving arm
    ax, ay = cx + int(28 * k), int(105 * k)
    d.line([ax, ay, ax + int(45 * k * math.cos(-0.9 + ang)), ay + int(45 * k * math.sin(-0.9 + ang))],
           fill=(230, 190, 160), width=max(2, int(9 * k)))
    # The UI flips frames like a mirror: stamp the label pre-flipped, top centre, so it reads on the round screen.
    tag = Image.new("RGB", (64, 14), (52, 60, 72))
    ImageDraw.Draw(tag).text((4, 1), "SIMULATED", fill=(255, 80, 200))
    tag = tag.transpose(Image.FLIP_LEFT_RIGHT).resize((int(64 * k), int(14 * k)))
    img.paste(tag, (size // 2 - tag.width // 2, int(size * 0.24)))
    buf = io.BytesIO()
    img.save(buf, "JPEG", quality=75)
    return buf.getvalue(), []


def visitor_frame(now: dict) -> bytes:
    """A 240x240 'arrival' picture for toy.visitors: whoever is there now, drawn simply."""
    from PIL import Image, ImageDraw

    img = Image.new("RGB", (240, 240), (40, 46, 58))
    d = ImageDraw.Draw(img)
    d.rectangle([0, 170, 240, 240], fill=(90, 80, 70))
    x = 40
    for _ in range(now.get("person", 0)):
        d.ellipse([x, 50, x + 34, 84], fill=(230, 190, 160))
        d.rounded_rectangle([x - 8, 84, x + 42, 190], 8, fill=(random.randint(40, 200), 110, 200))
        x += 70
    for _ in range(now.get("cat", 0)):
        d.ellipse([x, 140, x + 50, 185], fill=(240, 150, 60))
        d.polygon([(x + 5, 145), (x + 12, 125), (x + 20, 142)], fill=(240, 150, 60))
        d.polygon([(x + 30, 142), (x + 38, 125), (x + 45, 145)], fill=(240, 150, 60))
        x += 60
    for _ in range(now.get("dog", 0)):
        d.rounded_rectangle([x, 130, x + 70, 180], 12, fill=(150, 110, 70))
        d.ellipse([x + 50, 105, x + 85, 140], fill=(150, 110, 70))
        x += 80
    d.text((6, 6), "SIMULATED", fill=(255, 80, 200))
    buf = io.BytesIO()
    img.save(buf, "JPEG", quality=75)
    return buf.getvalue()

class SimDevice:
    def __init__(self, writer: asyncio.StreamWriter):
        self.w = writer
        self.running: asyncio.Task | None = None
        self.stop_flag = False
        self.t0 = time.time()

    async def send(self, obj: dict):
        self.w.write(PREFIX + json.dumps(obj, separators=(",", ":")).encode() + b"\n")
        await self.w.drain()

    async def log(self, msg: str):
        self.w.write(f"I ({int((time.time() - self.t0) * 1000)}) sim: {msg}\n".encode())
        await self.w.drain()

    def tests(self):
        out = []
        for t in CATALOG["tests"]:
            c = dict(t)
            c["available"] = not t.get("planned")
            c["why_unavailable"] = "planned, not implemented yet" if t.get("planned") else None
            out.append(c)
        return out

    async def handle(self, msg: dict):
        rid, op = msg.get("id", 0), msg.get("op")
        if op == "hello":
            await self.send({"id": rid, "t": "res", "ok": True, "data": {
                "proto": 1, "fw": "sim-0.1", "platform": "sim", "chip": "esp32s3", "cores": 2,
                "cpu_mhz": 240, "flash_mb": 32, "psram_mb": 8, "idf": "sim",
                "uptime_ms": int((time.time() - self.t0) * 1000), "baud": 115200}})
        elif op == "list":
            await self.send({"id": rid, "t": "res", "ok": True, "data": {"tests": self.tests()}})
        elif op == "run":
            tid = msg.get("test")
            desc = next((t for t in CATALOG["tests"] if t["id"] == tid), None)
            if not desc:
                await self.send({"id": rid, "t": "res", "ok": False, "err": "unknown test"})
            elif self.running and not self.running.done():
                await self.send({"id": rid, "t": "res", "ok": False, "err": "busy"})
            else:
                await self.send({"id": rid, "t": "res", "ok": True, "data": {"test": tid}})
                self.stop_flag = False
                self.running = asyncio.create_task(self.run(desc, msg.get("args") or {}))
        elif op == "stop":
            had = bool(self.running and not self.running.done())
            self.stop_flag = True
            await self.send({"id": rid, "t": "res", "ok": True, "data": {"stopping": had}})
        elif op == "upload":
            if msg.get("seq") == 0:
                self.clip = b""
            self.clip = getattr(self, "clip", b"") + base64.b64decode(msg.get("b64", ""))
            self.clip_complete = msg.get("seq") == msg.get("n", 1) - 1
            await self.send({"id": rid, "t": "res", "ok": True,
                             "data": {"bytes": len(self.clip), "complete": self.clip_complete}})
        elif op == "baud":
            await self.send({"id": rid, "t": "res", "ok": True, "data": {"rate": msg.get("rate")}})
        else:
            await self.send({"id": rid, "t": "res", "ok": False, "err": "unknown op"})

    # ------------------------------------------------------------------ tests
    async def run(self, desc: dict, args: dict):
        tid = desc["id"]
        res = {"t": "result", "test": tid, "status": "pass", "platform": "sim", "metrics": [],
               "notes": "Simulated result; values are invented.", "error": None}
        start = time.time()
        await self.log(f"run {tid}")
        if desc.get("planned"):
            res.update(status="skip", notes="planned, not implemented yet")
        else:
            fn = getattr(self, "t_" + tid.replace(".", "_"), None)
            if fn:
                await fn(res, args)
            else:
                await self.generic(desc, res)
        if self.stop_flag and res["status"] == "pass":
            res["status"] = "stopped"
        res["duration_ms"] = int((time.time() - start) * 1000)
        await self.send(res)

    def m(self, res, name, value, unit="", better=None):
        res["metrics"].append({"name": name, "value": round(value, 3), "unit": unit, **({"better": better} if better else {})})

    async def generic(self, desc, res):
        for p in (25, 50, 75, 100):
            if self.stop_flag:
                break
            await self.send({"t": "evt", "kind": "progress", "test": desc["id"], "pct": p, "msg": "simulating"})
            await asyncio.sleep(0.25)
        self.m(res, "sim_value", random.uniform(10, 100), "units")

    async def evt(self, tid, kind, **kw):
        await self.send({"t": "evt", "kind": kind, "test": tid, **kw})

    async def t_cpu_int(self, res, args):
        await asyncio.sleep(min(args.get("seconds", 2), 3))
        a, b = random.uniform(9e4, 1e5), random.uniform(9e4, 1e5)
        self.m(res, "core0", a, "iter/s", "higher")
        self.m(res, "core1", b, "iter/s", "higher")
        self.m(res, "dual", (a + b) * 0.97, "iter/s", "higher")

    async def t_mic_level(self, res, args):
        tid, hist = "mic.level", []
        while not self.stop_flag and len(hist) < 1200:
            vals = []
            for _ in range(4):
                speaking = math.sin(time.time() * 0.7) > 0.3
                v = (-28 if speaking else -62) + random.gauss(0, 3)
                vals.append(round(v, 1))
                hist.append(v)
            await self.evt(tid, "series", name="rms_dbfs", v=vals, peak=[round(x + 9, 1) for x in vals])
            await asyncio.sleep(0.2)
        hist.sort()
        self.m(res, "noise_floor", hist[len(hist) // 10], "dBFS", "lower")
        self.m(res, "median_level", hist[len(hist) // 2], "dBFS")

    async def t_mic_spectrum(self, res, args):
        n = 0
        while not self.stop_flag and n < 1000:
            f0 = 400 + 300 * math.sin(time.time())
            bins = []
            for b in range(64):
                f = 60 * (8000 / 60) ** (b / 64)
                level = -80 + 10 * random.random()
                for h in (1, 2, 3):
                    level = max(level, -20 - 12 * (h - 1) - 60 * abs(math.log2(f / (f0 * h))))
                bins.append(round(level))
            await self.evt("mic.spectrum", "spectrum", bins=bins, f_lo=60, f_hi=8000, dominant_hz=round(f0))
            n += 1
            await asyncio.sleep(0.1)
        self.m(res, "frames", n * 3)

    async def t_himax_camera(self, res, args):
        frame = 0
        t0 = time.time()
        while not self.stop_flag and time.time() - t0 < 120:
            jpg, boxes = jpeg_frame(time.time())
            await self.evt("himax.camera", "boxes", frame=frame, w=240, h=240, boxes=boxes)
            b64 = base64.b64encode(jpg).decode()
            chunks = [b64[i:i + 4096] for i in range(0, len(b64), 4096)]
            for seq, ch in enumerate(chunks):
                await self.send({"t": "blob", "test": "himax.camera", "stream": "jpeg", "frame": frame,
                                 "seq": seq, "n": len(chunks), "mime": "image/jpeg", "b64": ch})
            frame += 1
            await asyncio.sleep(0.1)
        secs = time.time() - t0
        self.m(res, "fps_delivered", frame / secs, "frames/s", "higher")

    async def send_frame(self, tid, frame, jpg, boxes):
        await self.evt(tid, "boxes", frame=frame, w=240, h=240, boxes=boxes)
        b64 = base64.b64encode(jpg).decode()
        chunks = [b64[i:i + 4096] for i in range(0, len(b64), 4096)]
        for seq, ch in enumerate(chunks):
            await self.send({"t": "blob", "test": tid, "stream": "jpeg", "frame": frame,
                             "seq": seq, "n": len(chunks), "mime": "image/jpeg", "b64": ch})

    async def t_face_enroll(self, res, args):
        want, got, frame = args.get("samples", 5), 0, 0
        self.people = getattr(self, "people", [])
        name = args.get("name", "auto")
        name = f"Person {len(self.people) + 1}" if name == "auto" else name
        while got < want and not self.stop_flag:
            jpg, boxes = face_frame(time.time())
            for b in boxes:
                b.update(score=0, target=0, label="enrolling")
            await self.send_frame("face.enroll", frame, jpg, boxes)
            frame += 1
            if frame % 3 == 0:
                got += 1
                await self.evt("face.enroll", "progress", pct=got * 100 // want, msg="capturing")
            await asyncio.sleep(0.15)
        if got >= want and name not in self.people:
            self.people.append(name)
        self.m(res, "samples", got)
        self.m(res, "people_enrolled", len(self.people))
        res["notes"] = f'Simulated: enrolled "{name}". Values are invented.'

    async def t_face_id(self, res, args):
        people = getattr(self, "people", []) or ["Person 1"]
        frame, known, last = 0, 0, None
        t0 = time.time()
        while not self.stop_flag and time.time() - t0 < args.get("seconds", 120):
            jpg, boxes = face_frame(time.time())
            who = people[int(time.time() / 6) % len(people)] if math.sin(time.time() * 0.4) > -0.6 else "unknown"
            sim = random.randint(55, 80) if who != "unknown" else random.randint(5, 25)
            for b in boxes:
                b.update(score=sim, target=0, label=who)
            if who != "unknown":
                known += 1
                if who != last:
                    await self.evt("face.id", "identity", name=who, similarity=sim / 100)
            last = who
            await self.send_frame("face.id", frame, jpg, boxes)
            frame += 1
            await asyncio.sleep(0.15)
        self.m(res, "fps", frame / max(0.1, time.time() - t0), "frames/s", "higher")
        self.m(res, "recognised", known)

    async def t_face_db(self, res, args):
        if args.get("action") == "forget_all":
            self.people = []
        res["data"] = {"people": [{"name": p, "samples": 5} for p in getattr(self, "people", [])]}
        self.m(res, "people_enrolled", len(getattr(self, "people", [])))

    async def t_wake_custom(self, res, args):
        args = {**args, "word": "Hey Rock"}
        await self.t_wake_word(res, args)

    async def t_wake_custom_eval(self, res, args):
        await self.t_wake_eval(res, args)

    async def t_knob_input(self, res, args):
        pos, steps = 0, 0
        while not self.stop_flag:
            await asyncio.sleep(random.uniform(0.05, 0.4))
            if random.random() < 0.1:
                await self.evt("knob.input", "input", src="button", down=True, t_ms=int(time.time() * 1000))
                continue
            d = random.choice((-1, 1, 1))
            pos += d
            steps += 1
            await self.evt("knob.input", "input", src="knob", dir=d, pos=pos, t_ms=int(time.time() * 1000))
        self.m(res, "steps", steps)

    async def t_touch_trace(self, res, args):
        n = 0
        while not self.stop_flag:
            t = time.time()
            xy = []
            for i in range(8):
                tt = t + i * 0.01
                xy += [int(206 + 150 * math.sin(tt * 1.7)), int(206 + 150 * math.sin(tt * 2.3))]
            n += 8
            await self.evt("touch.trace", "touch", xy=xy)
            await asyncio.sleep(0.05)
        self.m(res, "touch_reports", n)

    async def t_wake_word(self, res, args):
        word = {"wn9_hiesp": "Hi,ESP", "wn10_hiesp": "Hi,ESP", "wn9_jarvis_tts": "Jarvis",
                "wn9_computer_tts": "Computer", "wn9_heywillow_tts": "Hey,Willow"}.get(args.get("word", "wn9_hiesp"), args.get("word", "Hi,ESP"))
        await self.evt("wake.word", "wake_ready", word=word)
        t0, dets, frames = time.time(), 0, []
        while not self.stop_flag and time.time() - t0 < args.get("seconds", 60):
            await asyncio.sleep(0.5)
            f = random.gauss(3.2, 0.3)
            frames.append(f)
            await self.evt("wake.word", "series", name="frame_ms", v=[round(f, 2)], level_dbfs=random.randint(-70, -30))
            if random.random() < 0.06:
                dets += 1
                await self.evt("wake.word", "wake", word=word, t_ms=int((time.time() - t0) * 1000),
                               onset_to_detect_ms=random.randint(450, 900))
        secs = time.time() - t0
        self.m(res, "detections", dets)
        self.m(res, "detections_per_hour", dets / secs * 3600, "/h")
        self.m(res, "frame_compute_avg", sum(frames) / max(1, len(frames)), "ms", "lower")
        self.m(res, "cpu_load_one_core", sum(frames) / max(1, len(frames)) / 32 * 100, "%", "lower")

    async def t_wake_eval(self, res, args):
        if not getattr(self, "clip_complete", False):
            res.update(status="skip", notes="No clip uploaded.")
            return
        await asyncio.sleep(0.3)
        n = len(self.clip) // 2
        hit = random.random() < 0.8
        self.m(res, "detected", 1 if hit else 0)
        self.m(res, "detections", 1 if hit else 0)
        self.m(res, "first_detect_at", n / 16 - random.randint(100, 400) if hit else -1, "ms")
        self.m(res, "clip_length", n / 16, "ms")
        self.m(res, "frame_compute", random.gauss(3.2, 0.2), "ms", "lower")
        self.m(res, "model_psram", 314, "KB", "lower")

    async def t_lcd_showcase(self, res, args):
        fpss = []
        while not self.stop_flag and len(fpss) < 60:
            f = random.gauss(28, 2)
            fpss.append(f)
            await self.evt("lcd.showcase", "series", name="fps", v=[round(f, 1)])
            await asyncio.sleep(0.5)
        self.m(res, "avg_fps", sum(fpss) / len(fpss), "frames/s", "higher")

    # ------------------------------------------------------------------ toybox
    async def t_toy_eyes(self, res, args):
        # One person wandering smoothly, leaving the frame for a few seconds now and then (the eyes then wander).
        frame, t0 = 0, time.time()
        while not self.stop_flag:
            t = time.time() - t0
            boxes = []
            if math.sin(t * 0.25) > -0.8:
                boxes.append({"x": int(120 + 75 * math.sin(t * 0.7)), "y": int(115 + 45 * math.sin(t * 0.53 + 1)),
                              "w": 70, "h": 120, "score": random.randint(78, 95), "target": 0})
            await self.evt("toy.eyes", "boxes", frame=frame, w=240, h=240, boxes=boxes)
            frame += 1
            await asyncio.sleep(0.1)
        self.m(res, "results_per_s", frame / max(0.1, time.time() - t0), "results/s", "higher")

    async def t_toy_theremin(self, res, args):
        await self.evt("toy.theremin", "synth_ready")
        t0 = time.time()
        while not self.stop_flag:
            await asyncio.sleep(0.1)
        secs = time.time() - t0
        self.m(res, "played", secs * random.uniform(0.3, 0.6), "s")
        self.m(res, "touches", int(secs / random.uniform(2, 4)))
        self.m(res, "tx_underrun_blocks", 0, "", "lower")
        res["notes"] += " Touch to sound: up to 15 ms touch poll + 5 ms block + 15 ms I2S queue."

    async def t_toy_plasma(self, res, args):
        ran = 0  # like the firmware, report only the phases that ran
        for pct, msg in ((0, "one core"), (50, "two cores")):
            if self.stop_flag:
                break
            await self.evt("toy.plasma", "progress", pct=pct, msg=msg)
            await asyncio.sleep(1.5)
            ran += not self.stop_flag
        one, two = random.gauss(38, 1.5), random.gauss(68, 2)
        if ran >= 1:
            self.m(res, "fps_one_core", one, "frames/s", "higher")
            self.m(res, "frame_ms_one_core", 1000 / one, "ms", "lower")
        if ran == 2:
            self.m(res, "fps_two_cores", two, "frames/s", "higher")
            self.m(res, "frame_ms_two_cores", 1000 / two, "ms", "lower")
            self.m(res, "dual_core_speedup", two / one, "x", "higher")

    async def t_toy_stress(self, res, args):
        tid, seconds = "toy.stress", max(10, min(600, int(args.get("seconds", 60))))
        t0, scans, temp0, temps, free_min, drops = time.time(), 0, random.uniform(36, 40), [], 999, 0
        next_scan = 2.5
        while True:
            el = time.time() - t0
            last = self.stop_flag or el >= seconds
            temp = temp0 + 16 * (1 - math.exp(-el / 90)) + random.gauss(0, 0.3)
            temps.append(temp)
            if el >= next_scan:
                scans += 1
                next_scan += random.uniform(2.2, 3.0)
            free_kb = int(random.gauss(42, 4))
            free_min = min(free_min, free_kb)
            drops += random.random() < 0.01
            pct = min(100, int(el * 100 / seconds))
            await self.evt(tid, "stress", t_s=round(el, 1), temp_c=round(temp, 1),
                           cpu0_mops=round(random.gauss(170, 3), 1), cpu1_mops=round(random.gauss(172, 3), 1),
                           wifi_scans=scans, wifi_aps=random.randint(8, 16), npu_fps=round(random.gauss(9.6, 0.4), 1),
                           int_free_kb=free_kb, audio_dropped=drops, pct=pct)
            await self.evt(tid, "progress", pct=pct, msg="burn-in")
            if last:
                break
            await asyncio.sleep(0.5)
        secs = time.time() - t0
        self.m(res, "temp_start", temps[0], "C")
        self.m(res, "temp_max", max(temps), "C", "lower")
        self.m(res, "temp_rise", max(temps) - temps[0], "C", "lower")
        self.m(res, "cpu_mops_total", random.gauss(340, 5), "M ops/s", "higher")
        self.m(res, "wifi_scans", scans)
        self.m(res, "npu_results_per_s", random.gauss(9.5, 0.3), "results/s", "higher")
        self.m(res, "dropped_audio_blocks", drops, "", "lower")
        self.m(res, "tx_underrun_blocks", 0, "", "lower")
        self.m(res, "internal_free_min_kb", free_min, "KB", "higher")
        await self.log(f"burn-in done: {secs:.1f} s")

    # ------------------------------------------------------------------ Himax toys (tests_himax_toys.c)
    async def t_toy_rps(self, res, args):
        # One round per run, like the firmware: count with a live guess, reveal at "shoot", then the result.
        tid, hands = "toy.rps", ["rock", "paper", "scissors"]
        await self.evt(tid, "rps", phase="ready", beat=0, see_score=0, you_score=0)
        await asyncio.sleep(0.6)
        me, you = random.randrange(3), (random.randrange(3) if random.random() > 0.12 else -1)
        for beat in range(4):
            if self.stop_flag:
                res["notes"] = "Stopped before \"shoot\"."
                return
            see = random.choice([-1, 0, 1, 2]) if beat < 3 else you
            kw = {"see": hands[see]} if see >= 0 else {}
            if beat == 3:
                kw["me"] = hands[me]
            await self.evt(tid, "rps", phase="count" if beat < 3 else "shoot", beat=beat, see_score=0, you_score=0, **kw)
            await asyncio.sleep(0.65)
        out = None if you < 0 else {0: 0, 1: 1, 2: -1}[(you - me) % 3]
        kw = {"me": hands[me]}
        if you >= 0:
            kw.update(you=hands[you], outcome=out)
        await self.evt(tid, "rps", phase="result", beat=4, see_score=0, you_score=random.randint(60, 95), **kw)
        self.m(res, "model_switch", random.gauss(72, 4), "ms", "lower")
        self.m(res, "first_result", random.gauss(250, 15), "ms", "lower")
        self.m(res, "results_per_s", random.gauss(10.4, 0.2), "results/s", "higher")
        if you >= 0:
            self.m(res, "you", you)
            self.m(res, "watcher", me)
            self.m(res, "outcome", out)
            self.m(res, "your_score", random.randint(60, 95), "%")
            res["notes"] += f" You: {hands[you]}, Watcher: {hands[me]}."
        else:
            res["notes"] += f" No hand seen. The Watcher had {hands[me]}."

    async def t_toy_pong(self, res, args):
        # A person swaying side to side, out of view now and then (the UI then shows its hint).
        frame, t0, seen = 0, time.time(), 0
        while not self.stop_flag:
            t = time.time() - t0
            boxes = []
            if math.sin(t * 0.21) > -0.85:
                seen += 1
                boxes.append({"x": int(120 + 85 * math.sin(t * 0.9)), "y": 130, "w": 80, "h": 170,
                              "score": random.randint(80, 95), "target": 0})
            await self.evt("toy.pong", "boxes", frame=frame, w=240, h=240, boxes=boxes)
            frame += 1
            await asyncio.sleep(0.095)
        self.m(res, "model_switch", random.gauss(75, 4), "ms", "lower")
        self.m(res, "results_per_s", frame / max(0.1, time.time() - t0), "results/s", "higher")
        self.m(res, "person_seen", 100 * seen / max(1, frame), "%")

    async def t_toy_mirror(self, res, args):
        # Synthetic raw frames at the sensor size; the effects themselves run in the UI, in the browser too.
        size = {0: 240, 1: 416, 2: 480}.get(int(args.get("sensor", 1)), 416)
        await self.evt("toy.mirror", "mirror", fx=int(args.get("fx", 0)), sensor=int(args.get("sensor", 1)))
        frame, t0 = 0, time.time()
        while not self.stop_flag:
            jpg, _ = mirror_frame(time.time() - t0, size)
            b64 = base64.b64encode(jpg).decode()
            chunks = [b64[i:i + 4096] for i in range(0, len(b64), 4096)]
            for seq, ch in enumerate(chunks):
                await self.send({"t": "blob", "test": "toy.mirror", "stream": "jpeg", "frame": frame,
                                 "seq": seq, "n": len(chunks), "mime": "image/jpeg", "b64": ch})
            frame += 1
            await asyncio.sleep(0.12)
        secs = time.time() - t0
        self.m(res, "fps_from_chip", random.gauss(14.4, 0.2), "frames/s", "higher")
        self.m(res, "fps_shown", frame / secs, "frames/s", "higher")
        self.m(res, "frame_width", size, "px")
        self.m(res, "frame_height", size, "px")

    async def t_toy_visitors(self, res, args):
        # Scripted visits: someone walks in, a cat follows, both leave. Each arrival's picture goes first (the
        # browser decodes it asynchronously), then its "visit" event.
        tid, t0, vid = "toy.visitors", time.time(), 0
        now = {"cat": 0, "dog": 0, "person": 0}
        await self.evt(tid, "visit", ev="start", n=0, t_s=0, id=0, now=dict(now))
        script = [(2, "arrive", "person"), (5, "arrive", "cat"), (9, "leave", "person"), (11, "arrive", "dog"),
                  (13, "leave", "cat"), (16, "leave", "dog"), (18, "arrive", "person"), (24, "leave", "person")]
        i = 0  # events so far; the script repeats every 26 s
        while not self.stop_flag:
            t = time.time() - t0
            at, ev, cls = script[i % len(script)]
            if t >= at + 26 * (i // len(script)):
                if ev == "arrive":
                    vid += 1
                    now[cls] += 1
                    jpg = visitor_frame(now)
                    b64 = base64.b64encode(jpg).decode()
                    await self.send({"t": "blob", "test": tid, "stream": "jpeg", "frame": vid, "seq": 0, "n": 1,
                                     "mime": "image/jpeg", "b64": b64})
                    await asyncio.sleep(0.25)
                else:
                    now[cls] = max(0, now[cls] - 1)
                await self.evt(tid, "visit", ev=ev, cls=cls, n=1, t_s=round(time.time() - t0, 1), id=vid, now=dict(now))
                i += 1
            await asyncio.sleep(0.1)
        self.m(res, "results_per_s", random.gauss(10.2, 0.3), "results/s", "higher")
        self.m(res, "visits", vid)


async def serve(port: int):
    async def on_client(reader: asyncio.StreamReader, writer: asyncio.StreamWriter):
        dev = SimDevice(writer)
        writer.write(b"ESP-ROM:simulated\nI (0) sim: Watcher Lab SIMULATOR - all data is invented\n")
        try:
            while True:
                line = await reader.readline()
                if not line:
                    break
                idx = line.find(PREFIX)
                if idx >= 0:
                    try:
                        await dev.handle(json.loads(line[idx + len(PREFIX):]))
                    except json.JSONDecodeError:
                        pass
        except (ConnectionError, asyncio.IncompleteReadError):
            pass
        finally:
            dev.stop_flag = True
            writer.close()

    for attempt in range(20):  # a previous instance may still be releasing the port
        try:
            server = await asyncio.start_server(on_client, "127.0.0.1", port)
            break
        except OSError:
            if attempt == 19:
                raise
            await asyncio.sleep(0.5)
    print(f"Watcher Lab simulator on tcp://127.0.0.1:{port} (all data invented)")
    async with server:
        await server.serve_forever()


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--port", type=int, default=5556)
    asyncio.run(serve(ap.parse_args().port))
