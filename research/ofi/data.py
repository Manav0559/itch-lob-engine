"""Reader for the per-symbol top-K snapshot files written by ofi_export.

The layout mirrors research/cpp/topk_exporter.hpp (TopKRecord, 96 bytes).
"""
from __future__ import annotations

import json
from pathlib import Path

import numpy as np

LEVELS = 5
PRICE_SCALE = 10_000  # ITCH prices are 1/10000 dollars
NS = 1_000_000_000

RECORD_DTYPE = np.dtype(
    [
        ("ts", "<i8"),
        ("bid_px", "<u4", (LEVELS,)),
        ("bid_sz", "<u4", (LEVELS,)),
        ("ask_px", "<u4", (LEVELS,)),
        ("ask_sz", "<u4", (LEVELS,)),
        ("signed_exec", "<i4"),
        ("msg_type", "S1"),
        ("pad", "S3"),
    ]
)
assert RECORD_DTYPE.itemsize == 96


def load_symbol(export_dir: Path | str, symbol: str) -> np.ndarray:
    """Memory-map one symbol's snapshot stream (rows are time-ordered)."""
    path = Path(export_dir) / f"{symbol}.bin"
    return np.memmap(path, dtype=RECORD_DTYPE, mode="r")


def load_manifest(export_dir: Path | str) -> dict:
    return json.loads((Path(export_dir) / "manifest.json").read_text())


def hms_to_ns(hms: str) -> int:
    h, m, s = (int(x) for x in hms.split(":"))
    return (h * 3600 + m * 60 + s) * NS


def make_records(rows: list[dict]) -> np.ndarray:
    """Build a record array from dicts (tests / synthetic books)."""
    out = np.zeros(len(rows), dtype=RECORD_DTYPE)
    for i, r in enumerate(rows):
        out[i]["ts"] = r["ts"]
        for f in ("bid_px", "bid_sz", "ask_px", "ask_sz"):
            v = list(r.get(f, []))
            out[i][f][: len(v)] = v
        out[i]["signed_exec"] = r.get("signed_exec", 0)
        out[i]["msg_type"] = r.get("msg_type", b"A")
    return out
