#!/usr/bin/env python3
"""Watcher Lab command-line runner.

  labctl.py --to qemu hello
  labctl.py --to /dev/cu.usbmodemXXXX list
  labctl.py --to sim run cpu.int seconds=3
  labctl.py --to qemu suite --out reports/        # run every available test, save JSON + Markdown
  labctl.py --to qemu catalog-check                # compare the device's catalog with protocol/catalog.json
  labctl.py --to qemu wake-eval --word wn9_hiesp   # run WakeNet over corpus/ (tools/wake_corpus.py)
  labctl.py --to /dev/cu.X record-wake --takes 20  # record "Hey Rock" takes through the Watcher's mic
"""
from __future__ import annotations

import argparse
import datetime as dt
import json
import pathlib
import sys

sys.path.insert(0, str(pathlib.Path(__file__).parent))
from wlp import Client, open_transport  # noqa: E402

ROOT = pathlib.Path(__file__).resolve().parent.parent
NOT_MEASURED = {"qemu": "QEMU (functional only, timings are NOT measurements)",
                "sim": "SIMULATOR (all numbers are invented)",
                "emu": "BROWSER EMULATOR (measured in a browser, not on the device)"}


def parse_kv(items):
    out = {}
    for it in items:
        k, _, v = it.partition("=")
        try:
            out[k] = int(v)
        except ValueError:
            out[k] = v
    return out


def fmt_metrics(res: dict) -> str:
    ms = res.get("metrics") or []
    return ", ".join(f"{m['name']}={m['value']:.4g}{(' ' + m['unit']) if m.get('unit') else ''}" for m in ms)


def print_result(res: dict):
    tag = res.get("platform", "?")
    warn = " [NOT A MEASUREMENT]" if tag in NOT_MEASURED else ""
    print(f"{res['test']:<16} {res['status']:<8} {res.get('duration_ms', 0):>6.0f} ms  [{tag}]{warn}")
    if res.get("metrics"):
        print("    " + fmt_metrics(res))
    if res.get("notes"):
        print("    note: " + res["notes"])
    if res.get("error"):
        print("    error: " + res["error"])


def markdown_report(hello: dict, results: list) -> str:
    plat = hello.get("platform", "?")
    lines = [f"# Watcher Lab report, {dt.datetime.now():%Y-%m-%d %H:%M}", ""]
    if plat in NOT_MEASURED:
        lines += [f"> **Platform: {NOT_MEASURED[plat]}.** Use these results to check that code paths work,"
                  " not to judge performance.", ""]
    lines += [f"- Platform: `{plat}`, firmware {hello.get('fw')}, ESP-IDF {hello.get('idf')}",
              f"- Chip: {hello.get('chip')} x{hello.get('cores')} @ {hello.get('cpu_mhz')} MHz,"
              f" flash {hello.get('flash_mb')} MB, PSRAM {hello.get('psram_mb')} MB", "",
              "| Test | Status | Key metrics | Notes |", "|---|---|---|---|"]
    for r in results:
        notes = (r.get("error") or r.get("notes") or "").replace("|", "/")
        lines.append(f"| `{r['test']}` | {r['status']} | {fmt_metrics(r).replace('|', '/')} | {notes} |")
    return "\n".join(lines) + "\n"


