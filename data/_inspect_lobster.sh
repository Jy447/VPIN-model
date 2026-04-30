#!/bin/bash
cd "$(dirname "$0")"
python3 << 'PY'
import zipfile
with zipfile.ZipFile('LOBSTER_AAPL_10.zip') as z:
    print("=== files in zip ===")
    for n in z.namelist(): print(" ", n, z.getinfo(n).file_size, "bytes")
    msg_name = [n for n in z.namelist() if 'message' in n.lower()][0]
    ob_name  = [n for n in z.namelist() if 'orderbook' in n.lower()][0]
    print("\n=== messages head ===")
    print(z.read(msg_name).decode().splitlines()[:3])
    print("\n=== orderbook head ===")
    print(z.read(ob_name).decode().splitlines()[:1])
    print("\n=== messages line count ===")
    print(z.read(msg_name).decode().count(chr(10)))
PY
