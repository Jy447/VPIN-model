"""
Minimal AS2008 backtester on a real Binance aggTrades tape.

What it simulates:
  - For each tick we maintain a synthetic mid (avg of last buyer/seller prints).
  - Strategy posts a bid and ask around the mid using the AS2008 closed form.
  - Fill model:  a buy print at <= our bid  =>  we bought at our bid.
                 a sell print at >= our ask  =>  we sold at our ask.
  - Inventory is bounded; quotes pulled when |q| >= max_inv.
  - Mark-to-market continuously; track equity curve.
  - Per-minute returns aggregated for an annualized "Sharpe-like" number.

What it does NOT simulate (read these before believing the numbers):
  - Queue position. Real fills require being at the front of the book queue;
    here every price-touch fills you. This is the single biggest unrealism.
  - Fees and rebates. Add ~1-2 bp per trade if you want a fee-aware figure.
  - Latency. Quotes update on every tick instantly.
  - Exchange microstructure (cancel race conditions, partial fills).
  - Adverse selection from informed flow within a fill.

Treat the output as a *sanity check* on the strategy, not a tradable backtest.
"""
from __future__ import annotations

import argparse
import csv
import math
import statistics
import zipfile
from dataclasses import dataclass
from pathlib import Path


@dataclass
class Params:
    gamma: float = 0.5            # inventory aversion
    sigma_per_sqrt_sec: float = 5.0  # short-horizon vol of mid (price units)
    k: float = 1.5                # AS Poisson decay
    horizon_sec: float = 86400.0  # one day session
    max_inv: float = 5.0          # BTC
    quote_size: float = 0.01      # BTC per side
    fee_bp: float = 0.0           # one-way fee in bp (set 1.0 = 0.01%)


def iter_trades(zip_path: Path):
    with zipfile.ZipFile(zip_path) as z:
        name = z.namelist()[0]
        with z.open(name) as f:
            for line in f:
                row = line.decode().rstrip().split(",")
                yield (
                    int(row[5]),        # ts_us
                    float(row[1]),      # price
                    float(row[2]),      # qty
                    row[6].lower() != "true",  # buyer_taker (True if buyer was taker = aggressor=BUY)
                )


