#!/usr/bin/env python3
"""Offline HX6538 (Ethos-U55-64 @ 400 MHz) performance estimates using Arm's Vela compiler.

Uses Himax's own Vela system config (models/himax_vela.ini, from HimaxWiseEyePlus/ML_FVP_EVALUATION)
and the accelerator config Himax documents for WE2 (ethos-u55-64).

These are STATIC ESTIMATES from Vela's performance model: NPU cycles only, no CPU fallback ops,
no pre/post-processing, no camera capture, and no SPI transfer to the ESP32. Treat them as a
lower bound on latency, to be checked against himax.invoke on real hardware.

  himax/.venv/bin/python himax/vela_bench.py            # all models in himax/models
  himax/.venv/bin/python himax/vela_bench.py some.tflite
"""
from __future__ import annotations

import csv
import pathlib
import re
import subprocess
import sys
import tempfile

HERE = pathlib.Path(__file__).resolve().parent
MODELS = HERE / "models"
VELA = HERE / ".venv" / "bin" / "vela"
CFG = MODELS / "himax_vela.ini"

# What each model is for, in the context of the agent walkie-talkie goals.
ROLE = {
    "person_detect_int8": "Person present? (Himax reference model, 96x96 grey)",
    "scrfd_500m_kps_int8": "Face detection + 5 landmarks (face-ID stage 1)",
    "mobilefacenet_128d_int8": "128-d face embedding (face-ID stage 2)",
}


def run_vela(model: pathlib.Path, out: pathlib.Path) -> dict:
    cmd = [str(VELA), "--accelerator-config", "ethos-u55-64", "--config", str(CFG),
           "--system-config", "My_Sys_Cfg", "--memory-mode", "My_Mem_Mode_Parent",
           "--output-dir", str(out), str(model)]
    p = subprocess.run(cmd, capture_output=True, text=True)
    if p.returncode != 0:
        raise RuntimeError(p.stderr[-2000:] or p.stdout[-2000:])
    csvs = list(out.glob(f"{model.stem}_summary_*.csv"))
    if not csvs:
        raise RuntimeError("no summary CSV produced")
    with csvs[0].open() as f:
        row = next(csv.DictReader(f))
    row["_stdout"] = p.stdout
    return row


def num(row: dict, *keys: str) -> float | None:
    for k in keys:
        if k in row and row[k] not in ("", None):
            try:
                return float(row[k])
            except ValueError:
                pass
    return None


def main():
    models = [pathlib.Path(a) for a in sys.argv[1:]] or sorted(p for p in MODELS.glob("*.tflite") if "_vela" not in p.stem)
    lines = ["| Model | Role | NPU est. latency | Est. inferences/s | SRAM (arena) | Flash (weights) | MACs | Operators |",
             "|---|---|---|---|---|---|---|---|"]
    with tempfile.TemporaryDirectory() as td:
        for m in models:
            try:
                r = run_vela(m, pathlib.Path(td))
            except RuntimeError as e:
                lines.append(f"| `{m.name}` | {ROLE.get(m.stem, '')} | vela failed | | | | | {str(e).splitlines()[-1][:80]} |")
                continue
            t = num(r, "inference_time")
            ips = num(r, "inferences_per_second")
            sram = num(r, "sram_memory_used")
            flash = num(r, "off_chip_flash_memory_used")
            macs = num(r, "nn_macs")
            cpu = re.search(r"CPU operators = (\d+)", r["_stdout"])
            npu = re.search(r"NPU operators = (\d+)", r["_stdout"])
            ops = f"{npu.group(1) if npu else '?'} NPU / {cpu.group(1) if cpu else '?'} CPU"
            lines.append(
                f"| `{m.name}` | {ROLE.get(m.stem, '')} | {t * 1000:.2f} ms | {ips:.0f} | {sram:.0f} KiB | {flash:.0f} KiB"
                f" | {macs / 1e6:.1f} M | {ops} |"
                if None not in (t, ips, sram, flash, macs) else
                f"| `{m.name}` | {ROLE.get(m.stem, '')} | see CSV | | | | | columns: {', '.join(list(r)[:12])} |")
    print("\n".join(lines))


if __name__ == "__main__":
    main()
