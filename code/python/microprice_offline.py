"""
Offline microprice estimator (Stoikov 2018, simplified).

Builds a Markov-chain estimate of the microprice as a function of
(spread_state, imbalance_state) on historical L2 snapshots. The result is a
lookup table the C++ feature engine ships as a constexpr array.

Pseudocode of the iteration:
    G = E[mid_{t+1} - mid_t | (spread, imbalance)]              # one-tick adjustment
    while not converged:
        G = G_immediate + sum_{(s', i')} P((s,i) -> (s',i')) * G

This module computes G_immediate and a transition kernel from CSV input;
the iteration is left as a TODO so you can wire your own data into it.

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


def build_table(samples: list[Sample]) -> dict:
    g_immediate: dict[tuple[int, int], list[float]] = defaultdict(list)
    transitions: dict[tuple[int, int], dict[tuple[int, int], int]] = defaultdict(lambda: defaultdict(int))
    counts: dict[tuple[int, int], int] = defaultdict(int)

    for s in samples:
        g_immediate[s.state].append(s.next_mid - s.mid)
        transitions[s.state][s.next_state] += 1
        counts[s.state] += 1

    g1 = {k: (sum(v) / len(v) if v else 0.0) for k, v in g_immediate.items()}
    p  = {
        k: {kk: vv / counts[k] for kk, vv in t.items()}
        for k, t in transitions.items()
    }

    return {
        "g_immediate": {f"{k[0]},{k[1]}": v for k, v in g1.items()},
        "transitions": {
            f"{k[0]},{k[1]}": {f"{kk[0]},{kk[1]}": vv for kk, vv in t.items()}
            for k, t in p.items()
        },
        "counts": {f"{k[0]},{k[1]}": v for k, v in counts.items()},
    }


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("csv", type=Path, help="L2 top-of-book CSV")
    ap.add_argument("--tick", type=float, default=0.01)
    ap.add_argument("--out", type=Path, default=Path("microprice_table.json"))
    args = ap.parse_args()

    samples = collect(args.csv, args.tick)
    table = build_table(samples)
    args.out.write_text(json.dumps(table, indent=2))
    print(f"wrote {args.out} | {len(samples)} samples | "
          f"{len(table['g_immediate'])} states")
    print("Next step: iterate G = G_imm + P @ G to fixed point in your model.")


if __name__ == "__main__":
    main()
