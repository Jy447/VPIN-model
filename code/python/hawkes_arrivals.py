"""
Fit an exponential Hawkes process to a stream of trade arrival times.

Model:
    λ(t) = μ + Σ_{t_i < t}  α · exp( −β · (t − t_i) )

Three parameters per stock:
    μ : baseline intensity (events / sec)
    α : self-excitation amplitude (each trade adds α to intensity)
    β : exponential decay rate (1/sec); higher = faster forgetting

Stability:  α / β  <  1   (otherwise the chain explodes).

Why we use it
-------------
AS2008 assumes Poisson arrivals → constant intensity → no clustering.  Real
trades cluster (informed flow triggers more informed flow).  Hawkes captures
that with one extra parameter.  Branching ratio  α/β  is the key number:
    0   = pure Poisson (no clustering)
    →1  = high clustering, near-explosive
The fitted ratio per stock is what the strategy then uses to widen spreads
when trade clustering is detected — exactly the regime AS2008 underprices.

Usage
-----
    python3 hawkes_arrivals.py path/to/lobster_message.csv \
        [--max-events 200000] [--out fit.json]

LOBSTER message file: time_sec column 0; we treat exec events (4,5) as
trades.  For Binance aggTrades, pass a CSV with column 0 = ts in seconds.
"""
from __future__ import annotations

import argparse
import json
import math
import sys
from pathlib import Path

import numpy as np


def load_lobster_trade_times(msg_path: Path, max_events: int = 0) -> np.ndarray:
    """Returns trade times (seconds) for LOBSTER event_type ∈ {4,5}."""
    out = []
    with msg_path.open() as f:
        for i, line in enumerate(f):
            row = line.rstrip().split(",")
            if len(row) < 6:
                continue
            try:
                t = float(row[0]); evt = int(row[1])
            except ValueError:
                continue
            if evt in (4, 5):
                out.append(t)
            if max_events and len(out) >= max_events:
                break
    return np.asarray(out, dtype=np.float64)


def hawkes_neg_log_lik(params, t):
    """Negative log-likelihood of an exponential-kernel Hawkes process on
    arrival times t.  Recursive O(N) intensity update.
    """
    mu, alpha, beta = params
    if mu <= 0 or alpha < 0 or beta <= 0:
        return 1e18

    n  = t.shape[0]
    T  = t[-1] - t[0]
    R  = 0.0                         # recursive sum: Σ exp(−β·(t_i − t_{j<i}))
    log_intensity_sum = 0.0
    for i in range(n):
        if i > 0:
            R = math.exp(-beta * (t[i] - t[i - 1])) * (1.0 + R)
        lam_i = mu + alpha * R
        if lam_i <= 0:
            return 1e18
        log_intensity_sum += math.log(lam_i)

    # Compensator  ∫_0^T λ(s) ds  =  μ T  +  Σ_i  (α/β)·(1 − exp(−β·(T − t_i)))
    decay = np.exp(-beta * (t[-1] - t))
    compensator = mu * T + (alpha / beta) * np.sum(1.0 - decay)
    return compensator - log_intensity_sum


def fit_hawkes(t: np.ndarray, n_restarts: int = 6, seed: int = 0) -> dict:
    """Random-restart hill climber on (μ, α, β).  Tiny grid + coordinate
    descent; no scipy dependency.  Adequate for ~10^5 events.
    """
    rng = np.random.default_rng(seed)
    rate = len(t) / (t[-1] - t[0])

    def grid_local(p, axis, mults):
        best, best_v = p, hawkes_neg_log_lik(p, t)
        for m in mults:
            cand = list(p); cand[axis] = max(1e-9, p[axis] * m)
            v = hawkes_neg_log_lik(cand, t)
            if v < best_v:
                best_v, best = v, tuple(cand)
        return list(best), best_v

    best = None
    best_v = float("inf")
    for _ in range(n_restarts):
        # initial guesses spread around rate (Poisson) and α/β = 0.3 typical
        p = [rate * rng.uniform(0.2, 0.9),
             rng.uniform(0.5, 5.0),
             rng.uniform(1.0, 50.0)]
        for _ in range(8):
            for axis in (0, 1, 2):
                mults = [0.5, 0.7, 0.85, 1.0, 1.18, 1.4, 2.0]
                p, v = grid_local(p, axis, mults)
        if v < best_v:
            best_v, best = v, p

    mu, alpha, beta = best
    branching = alpha / beta
    return {
        "mu": mu, "alpha": alpha, "beta": beta,
        "branching_ratio": branching,
        "neg_log_lik": best_v,
        "n_events": int(len(t)),
        "duration_sec": float(t[-1] - t[0]),
        "poisson_rate": float(rate),
    }


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("msg", type=Path, help="LOBSTER message CSV")
    ap.add_argument("--max-events", type=int, default=200_000)
    ap.add_argument("--out", type=Path, default=None)
    ap.add_argument("--label", type=str, default="")
    args = ap.parse_args()

    t = load_lobster_trade_times(args.msg, args.max_events)
    if len(t) < 200:
        print(f"too few events ({len(t)})", file=sys.stderr); sys.exit(1)

    fit = fit_hawkes(t)
    fit["symbol"] = args.label or args.msg.stem.split("_")[0]

    print(f"\n=== Hawkes fit  ({fit['symbol']}) ===")
    print(f"  events:        {fit['n_events']:,}  over {fit['duration_sec']:.0f}s")
    print(f"  Poisson rate:  {fit['poisson_rate']:.2f}  events/sec")
    print(f"  μ (baseline):  {fit['mu']:.4f}  events/sec")
    print(f"  α (excitation):{fit['alpha']:.4f}")
    print(f"  β (decay):     {fit['beta']:.4f}  1/sec")
    print(f"  branching α/β: {fit['branching_ratio']:.4f}")
    print(f"  −log L:        {fit['neg_log_lik']:.1f}")
    poisson_nll = -np.sum(np.log(fit['poisson_rate'])) * fit['n_events'] \
                  + fit['poisson_rate'] * fit['duration_sec']
    print(f"  Poisson −log L:{poisson_nll:.1f}")
    print(f"  ΔlogL (Hawkes − Poisson): {poisson_nll - fit['neg_log_lik']:+.1f}"
          "    (positive = Hawkes wins)")

    if args.out:
        args.out.write_text(json.dumps(fit, indent=2))
        print(f"  wrote {args.out}")


if __name__ == "__main__":
    main()
