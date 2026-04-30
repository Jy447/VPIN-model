"""
VPIN sidecar — computes Volume-Synchronized Probability of Informed Trading
from a trade tape and publishes it into a POSIX shared-memory block that the
C++ strategy reads via `vpin_shmem.hpp`.

For demo, we simulate a trade tape ourselves. In production, replace
`trade_source()` with a Binance/Coinbase WebSocket trade subscription.

Layout of /vpin_shm matches struct VpinBlock in the C++ header:
    uint64 seq        (offset 0,  even = stable)
    uint64 ts_ns      (offset 8)
    double vpin       (offset 16)
    uint64 bucket_idx (offset 24)
"""
from __future__ import annotations

import argparse
import math
import os
import struct
import time
from collections import deque
from dataclasses import dataclass
from typing import Iterator

import mmap

import random

SHM_LAYOUT = struct.Struct("<QQdQ")  # seq, ts_ns, vpin, bucket_idx
SHM_SIZE = SHM_LAYOUT.size


def open_shm(name: str) -> mmap.mmap:
    """Open or create a POSIX shm segment of the right size."""
    path = f"/dev/shm{name}"
    fd = os.open(path, os.O_CREAT | os.O_RDWR, 0o644)
    os.ftruncate(fd, SHM_SIZE)
    mm = mmap.mmap(fd, SHM_SIZE, mmap.MAP_SHARED, mmap.PROT_READ | mmap.PROT_WRITE)
    os.close(fd)
    return mm


def publish(mm: mmap.mmap, seq: int, vpin: float, bucket_idx: int) -> None:
    """Seqlock write — odd seq during update, even on completion."""
    odd = seq | 1
    mm.seek(0)
    mm.write(SHM_LAYOUT.pack(odd, time.monotonic_ns(), vpin, bucket_idx))
    mm.seek(0)
    mm.write(SHM_LAYOUT.pack(seq + 2, time.monotonic_ns(), vpin, bucket_idx))


@dataclass
class Trade:
    ts_ns: int
    price: float
    qty: float
    aggressor: int  # +1 buyer-initiated, -1 seller-initiated, 0 unknown


def trade_source(seed: int = 7) -> Iterator[Trade]:
    """Synthetic Binance-style trade tape with occasional toxic bursts."""
    rng = random.Random(seed)
    px = 30000.0
    ts = 0
    toxic_left = 0
    toxic_dir = 1
    while True:
        ts += rng.randint(50_000, 200_000)
        if toxic_left == 0 and rng.random() < 0.001:
            toxic_left = 60
            toxic_dir = 1 if rng.random() < 0.5 else -1
        if toxic_left > 0:
            aggr = toxic_dir
            toxic_left -= 1
            px += 0.05 * toxic_dir
        else:
            aggr = 1 if rng.random() < 0.5 else -1
            px += rng.gauss(0.0, 0.02)
        qty = abs(rng.gauss(1.0, 0.5)) + 0.1
        yield Trade(ts_ns=ts, price=px, qty=qty, aggressor=aggr)


def standardized_return(prev_p: float, p: float, sigma: float) -> float:
    """For Bulk Volume Classification (BVC). Easley/LdP/O'Hara 2012."""
    if sigma <= 0:
        return 0.0
    return (p - prev_p) / sigma


def bvc_buy_fraction(z: float) -> float:
    """Phi(z) under N(0,1). The buy share of the bucket's volume."""
    return 0.5 * (1.0 + math.erf(z / math.sqrt(2.0)))


def run(shm_name: str, bucket_volume: float, n_buckets: int,
        use_signed: bool, verbose: bool) -> None:
    mm = open_shm(shm_name)
    seq = 2  # start even (stable)
    publish(mm, seq, 0.0, 0)

    bvc_window: deque[float] = deque(maxlen=n_buckets)
    cur_vol = 0.0
    cur_buy = 0.0
    bucket_idx = 0
    prev_close: float | None = None
    rolling_diffs: deque[float] = deque(maxlen=512)

    for tr in trade_source():
        cur_vol += tr.qty
        if use_signed:
            cur_buy += tr.qty if tr.aggressor > 0 else 0.0
            close_px = tr.price
        else:
            close_px = tr.price

        if cur_vol < bucket_volume:
            continue

        # Bucket complete. Either signed or BVC classification.
        if not use_signed:
            if prev_close is None:
                buy_frac = 0.5
            else:
                rolling_diffs.append(close_px - prev_close)
                if len(rolling_diffs) > 8:
                    mu = sum(rolling_diffs) / len(rolling_diffs)
                    var = sum((d - mu) ** 2 for d in rolling_diffs) / max(1, len(rolling_diffs) - 1)
                    sigma = math.sqrt(max(var, 1e-12))
                else:
                    sigma = 1e-3
                z = standardized_return(prev_close, close_px, sigma)
                buy_frac = bvc_buy_fraction(z)
            buy_vol = buy_frac * cur_vol
        else:
            buy_vol = cur_buy

        sell_vol = cur_vol - buy_vol
        imbalance = abs(buy_vol - sell_vol) / cur_vol
        bvc_window.append(imbalance)
        vpin = sum(bvc_window) / len(bvc_window)

        seq += 2
        publish(mm, seq, vpin, bucket_idx)

        if verbose and bucket_idx % 25 == 0:
            print(f"bucket={bucket_idx:5d} vpin={vpin:.4f} "
                  f"imb={imbalance:.3f} px={close_px:.2f}")

        prev_close = close_px
        cur_vol = 0.0
        cur_buy = 0.0
        bucket_idx += 1


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--shm", default="/vpin_shm",
                    help="POSIX shm name (matches C++ VpinReader)")
    ap.add_argument("--bucket-vol", type=float, default=200.0,
                    help="volume per bucket")
    ap.add_argument("--n-buckets", type=int, default=50,
                    help="rolling window of buckets")
    ap.add_argument("--bvc", action="store_true",
                    help="use BVC classification instead of signed trades")
    ap.add_argument("--quiet", action="store_true")
    args = ap.parse_args()

    print(f"VPIN sidecar — shm={args.shm} bucket_vol={args.bucket_vol} "
          f"window={args.n_buckets} mode={'BVC' if args.bvc else 'signed'}")
    run(args.shm, args.bucket_vol, args.n_buckets,
        use_signed=not args.bvc, verbose=not args.quiet)


if __name__ == "__main__":
    main()