# A suite must not enrol whoever happens to be in front of the camera (it did once, 2026-12-01).
SAVES_FACES = {"face.enroll"}


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--to", required=True, help="serial port, 'qemu', 'sim', or tcp://host:port")
    ap.add_argument("--baud", type=int, default=0, help="switch to this baud after connecting (serial only)")
    ap.add_argument("-v", "--verbose", action="store_true", help="print device log lines")
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("hello")
    sub.add_parser("list")
    r = sub.add_parser("run")
    r.add_argument("test")
    r.add_argument("args", nargs="*", help="key=value")
    s = sub.add_parser("suite")
    s.add_argument("--out", default=str(ROOT / "reports"))
    s.add_argument("--only", default="", help="comma-separated groups or test ids")
    s.add_argument("--include-streams", action="store_true", help="also run stream/demo tests (10 s each)")
    sub.add_parser("catalog-check")
    w = sub.add_parser("wake-eval", help="run WakeNet over a WAV corpus and score it")
    w.add_argument("--word", default="wn9_hiesp", help="model: esp-sr (wn9_hiesp, wn10_hiesp, wn9_jarvis_tts, ...) or microWakeWord (mww_hey_rock, mww_hey_jarvis)")
    w.add_argument("--corpus", default=str(ROOT / "corpus"))
    w.add_argument("--limit", type=int, default=0, help="max clips per class (0 = all)")
    w.add_argument("--condition", default="", help="only clips of this condition (clean, snr10)")
    rw = sub.add_parser("record-wake", help="record wake-word training audio through the Watcher's mic")
    rw.add_argument("--mode", choices=["takes", "talk"], default="takes",
                    help="takes: prompted 'Hey Rock' takes (positives); talk: continuous speech that is NOT the word (near-misses)")
    rw.add_argument("--takes", type=int, default=10)
    rw.add_argument("--seconds", type=int, default=60, help="talk mode: how long")
    rw.add_argument("--word", default="Hey Rock", help="what the screen asks for")
    rw.add_argument("--holdout", action="store_true",
                    help="save to training/heldout/<date>/ instead: kept out of training, to measure recall")
    rw.add_argument("--out", default="", help="folder (default: training/recordings/, its nearmiss/ for talk, or heldout/)")
    a = ap.parse_args()

    log = (lambda s: print("  | " + s, file=sys.stderr)) if a.verbose else None
    c = Client(open_transport(a.to), on_log=log)
    hello = c.hello()
    if a.cmd == "record-wake" and not a.baud and a.to.startswith("/dev/"):
        a.baud = 2000000  # a 3 s take is 96 KB: ~0.6 s to send at 2 Mbaud, ~11 s at 115200
    if a.baud:
        c.set_baud(a.baud)

    if a.cmd == "hello":
        print(json.dumps(hello, indent=2))
    elif a.cmd == "list":
        for t in c.list_tests():
            mark = "ok " if t["available"] else "-- "
            why = f"  ({t['why_unavailable']})" if not t["available"] else ""
            print(f"{mark}{t['id']:<16} {t['kind']:<6} {t['title']}{why}")
    elif a.cmd == "run":
        out = c.run(a.test, parse_kv(a.args),
                    on_event=lambda e: print("  evt", json.dumps(e)[:160]) if e.get("t") == "evt" else None)
        print_result(out.result)
        for (stream, frame), data in out.blobs.items():
            print(f"  blob {stream}#{frame}: {len(data)} bytes")
    elif a.cmd == "suite":
        tests = c.list_tests()
        only = {x for x in a.only.split(",") if x}
        results = []
        for t in tests:
            if only and t["id"] not in only and t["group"] not in only:
                continue
            if t["kind"] in ("stream", "demo") and not a.include_streams:
                continue
            if t["id"] in SAVES_FACES and t["id"] not in only:
                print(f"{t['id']:<16} not run: it saves the face of whoever is in view. Name it in --only to run it.")
                continue
            if not t["available"]:
                results.append({"test": t["id"], "status": "skip", "platform": hello["platform"],
                                "metrics": [], "notes": t["why_unavailable"], "duration_ms": 0})
                print_result(results[-1])
                continue
            if t["kind"] in ("stream", "demo"):
                import threading
                threading.Timer(10.0, lambda: c.send("stop")).start()
            try:
                c.sync()  # recover from any line lost on a previous step before starting a run
                res = c.run(t["id"], timeout=180).result
            except TimeoutError:
                res = {"test": t["id"], "status": "error", "platform": hello["platform"], "metrics": [],
                       "error": "timed out", "duration_ms": 180000}
            results.append(res)
            print_result(res)
        outdir = pathlib.Path(a.out)
        outdir.mkdir(parents=True, exist_ok=True)
        stamp = dt.datetime.now().strftime("%Y%m%d-%H%M%S")
        base = outdir / f"{stamp}-{hello['platform']}"
        base.with_suffix(".json").write_text(json.dumps({"hello": hello, "results": results}, indent=2))
        base.with_suffix(".md").write_text(markdown_report(hello, results))
        print(f"\nSaved {base}.json and {base}.md")
    elif a.cmd == "catalog-check":
        local = {t["id"] for t in json.loads((ROOT / "protocol/catalog.json").read_text())["tests"]}
        dev = {t["id"] for t in c.list_tests()}
        print("missing on device:", sorted(local - dev) or "none")
        print("extra on device:  ", sorted(dev - local) or "none")
        sys.exit(1 if local != dev else 0)
    elif a.cmd == "wake-eval":
        wake_eval(c, hello, a)
    elif a.cmd == "record-wake":
        try:
            record_wake(c, a)
        finally:
            if a.baud and a.baud != 115200:
                try:
                    c.set_baud(115200)  # the device keeps a changed baud until it reboots
                except Exception:
                    pass
    c.close()


