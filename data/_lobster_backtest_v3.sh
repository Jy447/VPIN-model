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
  echo
  echo "############### ${sym}  ${tag} ###############"
  python3 code/python/backtest_lobster.py --msg "$msg" --book "$book" "$@" 2>&1 | tail -28
}

# Common: institutional sizing, queue model on, NASDAQ Inverted-tier rebate (0.32 bp)
COMMON="--gamma 0.5 --sigma 0.05 --k 0.5 --max-inv 2000 --size 500 --as-window-sec 30 --queue-model on --fee-bp 0.30 --rebate-bp 0.32"

for sym in AAPL MSFT INTC; do
  # A) Baseline: mid anchor, no OBI, no VPIN kill
  run $sym "BASELINE  (mid, no OBI, no VPIN)" $COMMON \
      --use-microprice off --obi-threshold 1.0 --vpin-kill 1.0

  # B) + microprice anchor only
  run $sym "+ MICROPRICE" $COMMON \
      --use-microprice on  --obi-threshold 1.0 --vpin-kill 1.0

  # C) + microprice + OBI side gating
  run $sym "+ MICROPRICE + OBI(0.30)" $COMMON \
      --use-microprice on  --obi-threshold 0.30 --vpin-kill 1.0

  # D) + microprice + OBI + VPIN kill switch
  run $sym "+ MICROPRICE + OBI(0.30) + VPIN(>=0.40)" $COMMON \
      --use-microprice on  --obi-threshold 0.30 --vpin-kill 0.40
done
