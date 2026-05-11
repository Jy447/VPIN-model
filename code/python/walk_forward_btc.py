"""
Walk-forward parameter selection on BTCUSDT.
Splits days 50/50 train/test, picks best gamma on train, evaluates frozen on test.
"""
from __future__ import annotations

import argparse
import math
import statistics
from pathlib import Path

from multi_day_btc import P, simulate_day, bootstrap_sharpe


def _sim(args):
    z, p = args
    return simulate_day(z, p)["net"]


def evaluate_set(zips, p):
    import multiprocessing as mp
    n_workers = min(8, max(1, mp.cpu_count() - 1))
    args_list = [(z, p) for z in zips]
    with mp.Pool(n_workers) as pool:
        pnls = pool.map(_sim, args_list)
    if not pnls:
        return 0.0, 0.0, 0.0
    mu = sum(pnls) / len(pnls)
    sd = statistics.stdev(pnls) if len(pnls) > 1 else 0.0
    sharpe = (mu / sd * math.sqrt(365)) if sd > 0 else 0.0
    return mu, sd, sharpe


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("dir", type=Path)
    args = ap.parse_args()
    zips = sorted(args.dir.glob("BTCUSDT-aggTrades-*.zip"))
    n = len(zips)
    half = n // 2
    train, test = zips[:half], zips[half:]
    print(f"Train: {train[0].name[20:30]}..{train[-1].name[20:30]} ({len(train)} days)")
    print(f"Test:  {test[0].name[20:30]}..{test[-1].name[20:30]} ({len(test)} days)")
    print()

    print(f"{'gamma':>6s}  {'train_mean':>11s}  {'train_Sharpe':>13s}  {'test_mean':>11s}  {'test_Sharpe':>12s}")
    best_gamma = None
    best_train_sharpe = -1e9
    rows = []
    for gamma in [0.3, 0.5, 1.0, 2.0, 4.0]:
        p = P(gamma=gamma, sigma=1.0, vpin_kill=0.50, max_inv=0.5,
              adaptive_sigma=True, dynamic_max_inv=True)
        mu_tr, sd_tr, sh_tr = evaluate_set(train, p)
        mu_te, sd_te, sh_te = evaluate_set(test, p)
        rows.append((gamma, mu_tr, sh_tr, mu_te, sh_te))
        print(f"{gamma:6.2f}  ${mu_tr:+9.2f}  {sh_tr:+12.2f}  ${mu_te:+9.2f}  {sh_te:+11.2f}")
        if sh_tr > best_train_sharpe:
            best_train_sharpe = sh_tr
            best_gamma = gamma
    print()
    chosen = next(r for r in rows if r[0] == best_gamma)
    print(f"Best on TRAIN: gamma={best_gamma}  (in-sample Sharpe {chosen[2]:+.2f})")
    print(f"Out-of-sample test  : daily mean ${chosen[3]:+.2f}   Sharpe {chosen[4]:+.2f}")
    print(f"In-sample → out-of-sample Sharpe degradation: "
          f"{(chosen[2] - chosen[4]):+.2f} ({(1 - chosen[4]/chosen[2])*100 if chosen[2] != 0 else 0:.0f}%)")


if __name__ == "__main__":
    main()
