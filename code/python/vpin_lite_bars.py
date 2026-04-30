"""
VPIN-lite — a bar-data proxy for VPIN.

Real VPIN needs trade-by-trade data with an aggressor side. When you only have
OHLCV bars (Yahoo, Stooq, Alpha Vantage), you can compute a *proxy* using
Bulk Volume Classification (BVC) on bar returns:

    z_t       = (close_t - close_{t-1}) / sigma_returns
    buy_frac  = Phi(z_t)
    buy_vol   = buy_frac * volume_t
    sell_vol  = (1 - buy_frac) * volume_t
    imb_t     = |buy_vol - sell_vol| / volume_t
    VPIN_t    = mean(imb over last N volume buckets)

Caveats (read these before drawing conclusions):
  * BVC is the part of VPIN that 2015–2018 papers (Andersen-Bondarenko,
    Pöppe et al., Chakrabarty et al.) showed is the weakest link.
  * Bar-level BVC discards intra-bar order-flow info; treat output as
    "regime indicator" not "predictor."
  * Best for daily / hourly / 5-min commodity & equity bars where you can't
    get real ticks. For crypto, just use real signed trades — see
    vpin_from_binance.py.

Usage:
    python3 vpin_lite_bars.py ../data/CLF_daily.csv \\
        --price-col close --volume-col volume \\
        --bucket-vol auto --n-buckets 20 \\
        --out ../data/vpin_lite_CLF.csv
"""
from __future__ import annotations

import argparse
import csv
import math
from collections import deque
from pathlib import Path
from statistics import mean, stdev


def normal_cdf(z: float) -> float:
    return 0.5 * (1.0 + math.erf(z / math.sqrt(2.0)))


def load_bars(path: Path, price_col: str, volume_col: str):
    rows = []
    with path.open() as f:
        rdr = csv.DictReader(f)
        for r in rdr:
            try:
                rows.append((r["ts"], float(r[price_col]), float(r[volume_col])))
            except (KeyError, ValueError):
                continue
    return rows


def compute(rows, bucket_vol, n_buckets, sigma_window):
    if len(rows) < sigma_window + 2:
        raise ValueError("not enough bars")

    out = []
    win: deque[float] = deque(maxlen=n_buckets)
    cur_vol = 0.0
    cur_buy = 0.0
    bucket_idx = 0
    prev_close = rows[0][1]
    rolling_returns: deque[float] = deque(maxlen=sigma_window)

    for i in range(1, len(rows)):
        ts, close, vol = rows[i]
        ret = (close - prev_close) / prev_close if prev_close > 0 else 0.0
        rolling_returns.append(ret)
        if len(rolling_returns) >= 8:
            mu = mean(rolling_returns)
            sd = stdev(rolling_returns) if len(rolling_returns) > 1 else 1e-9
            sd = max(sd, 1e-9)
            z = (ret - mu) / sd
        else:
            z = 0.0
        buy_frac = normal_cdf(z)
        cur_vol += vol
        cur_buy += buy_frac * vol

        while cur_vol >= bucket_vol:
            # Close out one bucket; carry remainder.
            frac = bucket_vol / cur_vol
            bucket_buy = cur_buy * frac
            bucket_sell = bucket_vol - bucket_buy
            imb = abs(bucket_buy - bucket_sell) / bucket_vol
            win.append(imb)
            vpin = sum(win) / len(win)
            out.append((ts, vpin, imb, bucket_vol, close))
            cur_vol -= bucket_vol
            cur_buy *= (1 - frac)
            bucket_idx += 1

        prev_close = close

    return out


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("csv", type=Path)
    ap.add_argument("--price-col", default="close")
    ap.add_argument("--volume-col", default="volume")
    ap.add_argument("--bucket-vol", default="auto",
                    help="float, or 'auto' = total_volume / 50")
    ap.add_argument("--n-buckets", type=int, default=20)
    ap.add_argument("--sigma-window", type=int, default=20)
    ap.add_argument("--out", type=Path, default=None)
    args = ap.parse_args()

    rows = load_bars(args.csv, args.price_col, args.volume_col)
    if not rows:
        raise SystemExit(f"no usable rows in {args.csv}")

    total_vol = sum(r[2] for r in rows)
    if args.bucket_vol == "auto":
        bv = total_vol / 50.0
    else:
        bv = float(args.bucket_vol)

    series = compute(rows, bucket_vol=bv, n_buckets=args.n_buckets,
                     sigma_window=args.sigma_window)
    if not series:
        raise SystemExit("no buckets produced — increase data or shrink bucket_vol")

    vpins = [s[1] for s in series]
    print(f"file:        {args.csv}")
    print(f"bars:        {len(rows)}")
    print(f"bucket_vol:  {bv:.0f} (auto={args.bucket_vol == 'auto'})")
    print(f"buckets:     {len(series)}")
    print(f"vpin min/mean/p95/max: "
          f"{min(vpins):.3f} / {sum(vpins)/len(vpins):.3f} / "
          f"{sorted(vpins)[int(0.95*len(vpins))]:.3f} / {max(vpins):.3f}")
    print(f"price first/last: {rows[0][1]:.2f} / {rows[-1][1]:.2f}")

    if args.out:
        with args.out.open("w", newline="") as f:
            w = csv.writer(f)
            w.writerow(["ts", "vpin", "imbalance", "bucket_vol", "close"])
            w.writerows(series)
        print(f"wrote {args.out}")


if __name__ == "__main__":
    main()
