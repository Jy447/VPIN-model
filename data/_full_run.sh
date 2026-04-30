#!/bin/bash
set -e
cd /home/sun/csapp/VPIN/data

echo "===================================================================="
echo " 0) Download LOBSTER samples (if missing)"
echo "===================================================================="
for s in AAPL MSFT INTC AMZN GOOG; do
  if [ ! -s "LOBSTER_${s}_10.zip" ]; then
    url="https://data.lobsterdata.com/info/sample/LOBSTER_SampleFile_${s}_2012-06-21_10.zip"
    if curl -sL --fail -o "LOBSTER_${s}_10.zip" "$url"; then
      echo "downloaded ${s}: $(stat -c%s LOBSTER_${s}_10.zip) bytes"
    else
      echo "DOWNLOAD FAILED for ${s}"
    fi
  fi
done
rm -f LOBSTER__10.zip
ls -la LOBSTER_*.zip

echo
echo "===================================================================="
echo " 1) Build LOBSTER binary"
echo "===================================================================="
cd /home/sun/csapp/VPIN/code
make lobster
cd /home/sun/csapp/VPIN/data

echo
echo "===================================================================="
echo " 2) Unzip AAPL LOBSTER sample"
echo "===================================================================="
mkdir -p lobster_AAPL
python3 - <<'PY'
import zipfile, os
with zipfile.ZipFile('LOBSTER_AAPL_10.zip') as z:
    for n in z.namelist():
        if n.endswith('.csv'):
            z.extract(n, 'lobster_AAPL/')
            print('extracted', n, '->', os.path.getsize(f'lobster_AAPL/{n}'), 'bytes')
PY

echo
echo "===================================================================="
echo " 3) Run C++ pipeline on real AAPL LOBSTER data (100k rows)"
echo "===================================================================="
MSG=$(ls lobster_AAPL/*message_10.csv)
BOOK=$(ls lobster_AAPL/*orderbook_10.csv)
echo "msg:  $MSG"
echo "book: $BOOK"
/home/sun/csapp/VPIN/code/build/lobster_run --msg "$MSG" --book "$BOOK" --max-rows 100000 --verbose

echo
echo "===================================================================="
echo " 4) VPIN-lite on commodity bars (Yahoo daily)"
echo "===================================================================="
for f in CLF GCF SIF NGF ZCF HGF; do
  echo "--- $f ---"
  python3 /home/sun/csapp/VPIN/code/python/vpin_lite_bars.py "${f}_daily.csv" \
    --bucket-vol auto --n-buckets 20 \
    --out vpin_lite_${f}.csv | tail -8
done

echo
echo "===================================================================="
echo " 5) VPIN-lite on equity bars (Yahoo daily)"
echo "===================================================================="
for f in AAPL SPY QQQ TSLA; do
  echo "--- $f ---"
  python3 /home/sun/csapp/VPIN/code/python/vpin_lite_bars.py "${f}_daily.csv" \
    --bucket-vol auto --n-buckets 20 \
    --out vpin_lite_${f}.csv | tail -8
done
