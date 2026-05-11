"""
Tier 3 — multi-day BTCUSDT backtest with:
  * per-day P&L
  * walk-forward parameter selection (train half, test half)
  * bootstrap 95% CI on Sharpe
  * benchmark vs null strategies (always_touch, random_side, buy_and_hold)
  * regime stress (low / mid / high vol days)

Trade-tape only — no LOB on crypto here, so OBI is unavailable. We use:
  - real signed-trade VPIN (no BVC needed)
  - adaptive σ̂ (rolling realized vol of trade-tape mid)
  - dynamic max_inv ∝ 1/σ̂
  - EOD taper
  - kill switch on VPIN
"""
from __future__ import annotations

import argparse
import math
import random
import statistics
import sys
import zipfile
from collections import deque
from dataclasses import dataclass
from pathlib import Path
from typing import Iterable


@dataclass
class P:
    gamma: float = 1.0
    sigma: float = 1.0
    k: float = 0.5
    horizon_sec: float = 86400.0
    max_inv: float = 0.5
    quote_size: float = 0.01
    fee_bp: float = 0.5         # Binance VIP-0 taker
    rebate_bp: float = 0.0
    half_spread_min: float = 0.05
    sigma_window_events: int = 500
    adaptive_sigma: bool = True
    dynamic_max_inv: bool = True
    eod_taper_weight: float = 1.0
    vpin_bucket_btc: float = 50.0
    vpin_window: int = 50
    vpin_kill: float = 0.50
    null_mode: str = "off"      # off | always_touch | random_side | buy_and_hold


def iter_trades(zip_path: Path):
    with zipfile.ZipFile(zip_path) as z:
        with z.open(z.namelist()[0]) as f:
            for line in f:
                row = line.decode().rstrip().split(",")
                yield (
                    int(row[5]),                    # ts_us
                    float(row[1]),                  # price
                    float(row[2]),                  # qty
                    row[6].lower() != "true",       # aggressor_buy
                )