def run(zip_path: Path, p: Params, out_csv: Path | None):
    cash = 0.0
    inv = 0.0
    equity_curve: list[tuple[int, float, float, float, float]] = []  # ts, mid, eq, bid, ask
    minute_pnl: dict[int, float] = {}
    last_eq_for_min: dict[int, float] = {}

    n_buy_fills = 0
    n_sell_fills = 0
    n_quoted = 0
    n_pulled = 0
    mid = None
    t0 = None

    # Previously-standing quotes (None until first tick computes them).
    standing_bid = None
    standing_ask = None
    standing_active = False

    for ts_us, price, qty, aggressor_buy in iter_trades(zip_path):
        if t0 is None: t0 = ts_us

        # 1) Fill check FIRST — against quotes that were live BEFORE this trade.
        if standing_active and standing_bid is not None and standing_ask is not None:
            fee_rate = p.fee_bp * 1e-4
            if aggressor_buy and price >= standing_ask and inv > -p.max_inv:
                fill_qty = min(p.quote_size, qty, p.max_inv + inv)
                cash += fill_qty * standing_ask * (1 - fee_rate)
                inv  -= fill_qty
                n_sell_fills += 1
            elif (not aggressor_buy) and price <= standing_bid and inv < p.max_inv:
                fill_qty = min(p.quote_size, qty, p.max_inv - inv)
                cash -= fill_qty * standing_bid * (1 + fee_rate)
                inv  += fill_qty
                n_buy_fills += 1

        # 2) Update mid from the trade.
        mid = price
        elapsed_sec = (ts_us - t0) / 1e6
        rem = max(0.0, p.horizon_sec - elapsed_sec)
        tau = rem / p.horizon_sec
        sig2 = p.sigma_per_sqrt_sec ** 2

        # 3) Recompute quotes that will stand until the NEXT trade.
        r = mid - inv * p.gamma * sig2 * tau
        delta = 0.5 * (p.gamma * sig2 * tau + (2.0 / p.gamma) * math.log(1.0 + p.gamma / p.k))
        bid = r - delta
        ask = r + delta
        active = abs(inv) < p.max_inv
        if active: n_quoted += 1
        else:      n_pulled += 1

        standing_bid = bid
        standing_ask = ask
        standing_active = active

        eq = cash + inv * mid
        minute = ts_us // 60_000_000
        last_eq_for_min[minute] = eq
        equity_curve.append((ts_us, mid, eq, bid, ask))

    if mid is None:
        raise SystemExit("no trades read")

    # Per-minute equity differences as a return series.
    minutes = sorted(last_eq_for_min.keys())
    eq_series = [last_eq_for_min[m] for m in minutes]
    minute_returns = [eq_series[i] - eq_series[i-1] for i in range(1, len(eq_series))]

    final_eq = eq_series[-1]
    peak = -1e18
    max_dd = 0.0
    for e in eq_series:
        if e > peak: peak = e
        dd = peak - e
        if dd > max_dd: max_dd = dd

    mu = statistics.mean(minute_returns) if minute_returns else 0.0
    sd = statistics.stdev(minute_returns) if len(minute_returns) > 1 else 0.0
    # Annualize per-minute -> per-year-of-minutes.
    minutes_per_year = 365.0 * 24.0 * 60.0
    sharpe = (mu * minutes_per_year) / (sd * math.sqrt(minutes_per_year)) if sd > 0 else 0.0
    minute_vol = sd
    total_volume_usd = sum(p.quote_size * (mid)  # rough
                           for _ in range(0))  # placeholder — actual fills tracked above

    print()
    print("=" * 72)
    print("AS2008 backtest on real Binance BTCUSDT")
    print("=" * 72)
    print(f"file:                 {zip_path.name}")
    print(f"params:               gamma={p.gamma}  sigma/sqrt(s)={p.sigma_per_sqrt_sec}  "
          f"k={p.k}  max_inv={p.max_inv} BTC  size={p.quote_size} BTC")
    print(f"fee (bp/side):        {p.fee_bp}")
    print()
    print(f"trades processed:     {len(equity_curve):,}")
    print(f"sessions covered:     {(ts_us - t0)/3600/1e6:.2f} hours")
    print(f"quote-active ticks:   {n_quoted:,}  ({100*n_quoted/(n_quoted+n_pulled):.1f}%)")
    print(f"quote-pulled ticks:   {n_pulled:,}")
    print()
    print(f"buy fills:            {n_buy_fills:,}")
    print(f"sell fills:           {n_sell_fills:,}")
    print(f"final inventory:      {inv:+.4f} BTC")
    print(f"final cash:           ${cash:+,.2f}")
    print(f"final mark:           ${inv*mid:+,.2f}  (mid=${mid:,.2f})")
    print(f"final equity:         ${final_eq:+,.2f}")
    print(f"peak equity:          ${peak:+,.2f}")
    print(f"max drawdown:         ${max_dd:,.2f}  (peak -> trough, in USD)")
    print(f"per-minute pnl mean:  ${mu:+.4f}")
    print(f"per-minute pnl stdev: ${sd:.4f}")
    print(f"annualized Sharpe-ish:{sharpe:+.2f}   "
          f"(per-minute returns; ignores queue, fees={p.fee_bp}bp)")
    print()

    if out_csv:
        with out_csv.open("w", newline="") as f:
            w = csv.writer(f)
            w.writerow(["ts_us", "mid", "equity", "bid", "ask"])
            # Downsample to keep file small.
            stride = max(1, len(equity_curve) // 50_000)
            for i in range(0, len(equity_curve), stride):
                w.writerow(equity_curve[i])
        print(f"wrote equity curve to {out_csv}")


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("zip", type=Path)
    ap.add_argument("--gamma", type=float, default=0.5)
    ap.add_argument("--sigma", type=float, default=5.0,
                    help="short-horizon vol of mid in price units per sqrt(sec)")
    ap.add_argument("--k", type=float, default=1.5)
    ap.add_argument("--max-inv", type=float, default=5.0)
    ap.add_argument("--size", type=float, default=0.01)
    ap.add_argument("--fee-bp", type=float, default=0.0)
    ap.add_argument("--out", type=Path, default=None)
    args = ap.parse_args()

    p = Params(
        gamma=args.gamma, sigma_per_sqrt_sec=args.sigma, k=args.k,
        max_inv=args.max_inv, quote_size=args.size, fee_bp=args.fee_bp,
    )
    run(args.zip, p, args.out)


if __name__ == "__main__":
    main()
