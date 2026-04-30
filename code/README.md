# Bridge Project — Crypto Market-Maker Skeleton

Minimal end-to-end implementation of the bridge project from `../README.md`:
synthetic L2 feed → SPSC ring → book → feature engine → AS2008 quoter, with a
Python VPIN sidecar publishing into POSIX shared memory.

No external libraries. Builds with `g++` ≥ 9 (uses `-std=c++2a` on g++-9, falls
back to `-std=c++20` on newer toolchains).

## Layout

```
code/
├── Makefile
├── include/
│   ├── arena.hpp          # PoolAllocator<T, Capacity> — Project A primitive
│   ├── spsc_ring.hpp      # SpscRing<T, Cap>           — LMAX-style lock-free
│   ├── order_book.hpp     # L2 OrderBook (binance depth-diff convention)
│   ├── features.hpp       # microprice / OBI / OFI / trade rate / spread vol
│   ├── strategy.hpp       # Avellaneda-Stoikov 2008 quoter
│   ├── hdr_lite.hpp       # log-bin latency histogram
│   ├── vpin_shmem.hpp     # POSIX shm reader for the Python VPIN sidecar
│   └── replay.hpp         # synthetic Binance-style depth + trade tape
├── src/
│   └── main.cpp           # producer / strategy threads + summary
├── tests/
│   ├── test_allocator.cpp # main() — also runs the others
│   ├── test_book.cpp
│   └── test_features.cpp
└── python/
    ├── vpin_sidecar.py    # publishes VPIN into /vpin_shm
    └── microprice_offline.py  # builds Stoikov microprice lookup table
```

## Build

```bash
make           # release build of ./build/mm
make test      # run all unit tests
make debug     # ASan/UBSan build
make clean
```

## Run (no VPIN)

```bash
./build/mm --n 200000 --verbose
```

Sample output (Ubuntu 20.04, WSL, ~10 yr-old laptop):

```
[5000] mid=29999.99 mp=29999.98 obi=-0.897 spr=3 ofi=-143 rate=3994 vpin=0 q=+0.3 -> ACTIVE bid=...
--- summary ---
events processed: 50000 in 0.01s (9309032 evt/s)
book_apply_ns   n=40138 mean=36  p50=32 p99=64  p999=64  max=14714
features_ns     n=40138 mean=20  p50=16 p99=16  p999=32  max=17990
quote_calc_ns   n=40138 mean=20  p50=16 p99=32  p999=32  max=933
```

Hot path is ~50 ns per book event end-to-end — the budget the README mentions
for OBI/OFI/microprice in C++ is real.

## Run (with VPIN sidecar)

Two terminals.

```bash
# T1
python3 python/vpin_sidecar.py --bucket-vol 200 --n-buckets 50

# T2
./build/mm --vpin-shm /vpin_shm --kill 0.40 --verbose
```

The strategy reads VPIN via a seqlock-protected POSIX shm block. When VPIN ≥
`--kill`, the quoter pulls all quotes (the Easley/LdP/O'Hara prescription,
qualified by Andersen-Bondarenko's critique — set the threshold conservatively).

## What maps to which paper

| File | Paper / Concept |
|---|---|
| `arena.hpp` | Project A — slab/pool/arena allocator |
| `spsc_ring.hpp` | LMAX Disruptor pattern, lock-free SPSC |
| `order_book.hpp` | Cont-Stoikov-Talreja (2010) order-book substrate |
| `features.hpp` (microprice) | Stoikov (2018) — first-order form; full Markov estimator built offline by `microprice_offline.py` |
| `features.hpp` (OBI / OFI) | Cont-Kukanov-Stoikov (2014) |
| `features.hpp` (trade rate) | Ané-Geman (2000) — event clock proxy |
| `strategy.hpp` | Avellaneda-Stoikov (2008) |
| `vpin_sidecar.py` | Easley-LdP-O'Hara (2011/2012) — VPIN with both signed-trade and BVC modes |
| `vpin_shmem.hpp` | Seqlock — Linux-kernel idiom for one-writer many-reader |
| `hdr_lite.hpp` | Latency measurement (Gil Tene's coordinated-omission caveat applies) |

## Known limitations / where to extend

- **Synthetic feed.** Replace `replay.hpp` with a real Binance/Coinbase
  WebSocket consumer (`boost::beast` or `uWebSockets`).
- **L2 only.** No L3 / per-order tracking. Add `Order` intrusive list inside
  `PriceLevel` to support order-by-order venues (NASDAQ ITCH).
- **Microprice.** Hot path uses the first-order form. Build the full
  Stoikov Markov-chain table offline with `microprice_offline.py` and ship
  it into the C++ binary as a `constexpr` array.
- **Inventory dynamics.** The fill simulation in `main.cpp` is a toy. For
  real backtests, add a queue-position simulator that consumes both your
  resting orders and the real LOB updates.
- **Order router.** Not implemented. Add a separate thread reading from
  another `SpscRing`, sending REST/WebSocket orders to the venue.
- **OS tuning.** For real low-latency runs: `isolcpus`, `nohz_full`,
  `taskset` the strategy thread to a dedicated core, `mlockall`,
  enable Transparent Huge Pages cautiously.

## Reading order to understand the code

1. `arena.hpp` and `spsc_ring.hpp` — the infra layer.
2. `order_book.hpp` — what the infra holds.
3. `features.hpp` — what the strategy consumes.
4. `strategy.hpp` — the AS2008 closed form.
5. `main.cpp` — how the threads wire together.
6. `vpin_sidecar.py` + `vpin_shmem.hpp` — Python ↔ C++ bridge.

That order matches the dependency arrows; you can read top-to-bottom.
