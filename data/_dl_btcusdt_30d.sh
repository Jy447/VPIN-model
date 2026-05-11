#!/bin/bash
set -e
cd /home/sun/csapp/VPIN/data
mkdir -p btc_multi

# Download 30 days of BTCUSDT aggTrades from Binance public archive (Mar 2025).
n=0
for day in $(seq 1 30); do
  ymd=$(printf "2025-03-%02d" $day)
  out="btc_multi/BTCUSDT-aggTrades-${ymd}.zip"
  if [ -s "$out" ]; then
    n=$((n+1)); continue
  fi
  url="https://data.binance.vision/data/spot/daily/aggTrades/BTCUSDT/BTCUSDT-aggTrades-${ymd}.zip"
  if curl -sL --fail -o "$out" "$url"; then
    echo "$ymd  $(stat -c%s $out) bytes"
    n=$((n+1))
  else
    echo "$ymd  FAIL"
    rm -f "$out"
  fi
done
echo
echo "Total: $n files"
ls -la btc_multi/ | head -35