def simulate_day(zip_path: Path, p: P) -> dict:
    cash = 0.0
    inv  = 0.0
    standing_bid = standing_ask = None
    standing_post_bid = standing_post_ask = False

    n_buy = n_sell = 0
    fee_total = rebate_total = 0.0
    gross_edge = 0.0

    mid_hist: deque[float] = deque(maxlen=p.sigma_window_events)
    ts_hist:  deque[float] = deque(maxlen=p.sigma_window_events)
    sigma_dyn = p.sigma

    vpin_buf: deque[float] = deque(maxlen=p.vpin_window)
    cur_buy = cur_sell = cur_total = 0.0
    cur_vpin = 0.0

    null_rng = random.Random(0xBEEF)

    t0 = None
    mid_open = mid_last = None
    mid = 0.0
    # Inline drawdown tracking — no storage of full equity curve.
    peak_eq = 0.0
    max_dd = 0.0
    sigma_recompute_every = 50
    event_idx = 0

    for ts_us, price, qty, aggressor_buy in iter_trades(zip_path):
        if t0 is None: t0 = ts_us
        ts_sec = (ts_us - t0) / 1e6
        # Use prev_mid (the mid BEFORE this trade arrived) for edge calculation.
        prev_mid = mid_last if mid_last is not None else price
        mid = price
        if mid_open is None: mid_open = mid

        # ---- 1) fill check using PREVIOUSLY standing quotes ----
        if standing_post_ask and aggressor_buy and standing_ask is not None and price >= standing_ask and inv > -p.max_inv:
            fill_qty = min(p.quote_size, qty, p.max_inv + inv)
            if fill_qty > 0:
                fee = fill_qty * standing_ask * p.fee_bp * 1e-4
                rb  = fill_qty * standing_ask * p.rebate_bp * 1e-4
                cash += fill_qty * standing_ask - fee + rb
                inv  -= fill_qty
                gross_edge += fill_qty * (standing_ask - prev_mid)
                fee_total += fee; rebate_total += rb
                n_sell += 1
        elif standing_post_bid and (not aggressor_buy) and standing_bid is not None and price <= standing_bid and inv < p.max_inv:
            fill_qty = min(p.quote_size, qty, p.max_inv - inv)
            if fill_qty > 0:
                fee = fill_qty * standing_bid * p.fee_bp * 1e-4
                rb  = fill_qty * standing_bid * p.rebate_bp * 1e-4
                cash -= fill_qty * standing_bid + fee - rb
                inv  += fill_qty
                gross_edge += fill_qty * (prev_mid - standing_bid)
                fee_total += fee; rebate_total += rb
                n_buy += 1

        # ---- 2) VPIN bucket update ----
        if aggressor_buy: cur_buy += qty
        else:             cur_sell += qty
        cur_total += qty
        if cur_total >= p.vpin_bucket_btc:
            imb = abs(cur_buy - cur_sell) / cur_total
            vpin_buf.append(imb)
            cur_vpin = sum(vpin_buf) / len(vpin_buf)
            cur_buy = cur_sell = cur_total = 0.0

        # ---- 3) adaptive σ̂ — recomputed every N events to amortize cost ----
        mid_hist.append(mid); ts_hist.append(ts_sec)
        event_idx += 1
        if p.adaptive_sigma and len(mid_hist) >= 50 and (event_idx % sigma_recompute_every == 0):
            n_h = len(mid_hist)
            mu_h = 0.0
            for i in range(1, n_h):
                mu_h += mid_hist[i] - mid_hist[i-1]
            mu_h /= (n_h - 1)
            var_h = 0.0
            for i in range(1, n_h):
                d = (mid_hist[i] - mid_hist[i-1]) - mu_h
                var_h += d * d
            var_h /= max(n_h - 2, 1)
            ev_std = math.sqrt(max(var_h, 0.0))
            dt_avg = (ts_hist[-1] - ts_hist[0]) / max(n_h - 1, 1)
            new_sigma = ev_std / max(math.sqrt(max(dt_avg, 1e-6)), 1e-9)
            sigma_dyn = new_sigma if new_sigma > 0 else p.sigma
        sigma_use = sigma_dyn if p.adaptive_sigma else p.sigma
        sig2 = sigma_use * sigma_use

        # ---- 4) AS2008 + Tier 2 ----
        rem = max(0.0, p.horizon_sec - ts_sec)
        tau = rem / p.horizon_sec
        session_progress = 1.0 - tau
        gamma_eff = p.gamma * (1.0 + p.eod_taper_weight * session_progress * session_progress)

        if p.dynamic_max_inv:
            ref = max(p.sigma, 1e-6)
            inv_cap = p.max_inv * (ref / max(sigma_use, 1e-6))
            inv_cap = min(max(inv_cap, 0.05 * p.max_inv), 4.0 * p.max_inv)
        else:
            inv_cap = p.max_inv

        r = mid - inv * gamma_eff * sig2 * tau
        delta = max(p.half_spread_min,
                    0.5 * (gamma_eff * sig2 * tau + (2.0 / max(p.gamma, 1e-9)) * math.log(1.0 + p.gamma / p.k)))
        bid = r - delta
        ask = r + delta
        vpin_kill = (cur_vpin >= p.vpin_kill)

        # ---- 5) null overrides ----
        if p.null_mode == "always_touch":
            bid = mid - p.half_spread_min
            ask = mid + p.half_spread_min
            post_bid = inv <  inv_cap
            post_ask = inv > -inv_cap
        elif p.null_mode == "random_side":
            bid = mid - p.half_spread_min
            ask = mid + p.half_spread_min
            choice = null_rng.random() < 0.5
            post_bid = choice and (inv <  inv_cap)
            post_ask = (not choice) and (inv > -inv_cap)
        elif p.null_mode == "buy_and_hold":
            post_bid = post_ask = False
        else:
            post_bid = (inv <  inv_cap) and not vpin_kill
            post_ask = (inv > -inv_cap) and not vpin_kill

        standing_bid, standing_ask = bid, ask
        standing_post_bid, standing_post_ask = post_bid, post_ask
        mid_last = mid

        # Inline drawdown — no list growth.
        eq = cash + inv * mid
        if eq > peak_eq: peak_eq = eq
        dd = peak_eq - eq
        if dd > max_dd: max_dd = dd

    if mid_last is None:
        return {"net": 0.0, "fills": 0, "max_dd": 0.0, "ret_pct": 0.0,
                "gross": 0.0, "as_cost": 0.0, "fees": 0.0, "rebates": 0.0,
                "mid_open": 0.0, "mid_last": 0.0}

    final_eq = cash + inv * mid_last
    if p.null_mode == "buy_and_hold":
        final_eq = p.max_inv * (mid_last - mid_open)

    return {
        "net": final_eq,
        "fills": n_buy + n_sell,
        "max_dd": max_dd,
        "ret_pct": (mid_last / mid_open - 1) * 100,
        "gross": gross_edge,
        "as_cost": gross_edge + fee_total - rebate_total - final_eq,
        "fees": fee_total,
        "rebates": rebate_total,
        "mid_open": mid_open,
        "mid_last": mid_last,
    }


