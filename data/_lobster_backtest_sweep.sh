#!/bin/bash
set -e
cd /home/sun/csapp/VPIN

# Make sure all 3 symbols are extracted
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
  echo
  echo "######################################################################"
  echo "### ${sym}  ${tag}"
  echo "######################################################################"
  python3 code/python/backtest_lobster.py --msg "$msg" --book "$book" "$@" 2>&1 | tail -32
}

# Same params, three symbols, with queue model + realistic NASDAQ fees
PARAMS_BASE="--gamma 2.0 --sigma 0.5 --k 0.5 --max-inv 50 --size 100 --fee-bp 0.3 --rebate-bp 0.2 --as-window-sec 30"

run AAPL "wide+tight, queue ON,  fee=0.3bp, rebate=0.2bp" $PARAMS_BASE --queue-model on
run AAPL "wide+tight, queue OFF, fee=0.3bp, rebate=0.2bp" $PARAMS_BASE --queue-model off
run MSFT "wide+tight, queue ON,  fee=0.3bp, rebate=0.2bp" $PARAMS_BASE --queue-model on
run INTC "wide+tight, queue ON,  fee=0.3bp, rebate=0.2bp" $PARAMS_BASE --queue-model on

# A tighter quoter (more fills) on AAPL to compare
run AAPL "narrow, queue ON, fee=0.3bp, rebate=0.2bp" --gamma 0.5 --sigma 0.5 --k 10 --max-inv 50 --size 100 --fee-bp 0.3 --rebate-bp 0.2 --as-window-sec 30 --queue-model on

# Same narrow, no rebate (NYSE Tape A non-tier)
run AAPL "narrow, queue ON, fee=0.3bp, rebate=0.0bp" --gamma 0.5 --sigma 0.5 --k 10 --max-inv 50 --size 100 --fee-bp 0.3 --rebate-bp 0.0 --as-window-sec 30 --queue-model on
