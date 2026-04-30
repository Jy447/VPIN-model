"""
Replay a Binance public aggTrades CSV as a VPIN computation against a real day
of trades. Outputs:
  - per-bucket VPIN time series (CSV)
  - summary stats
  - optional shm publish (matches the C++ VpinReader)

Binance aggTrades CSV columns (no header in the .zip files):
    agg_trade_id, price, qty, first_trade_id, last_trade_id,
    timestamp_us, is_buyer_maker, is_best_match

`is_buyer_maker == False`  →  buyer was the taker  →  buyer-initiated (aggressor=BUY)
`is_buyer_maker == True`   →  buyer was the maker  →  seller-initiated (aggressor=SELL)

Usage:
    python3 vpin_from_binance.py path/to/BTCUSDT-aggTrades-YYYY-MM-DD.zip \\
        --bucket-vol 50 --n-buckets 50 --out vpin_series.csv
"""
from __future__ import annotations

import argparse
import csv
import math
import struct
import sys
import time
import zipfile
from collections import deque
from dataclasses import dataclass
from pathlib import Path
from typing import Iterator, Optional

# Optional shm publish — only used with --shm
try:
    import mmap, os
    SHM_AVAILABLE = True
except Exception:
    SHM_AVAILABLE = False

SHM_LAYOUT = struct.Struct("<QQdQ")  # seq, ts_ns, vpin, bucket_idx
SHM_SIZE = SHM_LAYOUT.size


def open_shm(name: str):
    path = f"/dev/shm{name}"
    fd = os.open(path, os.O_CREAT | os.O_RDWR, 0o644)
    os.ftruncate(fd, SHM_SIZE)
    mm = mmap.mmap(fd, SHM_SIZE, mmap.MAP_SHARED, mmap.PROT_READ | mmap.PROT_WRITE)
    os.close(fd)
    return mm


def publish(mm, seq: int, vpin: float, bucket_idx: int) -> None:
    odd = seq | 1
    mm.seek(0); mm.write(SHM_LAYOUT.pack(odd, time.monotonic_ns(), vpin, bucket_idx))
    mm.seek(0); mm.write(SHM_LAYOUT.pack(seq + 2, time.monotonic_ns(), vpin, bucket_idx))


@dataclass
class Trade:
    ts_us: int
    price: float
    qty: float
    aggressor_buy: bool


def iter_binance_aggtrades(zip_path: Path) -> Iterator[Trade]:
    with zipfile.ZipFile(zip_path) as z:
        name = z.namelist()[0]
        with z.open(name) as f:
            for line in f:
                row = line.decode().rstrip().split(",")
                # Binance changed "True"/"False" in older years; handle both.
                ibm = row[6].lower() == "true"
                yield Trade(
                    ts_us=int(row[5]),
                    price=float(row[1]),
                    qty=float(row[2]),
                    aggressor_buy=(not ibm),
                )


def compute_vpin(
    trades: Iterator[Trade],
    bucket_vol: float,
    n_buckets: int,
    out_csv: Optional[Path],
    shm: Optional[str],
) -> dict:
    win: deque[float] = deque(maxlen=n_buckets)
    cur_vol = 0.0
    cur_buy = 0.0
    bucket_idx = 0
    bucket_first_ts: Optional[int] = None
    last_close = 0.0
    series: list[tuple[int, float, float, float, float]] = []  # ts, vpin, imb, vol, px

    mm = open_shm(shm) if (shm and SHM_AVAILABLE) else None
    seq = 2
    if mm: publish(mm, seq, 0.0, 0)

    n_trades = 0
    for tr in trades:
        n_trades += 1
        if bucket_first_ts is None: bucket_first_ts = tr.ts_us
        cur_vol += tr.qty
        if tr.aggressor_buy: cur_buy += tr.qty
        last_close = tr.price

        if cur_vol < bucket_vol:
            continue

        sell_vol = cur_vol - cur_buy
        imbalance = abs(cur_buy - sell_vol) / cur_vol
        win.append(imbalance)
        vpin = sum(win) / len(win)
        series.append((tr.ts_us, vpin, imbalance, cur_vol, last_close))

        if mm:
            seq += 2
            publish(mm, seq, vpin, bucket_idx)

        bucket_idx += 1
        cur_vol = 0.0
        cur_buy = 0.0
        bucket_first_ts = None

    if out_csv:
        with out_csv.open("w", newline="") as f:
            w = csv.writer(f)
            w.writerow(["ts_us", "vpin", "imbalance", "bucket_vol", "close_price"])
            w.writerows(series)

    if not series:
        return {"n_trades": n_trades, "n_buckets": 0}
    vpins = [r[1] for r in series]
    return {
        "n_trades": n_trades,
        "n_buckets": len(series),
        "vpin_min":  min(vpins),
        "vpin_max":  max(vpins),
        "vpin_mean": sum(vpins) / len(vpins),
        "vpin_p95":  sorted(vpins)[int(0.95 * len(vpins))],
        "first_ts_us": series[0][0],
        "last_ts_us":  series[-1][0],
        "first_px":   series[0][4],
        "last_px":    series[-1][4],
    }


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("zip", type=Path, help="Binance aggTrades zip file")
    ap.add_argument("--bucket-vol", type=float, default=50.0,
                    help="BTC volume per bucket (50 ≈ ~$4M at 80k)")
    ap.add_argument("--n-buckets", type=int, default=50)
    ap.add_argument("--out", type=Path, default=None,
                    help="optional output CSV of (ts, vpin, imbalance, vol, price)")
    ap.add_argument("--shm", type=str, default=None,
                    help="optional POSIX shm name to publish into (matches C++)")
    args = ap.parse_args()

    if not args.zip.exists():
        print(f"ERROR: {args.zip} not found", file=sys.stderr); sys.exit(1)

    print(f"reading {args.zip} ...")
    stats = compute_vpin(
        iter_binance_aggtrades(args.zip),
        bucket_vol=args.bucket_vol,
        n_buckets=args.n_buckets,
        out_csv=args.out,
        shm=args.shm,
    )
    print("\n--- summary ---")
    for k, v in stats.items():
        print(f"  {k:14s}: {v}")
    if args.out:
        print(f"\nwrote series to {args.out}")


if __name__ == "__main__":
    main()
