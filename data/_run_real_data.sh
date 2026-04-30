#!/bin/bash
set -e
cd /home/sun/csapp/VPIN/data

echo "===================================================================="
echo " 1) Build LOBSTER binary"
echo "===================================================================="
cd ../code
make lobster 2>&1 | tail -3
cd ../data

echo
echo "===================================================================="
echo " 2) Unzip LOBSTER samples"
echo "===================================================================="
for s in AAPL MSFT INTC AMZN GOOG; do
  python3 -c "
import zipfile, os
z = zipfile.ZipFile('LOBSTER_${s}_10.zip')
for n in z.namelist():
    if n.endswith('.csv'):
        z.extract(n, 'lobster_${s}/')
print('extracted', '${s}', 'files')
"
done
ls lobster_AAPL/

echo
echo "===================================================================="
echo " 3) Run C++ pipeline on real AAPL LOBSTER data"
echo "===================================================================="
MSG=$(ls lobster_AAPL/*message_10.csv)
BOOK=$(ls lobster_AAPL/*orderbook_10.csv)
../code/build/lobster_run --msg "$MSG" --book "$BOOK" --max-rows 100000 --verbose 2>&1 | tail -30

echo
echo "===================================================================="
echo " 4) VPIN-lite on commodity bars (Yahoo daily)"
echo "===================================================================="
for f in CLF GCF NGF SIF ZCF HGF; do
  echo "--- $f ---"
  python3 ../code/python/vpin_lite_bars.py "${f}_daily.csv" \
    --bucket-vol auto --n-buckets 20 \
    --out vpin_lite_${f}.csv 2>&1 | tail -8
done

echo
echo "===================================================================="
echo " 5) VPIN-lite on equity bars (Yahoo daily)"
echo "===================================================================="
for f in AAPL SPY QQQ TSLA; do
  echo "--- $f ---"
  python3 ../code/python/vpin_lite_bars.py "${f}_daily.csv" \
    --bucket-vol auto --n-buckets 20 \
    --out vpin_lite_${f}.csv 2>&1 | tail -8
done
