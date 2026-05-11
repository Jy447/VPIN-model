"""
Build per-minute microstructure feature matrix from BTCUSDT aggTrades.

For each minute we compute, from the trades arriving in that minute:
  Tick-derived:
    - close_px            last trade price in the minute
    - ret_1m              log return vs previous minute close
    - rv                  realized vol of intra-minute trade returns
    - n_trades            trade count
    - vol                 total BTC volume
    - aggressor_buy_pct   (buyer-initiated volume) / volume
    - sv_imb              (buy_vol - sell_vol) / total_vol  (signed-volume imbalance)
    - mean_trade_size     vol / n_trades
    - max_trade_size

  Rolling/derived:
    - vpin                running 50-bucket VPIN, snapshot at end of minute
    - ret_lag1/5/15       lag returns
    - rv_lag1/5
    - sv_imb_lag1/5

Targets:
    - y_ret               next-minute log return
    - y_sign              sign(y_ret)  ∈ {-1, +1}
    - y_rv                next-minute rv

Output: one CSV per day in data/btc_minute_features/
"""
from __future__ import annotations

import argparse
import csv
import math
import zipfile
from collections import deque
from pathlib import Path


def iter_trades(zip_path: Path):
    with zipfile.ZipFile(zip_path) as z:
        with z.open(z.namelist()[0]) as f:
            for line in f:
                row = line.decode().rstrip().split(",")
                yield (
                    int(row[5]),                  # ts_us
                    float(row[1]),                # price
                    float(row[2]),                # qty
                    row[6].lower() != "true",     # aggressor_buy
                )


def build_day_features(zip_path: Path, vpin_bucket_btc: float = 50.0,
                       vpin_window: int = 50) -> list[dict]:
    rows = []
    cur_minute = None
    n_trades = 0
    vol = 0.0
    buy_vol = 0.0
    prices = []           # intra-minute trade prices
    sizes = []
    last_close: float | None = None

    # Running VPIN state across minutes.
    vpin_buf: deque[float] = deque(maxlen=vpin_window)
    cur_b = cur_s = cur_t = 0.0
    cur_vpin = 0.0

    for ts_us, price, qty, agg_buy in iter_trades(zip_path):
        minute = ts_us // 60_000_000

        if cur_minute is None:
            cur_minute = minute

        # Cross to a new minute → flush.
        while minute > cur_minute:
            if n_trades > 0:
                close = prices[-1]
                ret_1m = math.log(close / last_close) if last_close else 0.0
                # Intra-minute realized vol from trade-to-trade log returns.
                if len(prices) >= 2:
                    intra = [math.log(prices[i] / prices[i-1]) for i in range(1, len(prices))]
                    rv = math.sqrt(sum(x * x for x in intra) / len(intra))
                else:
                    rv = 0.0
                row = {
                    "minute":            cur_minute,
                    "close":             close,
                    "ret_1m":            ret_1m,
                    "rv":                rv,
                    "n_trades":          n_trades,
                    "vol":               vol,
                    "aggressor_buy_pct": (buy_vol / vol) if vol > 0 else 0.5,
                    "sv_imb":            ((2 * buy_vol - vol) / vol) if vol > 0 else 0.0,
                    "mean_trade_size":   (vol / n_trades),
                    "max_trade_size":    max(sizes),
                    "vpin":              cur_vpin,
                }
                rows.append(row)
                last_close = close

            cur_minute += 1
            n_trades = 0
            vol = 0.0
            buy_vol = 0.0
            prices = []
            sizes = []

        # Accumulate this trade into the current minute.
        n_trades += 1
        vol += qty
        if agg_buy: buy_vol += qty
        prices.append(price)
        sizes.append(qty)

        # Running VPIN.
        if agg_buy: cur_b += qty
        else:       cur_s += qty
        cur_t += qty
        if cur_t >= vpin_bucket_btc:
            imb = abs(cur_b - cur_s) / cur_t
            vpin_buf.append(imb)
            cur_vpin = sum(vpin_buf) / len(vpin_buf)
            cur_b = cur_s = cur_t = 0.0

    # Add lag features and targets.
    for i, r in enumerate(rows):
        r["ret_lag1"]  = rows[i-1]["ret_1m"] if i >= 1 else 0.0
        r["ret_lag5"]  = rows[i-5]["ret_1m"] if i >= 5 else 0.0
        r["ret_lag15"] = rows[i-15]["ret_1m"] if i >= 15 else 0.0
        r["rv_lag1"]   = rows[i-1]["rv"]     if i >= 1 else 0.0
        r["rv_lag5"]   = rows[i-5]["rv"]     if i >= 5 else 0.0
        r["sv_imb_lag1"] = rows[i-1]["sv_imb"] if i >= 1 else 0.0
        r["sv_imb_lag5"] = rows[i-5]["sv_imb"] if i >= 5 else 0.0

    for i, r in enumerate(rows):
        if i + 1 < len(rows):
            r["y_ret"]  = rows[i+1]["ret_1m"]
            r["y_sign"] = 1 if rows[i+1]["ret_1m"] > 0 else -1
            r["y_rv"]   = rows[i+1]["rv"]
        else:
            r["y_ret"] = 0.0; r["y_sign"] = 0; r["y_rv"] = 0.0

    return rows[:-1]  # drop last row (no future target)


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("dir", type=Path)
    ap.add_argument("--out", type=Path, default=Path("data/btc_minute_features"))
    args = ap.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)

    zips = sorted(args.dir.glob("BTCUSDT-aggTrades-*.zip"))
    print(f"building features for {len(zips)} days ...", flush=True)
    cols = None
    for z in zips:
        rows = build_day_features(z)
        if not rows: continue
        if cols is None:
            cols = list(rows[0].keys())
        ymd = z.name.split("-aggTrades-")[1].replace(".zip", "")
        out_path = args.out / f"feat_{ymd}.csv"
        with out_path.open("w", newline="") as f:
            w = csv.DictWriter(f, fieldnames=cols)
            w.writeheader()
            w.writerows(rows)
        print(f"{ymd}  rows={len(rows):4d}  -> {out_path.name}", flush=True)


if __name__ == "__main__":
    main()
