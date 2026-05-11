#!/bin/bash
set -e
cd /home/sun/csapp/VPIN
DIR=data/btc_multi

run() {
  local label="$1"; shift
  echo
  echo "##############  $label  ##############"
  python3 code/python/multi_day_btc.py "$DIR" --label "$label" "$@" 2>&1 | tail -45
}

run "STRATEGY (Tier1+Tier2)" --mode strategy --gamma 1.0 --vpin-kill 0.50
run "NULL: always_touch"     --mode always_touch
run "NULL: random_side"      --mode random_side
run "NULL: buy_and_hold"     --mode buy_and_hold

echo
echo "##############  WALK-FORWARD  ##############"
python3 code/python/walk_forward_btc.py "$DIR"
