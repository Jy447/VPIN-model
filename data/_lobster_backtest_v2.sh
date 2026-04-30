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
  echo "############################################################"
  echo "### ${sym}  ${tag}"
  echo "############################################################"
  python3 code/python/backtest_lobster.py --msg "$msg" --book "$book" "$@" 2>&1 | tail -28
}

# Institutional sizing: 500 shares/quote, max 2000 inv (=$60k-1.2M depending on price)
COMMON="--gamma 0.5 --sigma 0.05 --k 0.5 --max-inv 2000 --size 500 --as-window-sec 30"

run AAPL "queue ON,  fee=0.3bp, rebate=0.2bp" $COMMON --queue-model on  --fee-bp 0.3 --rebate-bp 0.2
run AAPL "queue OFF, fee=0.3bp, rebate=0.2bp" $COMMON --queue-model off --fee-bp 0.3 --rebate-bp 0.2
run AAPL "queue ON,  fee=0.3bp, NO rebate"    $COMMON --queue-model on  --fee-bp 0.3 --rebate-bp 0.0
run AAPL "queue ON,  ZERO fees"                $COMMON --queue-model on  --fee-bp 0.0 --rebate-bp 0.0

run MSFT "queue ON,  fee=0.3bp, rebate=0.2bp" $COMMON --queue-model on  --fee-bp 0.3 --rebate-bp 0.2
run MSFT "queue OFF, fee=0.3bp, rebate=0.2bp" $COMMON --queue-model off --fee-bp 0.3 --rebate-bp 0.2

run INTC "queue ON,  fee=0.3bp, rebate=0.2bp" $COMMON --queue-model on  --fee-bp 0.3 --rebate-bp 0.2
run INTC "queue OFF, fee=0.3bp, rebate=0.2bp" $COMMON --queue-model off --fee-bp 0.3 --rebate-bp 0.2