def write_wav(path: pathlib.Path, pcm: bytes) -> None:
    import wave
    with wave.open(str(path), "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(16000)
        w.writeframes(pcm)


def record_wake(c: Client, a) -> None:
    """Runs wake.record and saves what it sends: one WAV per take (positives), or one WAV for a talk session
    (near-misses). Recordings are personal biometric data: training/recordings/ and training/heldout/ are
    git-ignored, and nothing here leaves this Mac."""
    import base64
    import signal
    train = ROOT / "training"
    stamp = dt.datetime.now().strftime("%Y%m%d-%H%M%S")
    if a.out:
        out = pathlib.Path(a.out).expanduser()
    elif a.holdout:
        out = train / "heldout" / stamp[:8]
    else:
        out = train / "recordings" / ("nearmiss" if a.mode == "talk" else "")
    out.mkdir(parents=True, exist_ok=True)
    for d in {out, *(p for p in out.parents if p.parent == train)}:  # keep voice data out of git, wherever it goes
        gi = d / ".gitignore"
        if d != train and d.is_relative_to(train) and not gi.exists():
            gi.write_text("# Voice recordings are personal biometric data: never commit or share them.\n*\n!.gitignore\n")
    word = a.word.strip() or "Hey Rock"
    slug = "".join(ch for ch in word.lower().replace(" ", "_") if ch.isalnum() or ch == "_")
    parts: dict = {}
    talk_pcm: dict = {}
    saved: list = []
    levels: dict = {}

    def on_msg(m: dict):
        if m.get("t") == "blob" and m.get("stream") == "pcm":
            key = m["frame"]
            parts.setdefault(key, {})[m["seq"]] = m["b64"]
            if len(parts[key]) < m["n"]:
                return
            chunks = parts.pop(key)
            pcm = base64.b64decode("".join(chunks[i] for i in range(m["n"])))
            if a.mode == "talk":
                talk_pcm[key] = pcm
                return
            path = out / f"watcher_{slug}_{stamp}_take{key:02d}.wav"
            write_wav(path, pcm)
            saved.append(path)
        elif m.get("t") == "evt" and m.get("kind") == "rec":
            ph = m.get("phase")
            if ph == "go":
                print(f"  take {m['take']}/{m['takes']}: say \"{word}\" now", flush=True)
            elif ph == "saved":
                pk, snr = m.get("peak_dbfs"), m.get("snr_db")
                levels[m["take"]] = (pk, snr)
                warn = "  CLIPPED: speak further away" if pk >= -1 else "  quiet: come closer" if pk < -40 else ""
                print(f"    saved, peak {pk} dBFS, {snr} dB over the quiet part{warn}", flush=True)
            elif ph == "talk":
                print(f"  talk normally for {a.seconds} s: anything except \"{word}\"", flush=True)
        elif m.get("t") == "evt" and m.get("kind") == "progress" and a.mode == "talk":
            print(f"    {m.get('msg')}", flush=True)

    stopping = []

    def on_sigint(*_):
        if not stopping:
            stopping.append(1)
            print("\n  stopping (takes already saved are kept)...", flush=True)
            c.send("stop")
    old = signal.signal(signal.SIGINT, on_sigint)
    args = {"mode": a.mode, "takes": a.takes, "seconds": a.seconds, "word": word}
    print(f"Watch the Watcher's screen. Saving to {out}", flush=True)
    try:
        c.sync()
        r = c.run("wake.record", args, timeout=(a.takes * 10 if a.mode == "takes" else a.seconds * 2) + 60,
                  on_event=on_msg).result
    finally:
        signal.signal(signal.SIGINT, old)
    if a.mode == "talk" and talk_pcm:
        n = max(talk_pcm) + 1
        missing = [i for i in range(n) if i not in talk_pcm]
        path = out / f"watcher_talk_{stamp}.wav"
        write_wav(path, b"".join(talk_pcm.get(i, b"\0" * 32000) for i in range(n)))
        saved.append(path)
        if missing:
            print(f"  {len(missing)} s lost on the serial link, filled with silence: seconds {missing}")
    print_result(r)
    if parts:
        print(f"  {len(parts)} incomplete on the serial link (lines lost): frames {sorted(parts)}; record those again")
    print(f"Saved {len(saved)} file(s) in {out}")
    if saved and a.mode == "takes" and not a.holdout:
        print("Check the cuts before training: training/prepare_real.py --analyse-only (see training/README.md).")
    if r.get("status") == "fail":
        sys.exit(1)


def read_wav(path: pathlib.Path) -> bytes:
    import wave
    with wave.open(str(path)) as w:
        if w.getframerate() != 16000 or w.getnchannels() != 1 or w.getsampwidth() != 2:
            raise ValueError(f"{path}: need 16 kHz mono 16-bit")
        return w.readframes(w.getnframes())


def wake_eval(c: Client, hello: dict, a) -> None:
    import statistics
    corpus = pathlib.Path(a.corpus)
    clips = json.loads((corpus / "manifest.json").read_text())["clips"]
    if a.condition:
        clips = [x for x in clips if x["condition"] == a.condition]
    pos = [x for x in clips if a.word in x.get("models", [])]
    neg = [x for x in clips if x["label"] == "negative"]
    if a.limit:
        pos, neg = pos[:a.limit], neg[:a.limit]
    if not pos:
        sys.exit(f"no positive clips for {a.word} in {corpus}")
    rows = []
    for i, clip in enumerate(pos + neg):
        c.upload(read_wav(corpus / clip["file"]))
        c.sync()
        test = "wake.custom_eval" if a.word.startswith("mww_") else "wake.eval"
        r = c.run(test, {"word": a.word}, timeout=300).result
        if r["status"] not in ("pass",):
            sys.exit(f"wake.eval {r['status']}: {r.get('error') or r.get('notes')}")
        m = {x["name"]: x["value"] for x in r.get("metrics", [])}
        rows.append({**clip, "positive": clip in pos, "detected": bool(m.get("detected")),
                     "first_detect_at": m.get("first_detect_at"), "frame_compute_ms": m.get("frame_compute"),
                     "max_probability": m.get("max_probability"),
                     "model_psram_kb": m.get("model_psram"), "status": r["status"]})
        mark = "hit " if rows[-1]["detected"] else "miss"
        print(f"[{i + 1}/{len(pos) + len(neg)}] {'POS' if clip in pos else 'neg'} {mark} {clip['file']}", flush=True)

    def summarize(sub):
        p = [x for x in sub if x["positive"]]
        n = [x for x in sub if not x["positive"]]
        hits = [x for x in p if x["detected"]]
        fa = [x for x in n if x["detected"]]
        neg_hours = sum((x["speech_end_ms"] + 600) / 3.6e6 for x in n)
        lat = [x["first_detect_at"] - x["speech_end_ms"] for x in hits if x["first_detect_at"] is not None]
        return {"positives": len(p), "detected": len(hits), "recall": len(hits) / len(p) if p else None,
                "negatives": len(n), "false_accepts": len(fa),
                "false_accepts_per_hour_of_negatives": len(fa) / neg_hours if neg_hours else None,
                "median_ms_after_speech_end": statistics.median(lat) if lat else None,
                "missed": [x["file"] for x in p if not x["detected"]], "false_accept_files": [x["file"] for x in fa]}

    # Save the raw rows first, so a reporting bug never costs a full corpus run.
    outdir = ROOT / "reports"
    outdir.mkdir(exist_ok=True)
    stamp = dt.datetime.now().strftime("%Y%m%d-%H%M%S")
    plat = hello["platform"]
    base = outdir / f"{stamp}-wake-{a.word}-{plat}"
    base.with_suffix(".json").write_text(json.dumps({"hello": hello, "word": a.word, "clips": rows}, indent=1))

    summary = {"all": summarize(rows)}
    for cond in sorted({x["condition"] for x in rows}):
        summary[cond] = summarize([x for x in rows if x["condition"] == cond])
    frame_ms = [x["frame_compute_ms"] for x in rows if x["frame_compute_ms"]]
    psram = rows[0]["model_psram_kb"]
    res = (f"Model PSRAM: {psram:.0f} KB; " if psram is not None else "") + \
        (f"frame compute avg {statistics.mean(frame_ms):.2f} ms" if frame_ms else "frame compute not reported")
    lines = [f"# Wake-word eval: `{a.word}` on synthetic macOS TTS", "",
             f"- Platform: `{plat}`" + (f" **({NOT_MEASURED[plat]})**" if plat in NOT_MEASURED else ""),
             f"- Corpus: {corpus.name}/ (synthetic voices; not a substitute for real speakers)",
             f"- {res}" + (" (QEMU, not real)" if plat == "qemu" else ""), "",
             "| Condition | Recall | Detected / positives | False accepts / negatives | FA per hour of negative audio | Median detect after speech end |",
             "|---|---|---|---|---|---|"]
    for k, s_ in summary.items():
        rec = f"{s_['recall'] * 100:.1f}%" if s_["recall"] is not None else "-"
        fah = f"{s_['false_accepts_per_hour_of_negatives']:.1f}" if s_["false_accepts_per_hour_of_negatives"] is not None else "-"
        med = f"{s_['median_ms_after_speech_end']:.0f} ms" if s_["median_ms_after_speech_end"] is not None else "-"
        lines.append(f"| {k} | {rec} | {s_['detected']}/{s_['positives']} | {s_['false_accepts']}/{s_['negatives']} | {fah} | {med} |")
    if summary["all"]["false_accept_files"]:
        lines += ["", "False accepts: " + ", ".join(f"`{f}`" for f in summary["all"]["false_accept_files"][:20])]
    probs = [x for x in rows if x["max_probability"] is not None]
    if probs:  # microWakeWord: per-clip peak probability -> what each cutoff would have done, no re-run needed
        lines += ["", "Cutoff sweep (peak probability per clip; the firmware also needs the sliding-window average to pass):", "",
                  "| Cutoff | Recall | False accepts / negatives |", "|---|---|---|"]
        p_ = [x for x in probs if x["positive"]]
        n_ = [x for x in probs if not x["positive"]]
        for cut in (0.5, 0.7, 0.8, 0.9, 0.95, 0.97, 0.99):
            r_ = sum(x["max_probability"] >= cut for x in p_)
            f_ = sum(x["max_probability"] >= cut for x in n_)
            lines.append(f"| {cut:.2f} | {r_}/{len(p_)} | {f_}/{len(n_)} |")
    report = "\n".join(lines) + "\n"
    print("\n" + report)
    base.with_suffix(".json").write_text(json.dumps({"hello": hello, "word": a.word, "summary": summary, "clips": rows}, indent=1))
    base.with_suffix(".md").write_text(report)
    print(f"Saved {base}.md")


if __name__ == "__main__":
    main()
