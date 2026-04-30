#!/bin/bash
set -e
cd /home/sun/csapp/VPIN

run_one() {
  local g="$1" sg="$2" k="$3" fee="$4"
  echo
  echo "=== gamma=${g} sigma=${sg} k=${k} fee_bp=${fee} ==="
  python3 code/python/backtest_as2008.py data/BTCUSDT-aggTrades-2025-03-01.zip \
    --gamma "${g}" --sigma "${sg}" --k "${k}" --max-inv 5.0 --size 0.01 --fee-bp "${fee}" \
    --out "data/equity_btc_g${g}_s${sg}_k${k}_f${fee}.csv" 2>&1 | tail -22
}

run_one 0.5 0.5 10 0
run_one 0.5 0.5 10 1
run_one 1.0 0.3 20 0
run_one 1.0 0.3 20 1
run_one 2.0 0.2 50 0
run_one 2.0 0.2 50 1
