#!/bin/bash
set -e
cd /home/sun/csapp/VPIN

# Run with wider half-spread (small k) and tighter inventory.
run_one() {
  local g="$1" sg="$2" k="$3" fee="$4" maxi="$5"
  echo
  echo "=== gamma=${g} sigma=${sg} k=${k} fee_bp=${fee} max_inv=${maxi} ==="
  python3 code/python/backtest_as2008.py data/BTCUSDT-aggTrades-2025-03-01.zip \
    --gamma "${g}" --sigma "${sg}" --k "${k}" --max-inv "${maxi}" --size 0.01 --fee-bp "${fee}" 2>&1 | tail -22
}

# wider spread, tighter inv
run_one 2.0  0.5 0.5 0 0.5
run_one 2.0  0.5 0.5 1 0.5
run_one 4.0  0.3 0.3 0 0.2
run_one 4.0  0.3 0.3 1 0.2
# very wide passive only
run_one 1.0  1.0 0.2 0 0.1
run_one 1.0  1.0 0.2 1 0.1
