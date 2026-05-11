"""
Offline microprice estimator (Stoikov 2018).

Builds a Markov-chain estimate of the microprice as a function of
(spread_state, imbalance_state). Each sample is one top-of-book change.
We split samples into two classes:

    absorbing      — mid actually moved this step.  Contributes immediate
                     payoff (next_mid - mid).
    non-absorbing  — mid stayed; only spread/imbalance moved.  Contributes
                     a row of the "stay" transition kernel B.

The fixed point we want is the expected total mid drift before the next
real price move, conditional on starting in state s:

    M(s)  =  g(s)  +  Σ_{s'}  B[s, s']  ·  M(s')

where g(s) = E[next_mid - mid · 1{absorbing} | s] is the per-step expected
payoff (= 0 when we don't absorb).  In matrix form:

    M  =  (I - B)^{-1}  g

That is the Stoikov 2018 microprice adjustment.  Add M(s) to the current
mid to get the microprice for state s.  By construction M is martingale
in the Markov chain — the first-order weighted-mid form in features.hpp
is *not*.

Output: JSON file ready to be inlined as a constexpr table, plus a header
file the C++ hot path can include directly.

CSV format (one row per LOB top-of-book change):
    ts_ns,bid_px,bid_qty,ask_px,ask_qty,trade_px(opt)
"""
from __future__ import annotations

import argparse
import csv
import json
import math
from collections import defaultdict
from dataclasses import dataclass
from pathlib import Path


N_IMBALANCE_BUCKETS = 10  # imbalance discretized into deciles
MAX_SPREAD_STATES   = 5   # spread of 1, 2, 3, 4, 5+ ticks


def imbalance_bucket(bid_q: float, ask_q: float) -> int:
    if bid_q + ask_q <= 0:
        return N_IMBALANCE_BUCKETS // 2
    imb = bid_q / (bid_q + ask_q)
    return min(N_IMBALANCE_BUCKETS - 1, int(imb * N_IMBALANCE_BUCKETS))


def spread_state(spread_ticks: int) -> int:
    return min(MAX_SPREAD_STATES - 1, max(0, spread_ticks - 1))


@dataclass
class Sample:
    state: tuple[int, int]
    next_state: tuple[int, int]
    mid: float
    next_mid: float


def parse_rows(path: Path, tick_size: float):
    with path.open() as f:
        rdr = csv.DictReader(f)
        for row in rdr:
            yield row


def collect(samples_path: Path, tick_size: float) -> list[Sample]:
    out: list[Sample] = []
    prev: tuple[int, int] | None = None
    prev_mid: float | None = None
    for row in parse_rows(samples_path, tick_size):
        bid_px = float(row["bid_px"])
        ask_px = float(row["ask_px"])
        bid_q  = float(row["bid_qty"])
        ask_q  = float(row["ask_qty"])
        spread_ticks = int(round((ask_px - bid_px) / tick_size))
        if spread_ticks <= 0:
            prev, prev_mid = None, None
            continue
        st = (spread_state(spread_ticks), imbalance_bucket(bid_q, ask_q))
        mid = 0.5 * (bid_px + ask_px)
        if prev is not None and prev_mid is not None:
            out.append(Sample(state=prev, next_state=st, mid=prev_mid, next_mid=mid))
        prev, prev_mid = st, mid
    return out


def state_index(s: tuple[int, int]) -> int:
    return s[0] * N_IMBALANCE_BUCKETS + s[1]


def all_states() -> list[tuple[int, int]]:
    return [(sp, im) for sp in range(MAX_SPREAD_STATES) for im in range(N_IMBALANCE_BUCKETS)]


def build_kernel(samples: list[Sample], tol: float = 1e-12):
    """Returns (g, B, counts) where g[s] is per-step expected mid jump on this
    step (zero if non-absorbing), and B[s, s'] is P(state s' next | currently in
    s, did NOT absorb).  Stoikov fixed point: M = (I - B)^-1 g.
    """
    states = all_states()
    n = len(states)
    g_sum = [0.0] * n           # Σ payoff on absorbing steps starting in s
    g_count = [0] * n           # number of absorbing samples starting in s
    stay_count = [0] * n        # number of non-absorbing samples starting in s
    B_count = [[0] * n for _ in range(n)]   # non-absorbing s -> s'

    for s in samples:
        i = state_index(s.state)
        if abs(s.next_mid - s.mid) > tol:
            g_sum[i]   += (s.next_mid - s.mid)
            g_count[i] += 1
        else:
            j = state_index(s.next_state)
            B_count[i][j] += 1
            stay_count[i] += 1

    total = [g_count[i] + stay_count[i] for i in range(n)]

    # g[s] = expected per-step jump = (Σ payoff over absorbing) / total samples
    #        (= prob_absorb * mean_jump_given_absorb)
    g = [(g_sum[i] / total[i]) if total[i] > 0 else 0.0 for i in range(n)]

    # B[s, s'] = (count of non-absorbing s->s') / total samples from s
    B = [[(B_count[i][j] / total[i]) if total[i] > 0 else 0.0
          for j in range(n)] for i in range(n)]
    return states, g, B, total


