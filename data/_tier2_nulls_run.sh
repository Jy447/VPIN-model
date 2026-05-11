#!/bin/bash
set -e
cd /home/sun/csapp/VPIN

for sym in AAPL MSFT INTC; do
  d="data/lobster_${sym}"
  if [ ! -d "$d" ] || [ -z "$(ls -A $d 2>/dev/null)" ]; then
    mkdir -p "$d"
    python3 -c "
import zipfile
with zipfile.ZipFile('data/LOBSTER_${sym}_10.zip') as z:
    for n in z.namelist():
        if n.endswith('.csv'):
            z.extract(n, 'data/lobster_${sym}/')
"
  fi
done

run() {
  local sym="$1" tag="$2"; shift 2
  local msg=$(ls data/lobster_${sym}/*message_10.csv)
  local book=$(ls data/lobster_${sym}/*orderbook_10.csv)
  printf "\n--- %s | %s ---\n" "$sym" "$tag"
  python3 code/python/backtest_lobster.py --msg "$msg" --book "$book" "$@" 2>&1 | tail -22
}

COMMON="--gamma 0.5 --sigma 0.05 --k 0.5 --max-inv 2000 --size 500 --as-window-sec 30 --queue-model on --fee-bp 0.30 --rebate-bp 0.32"
TIER1="--use-microprice on --obi-threshold 0.30"

for sym in AAPL MSFT INTC; do
  # Tier 1 baseline (already known good)
  run $sym "Tier1 (microprice + OBI)" $COMMON $TIER1 --vpin-kill 1.0

  # Tier 2 — adaptive sigma
  run $sym "Tier1 + adaptive σ̂" $COMMON $TIER1 --vpin-kill 1.0 \
      --adaptive-sigma on --sigma-window-events 200

  # Tier 2 — adaptive σ̂ + dynamic max_inv
  run $sym "Tier1 + adaptive σ̂ + dyn max_inv" $COMMON $TIER1 --vpin-kill 1.0 \
      --adaptive-sigma on --dynamic-max-inv on

  # Tier 2 — full: adaptive σ̂ + dynamic max_inv + EOD taper
  run $sym "Tier1 + Tier2 FULL" $COMMON $TIER1 --vpin-kill 1.0 \
      --adaptive-sigma on --dynamic-max-inv on --eod-taper-weight 5.0

  # Null benchmarks
  run $sym "NULL: always_touch (no skew)"  $COMMON --use-microprice off --null-mode always_touch
  run $sym "NULL: random_side"             $COMMON --use-microprice off --null-mode random_side
  run $sym "NULL: buy_and_hold"            $COMMON --use-microprice off --null-mode buy_and_hold
done
