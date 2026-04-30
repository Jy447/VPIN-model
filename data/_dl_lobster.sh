#!/bin/bash
set -e
cd "$(dirname "$0")"
rm -f LOBSTER__10.zip
for s in AAPL MSFT INTC AMZN GOOG; do
  url="https://data.lobsterdata.com/info/sample/LOBSTER_SampleFile_${s}_2012-06-21_10.zip"
  if curl -sL --fail -o "LOBSTER_${s}_10.zip" "$url"; then
    sz=$(stat -c%s "LOBSTER_${s}_10.zip")
    echo "OK  ${s}  ${sz} bytes"
  else
    echo "FAIL ${s}"
  fi
done
ls -la LOBSTER_*.zip