def solve_fixed_point(g: list[float], B: list[list[float]]) -> list[float]:
    """Solve M = g + B M  ⇔  (I - B) M = g via Gauss-Jordan elimination
    (no numpy dependency)."""
    n = len(g)
    A = [row[:] + [g[i]] for i, row in enumerate(B)]
    for i in range(n):
        for j in range(n):
            A[i][j] = (1.0 if i == j else 0.0) - A[i][j]

    for col in range(n):
        # partial pivot
        pivot = max(range(col, n), key=lambda r: abs(A[r][col]))
        if abs(A[pivot][col]) < 1e-15:
            continue   # state never observed; M = 0
        A[col], A[pivot] = A[pivot], A[col]
        pv = A[col][col]
        A[col] = [x / pv for x in A[col]]
        for r in range(n):
            if r == col: continue
            factor = A[r][col]
            if factor == 0.0: continue
            A[r] = [A[r][k] - factor * A[col][k] for k in range(n + 1)]
    return [A[i][n] for i in range(n)]


def emit_constexpr_header(states, M, tick: float, out: Path) -> None:
    out.write_text(
        "// AUTO-GENERATED by microprice_offline.py — do not edit by hand.\n"
        "// Stoikov 2018 microprice adjustment table M(spread, imbalance).\n"
        "// Index:  idx = spread_state * N_IMB + imbalance_bucket\n"
        "// Use:    microprice = mid + kMicropriceAdjust[idx] * tick_size\n"
        "#pragma once\n"
        "#include <array>\n"
        "namespace vpin {\n"
        f"inline constexpr std::size_t kMicropriceSpreadStates = {MAX_SPREAD_STATES};\n"
        f"inline constexpr std::size_t kMicropriceImbBuckets   = {N_IMBALANCE_BUCKETS};\n"
        f"inline constexpr std::array<double, {len(M)}> kMicropriceAdjust = {{\n"
        + "".join(f"    {m:+.10f},  // (sp={s[0]}, imb={s[1]})\n" for s, m in zip(states, M))
        + "};\n"
        "} // namespace vpin\n"
    )


def build_table(samples: list[Sample]) -> dict:
    states, g, B, total = build_kernel(samples)
    M = solve_fixed_point(g, B)
    return {
        "g":      {f"{s[0]},{s[1]}": gi for s, gi in zip(states, g)},
        "M":      {f"{s[0]},{s[1]}": mi for s, mi in zip(states, M)},
        "counts": {f"{s[0]},{s[1]}": c  for s, c  in zip(states, total)},
        "spread_states":   MAX_SPREAD_STATES,
        "imbalance_buckets": N_IMBALANCE_BUCKETS,
    }


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("csv", type=Path, help="L2 top-of-book CSV")
    ap.add_argument("--tick", type=float, default=0.01)
    ap.add_argument("--out",        type=Path, default=Path("microprice_table.json"))
    ap.add_argument("--out-header", type=Path, default=None,
                    help="Optional path to emit a C++ constexpr header")
    args = ap.parse_args()

    samples = collect(args.csv, args.tick)
    states, g, B, total = build_kernel(samples)
    M = solve_fixed_point(g, B)

    table = {
        "g":      {f"{s[0]},{s[1]}": gi for s, gi in zip(states, g)},
        "M":      {f"{s[0]},{s[1]}": mi for s, mi in zip(states, M)},
        "counts": {f"{s[0]},{s[1]}": c  for s, c  in zip(states, total)},
        "spread_states":   MAX_SPREAD_STATES,
        "imbalance_buckets": N_IMBALANCE_BUCKETS,
    }
    args.out.write_text(json.dumps(table, indent=2))

    obs = sum(1 for c in total if c > 0)
    nz_M = sum(1 for m in M if abs(m) > 1e-12)
    print(f"wrote {args.out}")
    print(f"  samples:        {len(samples)}")
    print(f"  states total:   {len(states)}  (observed: {obs}, non-zero M: {nz_M})")
    print(f"  |M| range:      min={min(M):+.6f}  max={max(M):+.6f}")
    print(f"  mean |M|:       {sum(abs(m) for m in M) / len(M):.6f}")
    if args.out_header is not None:
        emit_constexpr_header(states, M, args.tick, args.out_header)
        print(f"  header emitted: {args.out_header}")


if __name__ == "__main__":
    main()