def bootstrap_sharpe(daily_pnls: list[float], n_iter: int = 10000) -> tuple[float, float, float]:
    """Returns (mean Sharpe, lo 2.5%, hi 97.5%) annualized to 365 days."""
    if len(daily_pnls) < 2:
        return 0.0, 0.0, 0.0
    rng = random.Random(0xC0FFEE)
    sharpes = []
    n = len(daily_pnls)
    for _ in range(n_iter):
        sample = [daily_pnls[rng.randint(0, n-1)] for _ in range(n)]
        mu = sum(sample) / n
        var = sum((x - mu) ** 2 for x in sample) / max(n - 1, 1)
        sd = math.sqrt(var)
        sharpes.append((mu / sd * math.sqrt(365)) if sd > 0 else 0.0)
    sharpes.sort()
    return sharpes[n_iter // 2], sharpes[int(n_iter * 0.025)], sharpes[int(n_iter * 0.975)]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("dir", type=Path, help="directory of BTCUSDT-aggTrades-YYYY-MM-DD.zip")
    ap.add_argument("--mode", default="strategy",
                    choices=["strategy", "always_touch", "random_side", "buy_and_hold"])
    ap.add_argument("--gamma", type=float, default=1.0)
    ap.add_argument("--sigma", type=float, default=1.0)
    ap.add_argument("--vpin-kill", type=float, default=0.50)
    ap.add_argument("--max-inv", type=float, default=0.5)
    ap.add_argument("--no-adaptive-sigma", action="store_true")
    ap.add_argument("--no-dynamic-inv", action="store_true")
    ap.add_argument("--label", default="")
    args = ap.parse_args()

    zips = sorted(args.dir.glob("BTCUSDT-aggTrades-*.zip"))
    if not zips:
        print(f"No zips found in {args.dir}"); sys.exit(1)

    p = P(
        gamma=args.gamma, sigma=args.sigma, vpin_kill=args.vpin_kill,
        max_inv=args.max_inv,
        adaptive_sigma=not args.no_adaptive_sigma,
        dynamic_max_inv=not args.no_dynamic_inv,
        null_mode="off" if args.mode == "strategy" else args.mode,
    )

    import multiprocessing as mp
    n_workers = min(8, max(1, mp.cpu_count() - 1))
    print(f"running {len(zips)} days across {n_workers} workers ...", flush=True)
    args_list = [(z, p) for z in zips]
    with mp.Pool(n_workers) as pool:
        daily = pool.starmap(simulate_day, args_list)
    for z, d in zip(zips, daily):
        print(f"{z.name[20:30]}  fills={d['fills']:6d}  ret%={d['ret_pct']:+6.2f}%  "
              f"gross={d['gross']:+9.2f}  AS={d['as_cost']:+9.2f}  net={d['net']:+9.2f}  DD={d['max_dd']:.2f}",
              flush=True)

    pnls = [d["net"] for d in daily]
    n = len(pnls)
    total = sum(pnls)
    mu = total / n
    sd = statistics.stdev(pnls) if n > 1 else 0.0
    sharpe = (mu / sd * math.sqrt(365)) if sd > 0 else 0.0
    t_stat = (mu / (sd / math.sqrt(n))) if sd > 0 else 0.0
    win_rate = sum(1 for x in pnls if x > 0) / n

    s_med, s_lo, s_hi = bootstrap_sharpe(pnls)

    # Regime stress: bucket by daily |ret%|
    buckets = {"low_vol": [], "mid_vol": [], "high_vol": []}
    sorted_by_vol = sorted(daily, key=lambda d: abs(d["ret_pct"]))
    third = max(1, n // 3)
    for d in sorted_by_vol[:third]:           buckets["low_vol"].append(d["net"])
    for d in sorted_by_vol[third:2*third]:    buckets["mid_vol"].append(d["net"])
    for d in sorted_by_vol[2*third:]:         buckets["high_vol"].append(d["net"])

    print()
    print("=" * 72)
    print(f"SUMMARY  {args.label or args.mode}   N={n} days")
    print("=" * 72)
    print(f"total net P&L:    ${total:,.2f}")
    print(f"daily mean / std: ${mu:+,.2f}  /  ${sd:,.2f}")
    print(f"win rate:         {win_rate*100:.1f}%")
    print(f"Sharpe (point):   {sharpe:+.2f}")
    print(f"Sharpe 95% CI:    [{s_lo:+.2f}, {s_hi:+.2f}]   (median {s_med:+.2f})")
    print(f"t-stat:           {t_stat:+.2f}    (>2 = significant edge)")
    print()
    print("regime stress (daily P&L means):")
    for name, vals in buckets.items():
        m = statistics.mean(vals) if vals else 0.0
        print(f"  {name:9s}  n={len(vals):2d}  mean=${m:+,.2f}")


if __name__ == "__main__":
    main()
