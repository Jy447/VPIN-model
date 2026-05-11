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
│   ├── spsc_ring.hpp      # SpscRing<T, Cap>           — LMAX-style 1P/1C lock-free
│   ├── mpsc_queue.hpp     # MpscQueue<T, Cap>          — Vyukov NP/1C lock-free
│   ├── lf_hashmap.hpp     # LfHashMap<K, V, Cap>       — open-addressing + tombstones
│   ├── order_book.hpp     # L2 OrderBook (binance depth-diff convention)
│   ├── l3_order_book.hpp  # L3 form: intrusive list + arena + id-hash
│   ├── features.hpp       # microprice / OBI / OFI / trade rate / spread vol
│   ├── microprice_table.hpp  # auto-generated Stoikov fixed-point lookup
│   ├── strategy.hpp       # Avellaneda-Stoikov 2008 quoter
│   ├── risk.hpp           # RiskDaemon thread — PnL/position/rate kill switch
│   ├── feed_handler.hpp   # boost::beast Binance WS consumer (depth + trades)
│   ├── hdr_lite.hpp       # log-bin latency histogram
│   ├── vpin_shmem.hpp     # POSIX shm reader for the Python VPIN sidecar
│   └── replay.hpp         # synthetic Binance-style depth + trade tape
├── src/
│   ├── main.cpp           # producer / strategy threads + summary
│   └── lobster_run.cpp    # LOBSTER replay + full P&L decomposition
├── tests/
│   ├── test_allocator.cpp # main() — also runs the others
│   ├── test_book.cpp
│   ├── test_features.cpp
│   └── test_concurrent.cpp # MPSC + LfHashMap + L3OrderBook concurrent tests
└── python/
    ├── vpin_sidecar.py    # publishes VPIN into /vpin_shm
    ├── hawkes_arrivals.py # fits exponential Hawkes (μ, α, β) per stock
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

---

# Detailed Walkthrough — How the Pipeline Actually Works

The section above is the *what*. Everything below is the *how* — a
diagram-heavy, line-by-line walkthrough of what happens to a single market
event as it travels through the C++ stack, what every piece of math means,
and how each empirical number on the parent README's front page was
actually produced.

Read this if you want to understand the code, debug a number, or port the
ideas into a different system.

---

## 1. Bird's-eye data flow

```
                                  REAL OR SIMULATED EXCHANGE TAPE
                                  ───────────────────────────────
                                                 │
                    ┌────────────────────────────┼────────────────────────────┐
                    │                            │                            │
                    ▼                            ▼                            ▼
            Binance WebSocket             LOBSTER message+           Synthetic generator
            depth + trades                orderbook CSVs              (replay.hpp)
            (production)                  (real NASDAQ)               (CI / dev)
                    │                            │                            │
                    └────────────────────────────┼────────────────────────────┘
                                                 │
                                  Event = variant<DepthEvent, TradeEvent>
                                                 │
                                                 ▼
                              ┌─────────────────────────────────────┐
                              │  PRODUCER THREAD (feed handler)     │
                              │  parse → Event → SpscRing::push     │
                              └─────────────────────────────────────┘
                                                 │
                                                 ▼
                                    ┌──────────────────────┐
                                    │  SpscRing<Event,2¹⁶> │  lock-free
                                    │  cache-padded slots  │  LMAX-style
                                    └──────────────────────┘
                                                 │
                                                 ▼
        ┌──────────────────────────────────────────────────────────────────────┐
        │  CONSUMER THREAD (strategy core, pinned to one CPU)                  │
        │                                                                      │
        │   while (true) {                                                     │
        │     SpscRing::pop(ev)         ┌──── DepthEvent ────┐                 │
        │     visit(ev) ──────────────► │ OrderBook::apply   │ ~64-256 ns      │
        │                               └────────┬───────────┘                 │
        │                                        ▼                             │
        │                               ┌────────────────────┐                 │
        │                               │ FeatureEngine      │ ~16-32 ns      │
        │                               │  ▸ microprice      │                 │
        │                               │  ▸ OBI             │                 │
        │                               │  ▸ OFI             │                 │
        │                               │  ▸ spread vol      │                 │
        │                               └────────┬───────────┘                 │
        │                                        ▼                             │
        │                               ┌────────────────────┐                 │
        │                               │ VpinReader::read() │ ~10 ns          │
        │                               │   (POSIX shm,      │                 │
        │                               │    seqlock)        │                 │
        │                               └────────┬───────────┘                 │
        │                                        ▼                             │
        │                               ┌────────────────────┐                 │
        │                               │ AS2008Quoter::quote│ ~8-16 ns        │
        │                               │  reservation price │                 │
        │                               │  half-spread       │                 │
        │                               │  kill switch       │                 │
        │                               └────────┬───────────┘                 │
        │                                        ▼                             │
        │   ┌──── TradeEvent ────┐      ┌────────────────────┐                 │
        │   │ feat.on_trade()    │      │ Quote → SpscRing   │ to router       │
        │   │ inventory tick     │      │  (out)             │                 │
        │   └────────────────────┘      └────────────────────┘                 │
        └──────────────────────────────────────────────────────────────────────┘
                                                 │
                                                 ▼
                              ┌─────────────────────────────────────┐
                              │  ROUTER THREAD                       │
                              │  REST/WS submit/cancel/replace       │  (TODO)
                              └─────────────────────────────────────┘

   Side channel  ┌──────────────────────────────────┐
                 │  PYTHON VPIN SIDECAR             │
                 │  trade tape → bucket → BVC/sign  │
                 │  → seqlock-publish into          │
                 │    /dev/shm/vpin_shm             │
                 └──────────────────────────────────┘
```

Three threads, one strategy core, one shared memory hop. The consumer thread
never blocks on a syscall in steady state; the only way it touches the kernel
is on the initial mmap of the VPIN block.

---

## 2. The five primitives, in order of dependency

The reading order below matches the dependency arrows. Read top-to-bottom and
nothing forward-references anything you have not seen.

### 2.1 `arena.hpp` — `PoolAllocator<T, Capacity>`

A slab/pool/freelist. Pre-allocates `Capacity` slots once, hands them out via
`allocate()`, returns them via `deallocate()`. O(1), zero syscalls, zero heap
ops in steady state.

```
Construction (Capacity = 8):

  storage_ = aligned_alloc(8 × sizeof(T))
  free_    = [ &slot7, &slot6, &slot5, &slot4, &slot3, &slot2, &slot1, &slot0 ]
                                                                           ▲
                                                                           │
                                                                       top of vector

After 3 allocations:

  storage_ = [ T0  T1  T2  --  --  --  --  --   ]
              ^   ^   ^
              |   |   └── slot 2 (just allocated)
              |   └────── slot 1
              └────────── slot 0
  free_    = [ &slot7, &slot6, &slot5, &slot4, &slot3 ]
                                                  ▲
                                                  └── pop() returns &slot3 next

Cost of allocate(): one vector::pop_back + one placement-new.
                    ~3 ns on a modern x86.

Cost of malloc():   variable. 50–500 ns. Locks tcache, walks bins, syscalls
                    on cold paths. Worst-case unbounded.
```

This is **the** primitive that makes a production order book possible. The
naive `new Order` per `AddOrder` — at NASDAQ rates of millions/sec — destroys
your L1 cache, TLB-misses on every level traversal, and serializes through
glibc's malloc lock.

The real production form adds an **intrusive doubly-linked list** through
each `Order` so a `PriceLevel` can hold an O(1)-traversable FIFO of orders
without a `std::list<Order*>`:

```
struct Order {           ┌─ Cache line 0 (64 B) ─────────────────────┐
    Order*  prev;        │ prev | next | level | order_id |          │
    Order*  next;        │ qty  | side | --pad-- (false-share armor) │
    PriceLevel* level;   └───────────────────────────────────────────┘
    uint64_t order_id;
    uint32_t qty;
    uint8_t  side;
} __attribute__((aligned(64)));

PriceLevel {
    int64_t price;
    uint32_t total_qty;
    Order* head ──┐
    Order* tail ──┼──► O0 ⇄ O1 ⇄ O2 ⇄ O3   (intrusive FIFO, per price level)
                  └──►                  ▲
                                        └── back of queue
}
```

This project ships the L2 form (price-keyed `std::map`, no per-order tracking)
because Binance public depth is L2 only. The arena is still load-bearing —
even the L2 `PriceLevel` map nodes are heap-allocated by `std::map`, and you
can substitute a custom node allocator using `PoolAllocator` when porting to
NASDAQ ITCH.

### 2.2 `spsc_ring.hpp` — `SpscRing<T, Capacity>`

LMAX-Disruptor pattern, single-producer/single-consumer. `Capacity` must be a
power of two so the index wrap is a `&` mask, not a `%`.

```
                head_ (producer-only, atomic)        tail_ (consumer-only, atomic)
                  │                                          │
                  ▼                                          ▼
                ┌───┬───┬───┬───┬───┬───┬───┬───┐
   buf_[8]:     │ E2│ E3│ E4│ E5│ E6│   │   │ E1│   ← elements
                └───┴───┴───┴───┴───┴───┴───┴───┘
                  0   1   2   3   4   5   6   7

   size() = head_ - tail_  (uint64 monotone counters; the ring index is
                            counter & (Capacity-1))

   Memory ordering:
     producer:   load tail_ (acquire)  →  publish head_+1 (release)
     consumer:   load head_ (acquire)  →  publish tail_+1 (release)

   Cache layout (the alignas(kCacheLine) on each member):

     ┌─ 64 B ─────┬─ 64 B ─────┬─ Capacity × sizeof(T) ─┐
     │ head_      │ tail_      │ buf_                   │
     └────────────┴────────────┴────────────────────────┘
       │ writer's │ reader's
       │ line     │ line  ← false-sharing avoided
```

Without the cache-line padding, the producer's CAS on `head_` would constantly
invalidate the consumer's L1 line that holds `tail_`, killing throughput. The
60-byte gap is wasted DRAM that buys you ~30% on a contended workload.

### 2.3 `order_book.hpp` — `OrderBook` (L2)

Two `std::map<int64_t, int64_t>` — bids (price → total qty) and asks. `O(log n)`
per update; `n` is small (~20 levels live), so log n is ~4–5 cache-friendly
pointer chases.

```
   bids_  (descending iteration via rbegin):       asks_  (ascending via begin):

      price       qty                                   price       qty
   ┌─────────┬─────────┐                            ┌─────────┬─────────┐
   │ 100.04  │   500   │  ← best_bid                │ 100.05  │   200   │  ← best_ask
   ├─────────┼─────────┤                            ├─────────┼─────────┤
   │ 100.03  │  1200   │                            │ 100.06  │   600   │
   ├─────────┼─────────┤                            ├─────────┼─────────┤
   │ 100.02  │  3000   │                            │ 100.07  │   100   │
   └─────────┴─────────┘                            └─────────┴─────────┘

   apply(Side::Bid, 10004, 0)     →  bids_.erase(10004)        // Binance "qty=0 = delete"
   apply(Side::Bid, 10005, 800)   →  bids_[10005] = 800        // new level
   apply(Side::Bid, 10004, 700)   →  bids_[10004] = 700        // size update
```

LOBSTER's flavor differs slightly: rather than diffs, every row carries the
post-update top-10 snapshot. `lobster_run.cpp::replace_book()` therefore wipes
both maps and rebuilds them — cheaper than diffing because the work is bounded
to 20 inserts per row (1 µs amortized). That choice is what shows up in the
RESULTS.md latency table as `book_replace_ns` ≈ 256 ns vs `book_apply_ns` ≈
64 ns synthetic.

### 2.4 `features.hpp` — the indicators, recomputed every event

This is the core of the project. Five quantities, all in O(1) per book event,
none of them allocating:

```
            ┌─────────────────── microprice ────────────────────┐
            │  size-weighted "fair price" — Stoikov 2018, 1st-order:    │
            │                                                    │
            │      P_micro = (P_bid · Q_ask + P_ask · Q_bid)     │
            │                ───────────────────────────────     │
            │                          Q_bid + Q_ask             │
            │                                                    │
            │  WHY INVERTED: thin side = easy to eat through →   │
            │  next print likely on that side → fair price tilts │
            │  toward it.                                        │
            └────────────────────────────────────────────────────┘

            ┌─────────────────── OBI ───────────────────────────┐
            │  Cont-Stoikov-Talreja (2010), top-of-book form:    │
            │                                                    │
            │      OBI = (Q_bid - Q_ask) / (Q_bid + Q_ask)       │
            │                                                    │
            │  range:  [-1, +1]                                  │
            │  reading: +0.9 ≈ "next tick up"                    │
            │           -0.9 ≈ "next tick down"                  │
            │            0   ≈ "balanced"                        │
            └────────────────────────────────────────────────────┘

            ┌─────────────────── OFI ───────────────────────────┐
            │  Cont-Kukanov-Stoikov (2014), running signed sum   │
            │  at the top of book:                               │
            │                                                    │
            │     ΔOFI on each book update e_n =                 │
            │       e_n = +Q_bid_new      if bid moves UP        │
            │           = -Q_bid_old      if bid moves DOWN      │
            │           = +(Q_bid_new - Q_bid_old)  same level   │
            │           - (mirror logic for the ask side)        │
            │                                                    │
            │     OFI_T = Σ_{n=1..T} e_n                         │
            │                                                    │
            │  Cont-Kukanov-Stoikov: ΔP ≈ β · OFI / depth.       │
            │  This is the "linear price impact in OFI" result.  │
            └────────────────────────────────────────────────────┘

            ┌─────────────────── trade rate ────────────────────┐
            │  Ané-Geman (2000) event clock proxy.               │
            │  EWMA of inverse inter-arrival time:               │
            │                                                    │
            │     dt = (now - last_trade_ns) · 10⁻⁹              │
            │     inst_rate = 1 / dt          [trades / sec]     │
            │     rate ← (1-α)·rate + α·inst_rate                │
            │                                                    │
            │  α = 0.02 → effective half-life ≈ 35 events.       │
            └────────────────────────────────────────────────────┘

            ┌─────────────────── spread vol ────────────────────┐
            │  EWMSD of the bid-ask spread in ticks.             │
            │                                                    │
            │     d   = spread - μ                               │
            │     μ   ← μ + α·d                                  │
            │     σ²  ← (1-α)·(σ² + α·d²)                        │
            │     spread_vol = √σ²                               │
            │                                                    │
            │  Welford-style; never needs to store the window.   │
            └────────────────────────────────────────────────────┘
```

Worked numerical example for microprice and OBI:

```
   bid 100.00  size 10000   ← deep
   ask 100.02  size   100   ← thin

   mid        = (100.00 + 100.02) / 2 = 100.01
   microprice = (100.00 · 100 + 100.02 · 10000) / (10000 + 100)
              = (10000 + 1000200) / 10100
              ≈ 100.0198    ◄── basically at the ask
   OBI        = (10000 - 100) / (10100) = +0.980
```

Mid says "fair price 100.01." Microprice says "fair price 100.02 — anyone
sane is about to lift the offer." OBI says "+0.98 of the top-of-book is
bid-side." All three agree: the next tick is UP.

When a market maker prices off **mid**, they leak ~0.01 of edge per round-
trip. When they price off **microprice**, they don't. That's why every
modern AS2008 implementation uses microprice as the anchor.

A unit test in `tests/test_features.cpp` proves this exact directional
property:

```cpp
EXPECT(s.microprice > s.mid);   // heavy bid → microprice tilts to ask
EXPECT(s.obi > 0.9);            // strong bid pressure
```

### 2.5 `strategy.hpp` — Avellaneda-Stoikov (2008) closed form

Inputs: a `Snapshot` (microprice, OBI, etc.), the strategy's own inventory
`q`, the live VPIN scalar, and the time remaining in the session.

Outputs: a `Quote` with `bid_price`, `ask_price`, `bid_size`, `ask_size`,
and a boolean `active`.

The math, with every symbol explained:

```
   Step 1.  τ  =  (T − t) / T            ← session time remaining, normalized

   Step 2.  reservation price (the MM's personal "fair price" given inventory)

              r  =  anchor  −  q · γ · σ² · τ
                      │           │
                      │           └── if you are long (q > 0), r drops below
                      │               the anchor → you SKEW DOWN your bid &
                      │               ask so the world buys from you
                      anchor = microprice  (NOT mid — see §2.4)

   Step 3.  half-spread (AS2008 closed form)

                                          ┌      γ ┐
              δ  =  (γ · σ² · τ  +  (2/γ)·log(1 + ─))  ÷  2
                                          └      k ┘

              γ : inventory aversion       (we set 0.5 to 4.0 in tests)
              σ : short-horizon vol of the anchor, in price units / √sec
              k : Poisson arrival decay     (we set 0.5 to 50 in tests)
              The right-hand log term is the "monopoly rent" the MM can
              extract from a Poisson order-arrival kernel of intensity
              λ(δ) ∝ exp(-k·δ).

   Step 4.  bid_price = round_to_tick(r − δ)
            ask_price = round_to_tick(r + δ)

   Step 5.  size skew (crude; production uses a better function)

              skew = clamp(q / max_inv, [-1, +1])
              bid_size = base · (1 − 0.5·skew)
              ask_size = base · (1 + 0.5·skew)

              long  → smaller bid, bigger ask  (we want to be hit on ask)
              short → bigger  bid, smaller ask (we want to be hit on bid)

   Step 6.  KILL SWITCH — Easley/LdP/O'Hara (2011/2012) prescription
            qualified by Andersen-Bondarenko (2014):

              if (current_vpin >= vpin_kill_threshold) → quote.active = false
              if (|q| >= max_inv)                      → quote.active = false
```

ASCII picture of how `r` and `δ` move with inventory `q`:

```
   Quote skew vs inventory  (γ=2, σ=0.5, τ=1, k=0.5, anchor=mid=$100)

   q  │   r   (reservation)   │   bid     │   ask     │  comment
   ───┼───────────────────────┼───────────┼───────────┼─────────────────────
   −5 │  +2.5 above anchor    │  101.94   │  103.06   │  short → quote up
   −2 │  +1.0 above           │  100.44   │  101.56   │  short → tilt up
    0 │   anchor (=$100.00)   │   99.44   │  100.56   │  symmetric
   +2 │  −1.0 below           │   98.44   │   99.56   │  long → tilt down
   +5 │  −2.5 below anchor    │   96.94   │   98.06   │  long → quote down

   The constant ±0.56 chunk is δ. Skew comes entirely from r.
```

This is **the** intuition: AS2008 doesn't widen one side and tighten the
other — it slides BOTH quotes parallel by `−q·γ·σ²·τ`. Skew is a
**translation**, not a deformation.

---

## 3. The VPIN side channel (POSIX shared memory + seqlock)

VPIN is per-bucket (every several seconds), so it does not belong on the hot
path. We compute it in Python and ship a single `double` into the C++
strategy via shared memory.

### 3.1 The shared block

```
   /dev/shm/vpin_shm  layout (32 bytes):

     offset 0  ┌──────────────────────────────┐
               │ uint64_t  seq                │  even = stable, odd = writing
     offset 8  ├──────────────────────────────┤
               │ uint64_t  ts_ns              │  publish timestamp
     offset 16 ├──────────────────────────────┤
               │ double    vpin               │  ∈ [0, 1]
     offset 24 ├──────────────────────────────┤
               │ uint64_t  bucket_idx         │
     offset 32 └──────────────────────────────┘
```

### 3.2 The seqlock protocol

The producer (Python sidecar) and consumer (C++ strategy) never block each
other:

```
   Producer publish (vpin_sidecar.py::publish):

       seq |= 1                    # mark "writer in progress"
       write(seq, ts, vpin, idx)
       seq  = seq + 2              # back to even = "stable, completed"

   Consumer read (vpin_shmem.hpp::VpinReader::read):

       loop up to 8 times:
           s1 = seq             (acquire)
           if (s1 & 1) continue        ← writer is mid-update, retry
           v  = vpin            (relaxed)
           t  = ts_ns           (relaxed)
           s2 = seq             (acquire)
           if (s1 == s2) return v      ← stable read, done
       return NaN                       ← tearing detected, give up
```

Visualized as a state diagram:

```
                          ┌─ producer ─┐                ┌─ consumer ─┐
                          │            │                │            │
                          ▼            │                │            ▼
   STABLE (seq=2k) ─────► WRITING (seq=2k+1) ─────► STABLE (seq=2k+2)
        ▲                                                    │
        │                                                    │
        └────────────────── reader retries ──────────────────┘
                            (seen odd seq; spin)

   reader sees:
     before write : (s1=2k,   s2=2k)   → stable, returns v_k
     during write : (s1=2k+1, ...)     → odd, retries
     across write : (s1=2k,   s2=2k+2) → mismatch, retries
```

Latency: ~10 ns per read, no syscall, no contention with the producer.

### 3.3 The VPIN computation itself

```
   Trade tape  (ts_ns, price, qty, aggressor=±1)
                        │
                        ▼
                 ┌──────────────────┐
                 │ accumulate qty   │
                 │ until cur_vol    │
                 │ >= bucket_vol    │
                 └────────┬─────────┘
                          │  bucket complete
                          ▼
        ┌───────────────────────────────────────────┐
        │ Mode A — signed (use exchange flag):      │
        │   buy_vol  = Σ qty where aggressor=+1     │
        │   sell_vol = cur_vol − buy_vol            │
        │                                            │
        │ Mode B — BVC (Easley/LdP/O'Hara 2012):    │
        │   z       = (close − prev_close) / σ_ret  │
        │   buy_pct = Φ(z)        (normal CDF)      │
        │   buy_vol = buy_pct · cur_vol             │
        └───────────────────────────────────────────┘
                          │
                          ▼
              imbalance = |buy_vol − sell_vol| / cur_vol     ∈ [0,1]
                          │
                          ▼
              push to rolling window of size N (default 50)
                          │
                          ▼
              VPIN = mean(window)                            ∈ [0,1]
                          │
                          ▼
              seqlock-publish into /dev/shm/vpin_shm
```

Bucket-by-bucket time series (real Binance BTCUSDT 2025-03-01, signed mode):

```
   VPIN
   1.0 ┤
   0.8 ┤                                          ╭──╮
   0.6 ┤                            ╭───╮      ╭──╯  ╰──╮  ← p95 = 0.544
   0.5 ┤             ╭───╮      ╭───╯   ╰───╮ ╱        ╰╮
   0.4 ┤      ╭──╮ ╭─╯   ╰────╮ ╱            ╲╱           ╲       mean = 0.342
   0.3 ┤  ╭──╯  ╰─╯           ╲╱
   0.2 ┤╭─╯
   0.1 ┤╯                                                              min  = 0.069
   0.0 └─────────────────────────────────────────────────────────────►
        bucket 0                                          bucket 509

       The peak coincides with the rally to $86,083 (+2.0% intraday). VPIN
       did exactly what it advertises: spike during sustained one-sided
       flow, decay during balanced flow.
```

The kill switch logic:

```
                     ┌─────────────────────┐
                     │  current_vpin       │
                     └──────────┬──────────┘
                                ▼
                  current_vpin < kill_θ ?
                     │                 │
                  yes (active)        no (toxic)
                     │                 │
                     ▼                 ▼
              quote bid & ask     quote.active = false
                                  (pull all quotes)

   Default kill_θ in main.cpp: 0.40
   Andersen-Bondarenko caveat: VPIN tracks intensity as much as toxicity, so
   in volatile but two-sided regimes you'll get false-positive kills. Tune
   conservatively and pair with OBI / OFI to cross-validate.
```

---

## 4. One full event traced through the system

Suppose Binance publishes a depth-diff at 10:30:42.000123456 EST:
"bid 100.04 size now 700 (was 500)".

```
T+0 ns      WebSocket frame arrives at NIC
T+25 µs     Kernel hands packet to userspace ringbuffer
T+27 µs     boost::beast parses JSON → DepthEvent{ts, Side::Bid, 10004, 700}
T+28 µs     Producer thread: q->try_push(ev)        ◄── 1 cache-line write
T+28 µs     Consumer thread: q->try_pop(ev)         ◄── 1 cache-line read
                                              │
                                              ▼  begin hot path

T+28.000 µs    book.apply(Bid, 10004, 700)
                 std::map::operator[] → 1 red-black-tree insert/update
                 ~64 ns synthetic / 256 ns LOBSTER snapshot rebuild

T+28.064 µs    feat.on_book_update(book, ts):
                 best_bid = (10004, 700)
                 best_ask = (10005, 200)
                 mid          = 100.045
                 microprice   = (10004·200 + 10005·700) / 900 ≈ 10004.78
                 obi          = (700 − 200) / 900 = +0.556
                 spread_ticks = 1
                 OFI: top bid qty grew (was 500 → 700) at SAME price
                      → Δofi = +(700 − 500) = +200; ofi_acc_ += 200
                 spread vol updated via EWMSD (no change here)
                 ~16 ns

T+28.080 µs    vpin_reader->read():
                 seqlock spin: 1 attempt, returns 0.342
                 ~10 ns

T+28.090 µs    quoter.quote(snap, rem=23300, kill=0.40, vpin=0.342):
                 0.342 < 0.40 → quote alive
                 |q|=4 < max_inv=50 → quote alive
                 τ ≈ 1.0
                 r = microprice − q·γ·σ²·τ
                   = 10004.78 − 4·0.5·0.25·1.0
                   = 10004.28
                 δ = (0.5·0.25·1 + (2/0.5)·log(1 + 0.5/1.5)) / 2
                   ≈ 0.65   (in tick units; 1 tick = $0.0001 here)
                 bid_price = round_tick(10003.63)
                 ask_price = round_tick(10004.93)
                 bid_size  = 1 · (1 − 0.5·(4/50))   = 0.96
                 ask_size  = 1 · (1 + 0.5·(4/50))   = 1.04
                 ~8 ns

T+28.098 µs    Quote → outbound SpscRing → router thread
                 (router cancels the prior bid if px changed, replaces, etc.)

Total hot-path latency:  ~98 ns worst-observed for this event chain
                         (excluding feed parsing, which is producer-side)
```

This is what the `1.25 M evt/s` headline from the LOBSTER replay actually
means: 100,000 events processed in ~80 ms wall, with the `book` /
`features` / `quote` decomposition matching the per-event budget above.

---

## 5. Backtest layer — how P&L is actually computed

The C++ pipeline produces *quotes*; the backtester (Python, both
`backtest_as2008.py` and `backtest_lobster.py`) feeds those quotes against a
real trade tape and tracks four P&L components plus drawdown.

### 5.1 The accounting state machine

```
       cash : USD
       inv  : units of base asset (BTC or shares)

       ┌──────────────────────────────────────────────────────────────┐
       │  on each incoming print (price p, qty q, aggressor a):       │
       │                                                              │
       │   1. FILL CHECK  (against quotes that were live BEFORE this  │
       │                   print)                                     │
       │      if a == BUY  and p ≥ standing_ask  and inv > -max_inv:  │
       │          fill_qty = min(quote_size, q, max_inv + inv)        │
       │          fee   = fill_qty · standing_ask · fee_bp · 1e-4     │
       │          rb    = fill_qty · standing_ask · rebate_bp · 1e-4  │
       │          cash += fill_qty · standing_ask − fee + rb          │
       │          inv  −= fill_qty                                    │
       │          gross_edge += fill_qty · (standing_ask − prev_mid)  │
       │                                                              │
       │      elif a == SELL and p ≤ standing_bid and inv < max_inv:  │
       │          (mirror)                                            │
       │                                                              │
       │   2. UPDATE MID                                              │
       │      mid = p                                                 │
       │                                                              │
       │   3. RECOMPUTE NEXT-EVENT QUOTES via AS2008                  │
       │      r = anchor − inv·γ·σ²·τ                                 │
       │      δ = ( γ·σ²·τ + (2/γ)·ln(1 + γ/k) ) / 2                  │
       │      standing_bid = r − δ                                    │
       │      standing_ask = r + δ                                    │
       │                                                              │
       │   4. EQUITY SNAPSHOT                                         │
       │      equity = cash + inv · mid                               │
       │      peak   = max(peak, equity)                              │
       │      drawdown = peak − equity                                │
       └──────────────────────────────────────────────────────────────┘
```

The "previously standing" detail is critical and was a real bug that
showed up during development: if you compute `gross_edge` against the
post-trade mid, you accidentally book the very move that filled you,
making gross look spuriously negative.

### 5.2 The decomposition identity

After the run completes, four components are tallied independently:

```
   net_pnl  =  gross_edge   −   realized_AS   −   fees   +   rebates   +   inv_MTM_at_close
              ───────────       ────────────       ────       ────────       ───────────
              what we           what informed     what          what          end-of-day
              SHOULD have       takers stole      we paid       we earned     unrealized
              made if mid       from us via        the           from being    inventory
              had stayed put    forward drift     venue          maker         valuation
```

For each fill we look 30 seconds forward in the mid series and compute:

```
   target_ts  = fill.ts + as_window        # 30 sec default
   future_mid = mid_list[bisect(ts_list, target_ts)]
   drift      = future_mid − fill.mid_at_fill
   signed_qty = +qty for buy fill, −qty for sell fill
   as_cost   += −signed_qty · drift          # positive ⇒ we got picked off
```

Numerical example (real AAPL LOBSTER, 2012-06-21, one sell fill):

```
   our standing ask = $585.94     (we posted last event)
   prev mid         = $585.50
   incoming buy    @ $585.94, qty 200
   our quote_size   = 100, room to wall = full

   fill_qty  = min(100, 200, full)        = 100
   fee       = 100 · 585.94 · 0.3e-4      = $1.76
   rebate    = 100 · 585.94 · 0.2e-4      = $1.17
   cash     += 100 · 585.94 − 1.76 + 1.17 = +$58,593.41
   inv      -= 100                          → inv = −100
   gross    += 100 · (585.94 − 585.50)    = +$44.00          ← spread captured

   30 sec later:
     case A: mid = $585.94    (drifted to where they hit us)
             drift      = +0.44
             signed_qty = −100
             as_cost   += −(−100) · 0.44 = +$44             ← exactly cancels gross
             net on this fill ≈ −fee + rebate = −$0.59 (Glosten-Milgrom)

     case B: mid = $585.50    (calm market)
             drift      = 0
             as_cost   += 0                                   ← we keep the $44

     case C: mid = $586.50    (mid jumped)
             drift      = +1.00
             as_cost   += +$100                                ← we lost $56 net
```

That is exactly **Glosten-Milgrom (1985) equivalence** measured live: the
half-spread you collect is approximately equal to the half-spread you pay
informed counterparties when the mid drifts the wrong way.

### 5.3 The empirical headline, revisited

When you run this for an hour of AAPL tape:

```
   ┌─────────────────────────────────────────────────────────────────┐
   │ AAPL  queue=ON   8,026 fills                                    │
   ├─────────────────────────────────────────────────────────────────┤
   │   gross_edge      +$16,967    (8,026 × ~$2 half-spread)         │
   │   realized_AS     −$19,894    ◄── BIGGER than gross.            │
   │   fees             −$9,939                                       │
   │   rebates          +$6,626                                       │
   │   ─────────────────────────                                     │
   │   net               −$6,832                                      │
   └─────────────────────────────────────────────────────────────────┘

   Take rebates away  → −$13,458   (rebates ≈ 40% of gross edge)
   Take fees away too → −$3,519    (still negative; AS dominates)
```

This is the cleanest empirical demonstration we have of why naive market-
making **doesn't make money**. The strategy posts a fair price, gets filled,
and the mid drifts the wrong way ~half the time — exactly the size of the
half-spread it captured. Fees drag, rebates partially offset, and the
remainder is the **information advantage** real market makers have:

1. **Latency** — pull stale quotes before they're picked off.
2. **Signal alpha** — read OBI/OFI/microprice/VPIN to skew before the move.
3. **Rebate scale** — Citadel/Virtu earn from rebates × volume, not edge.

### 5.4 Drawdown, Sharpe, bootstrap

Drawdown is computed inline with no list growth:

```
   peak = max(peak, eq_t)
   max_dd = max(max_dd, peak − eq_t)
```

Sharpe (multi-day BTC version):

```
   daily_pnls = [d1, d2, ..., dN]
   μ  = mean(daily_pnls)
   σ  = stdev(daily_pnls)
   Sharpe_annualized = (μ / σ) · √365     # crypto: 365 trading days
                                  · √252  # equities: 252 trading days

   Bootstrap 95% CI:
     for i in 1..10000:
       sample_i = resample(daily_pnls with replacement, size N)
       Sharpe_i = bootstrap statistic
     CI_low  = percentile(2.5, Sharpe_1..10000)
     CI_high = percentile(97.5, Sharpe_1..10000)
```

Honest limit: a single-day Sharpe annualized from per-minute returns is
**noise**. The numbers in §0.3 of the parent README ranging from −91 to +17
are meant to show that the noise floor is huge — not that any of those
configs work.

---

## 6. The four-tier improvement ladder

This is the recipe encoded in `python/backtest_lobster.py` and
`python/multi_day_btc.py` for moving from "naive AS2008 loses money" to
"credible Sharpe with CI."

```
   ┌─ Tier 1: change the SIGN of P&L ────────────────────────────────────┐
   │   ▸ microprice anchor (not mid)         — feature already in code   │
   │   ▸ OBI directional gate                — block bid when OBI < −θ   │
   │   ▸ VPIN kill switch                    — Easley/LdP/O'Hara         │
   │   ▸ Maker-only posting + rebate model   — fee_bp / rebate_bp        │
   │   ▸ Queue-position fill model           — queue_ahead_bid/ask       │
   │   These flip the P&L sign on cooperative tape; AS_cost shrinks      │
   │   because we stop posting into toxic flow.                          │
   └─────────────────────────────────────────────────────────────────────┘

   ┌─ Tier 2: REDUCE VARIANCE ───────────────────────────────────────────┐
   │   ▸ Adaptive σ̂ from rolling realized vol of mid                    │
   │     σ̂ ← std(Δmid_t) / √Δt          recomputed every N events       │
   │   ▸ Dynamic max_inv ∝ 1/σ̂          shrink size in volatile regimes │
   │   ▸ EOD γ taper: γ_eff = γ·(1 + w·s²)  where s = 1−τ                │
   │   ▸ Half-spread floor: δ = max(δ, half_spread_min)                  │
   │   These don't move the mean P&L much; they cut the daily stdev by  │
   │   ~30-50%, which is what determines Sharpe.                         │
   └─────────────────────────────────────────────────────────────────────┘

   ┌─ Tier 3: METHODOLOGY ───────────────────────────────────────────────┐
   │   ▸ Multi-day backtest (≥30 days)       — multi_day_btc.py          │
   │   ▸ Walk-forward parameter selection    — walk_forward_btc.py       │
   │     train on first half → pick γ        ↓                           │
   │     evaluate frozen on second half      → publish OOS Sharpe        │
   │   ▸ Bootstrap 95% CI on Sharpe          — 10,000 resamples          │
   │   ▸ Null benchmarks: always_touch, random_side, buy_and_hold        │
   │   ▸ Regime stress: low/mid/high-vol day buckets                     │
   │   This converts "in-sample point estimate" into a number you can    │
   │   defend.                                                           │
   └─────────────────────────────────────────────────────────────────────┘

   ┌─ Tier 4: INFRASTRUCTURE (only matters if you go live) ──────────────┐
   │   ▸ Real Binance/Coinbase WebSocket consumer (boost::beast)         │
   │   ▸ Order router thread (separate SpscRing, REST/WS submit)         │
   │   ▸ Latency: kernel-bypass / DPDK / PTP / isolcpus / nohz_full      │
   │   ▸ Stoikov microprice table (full Markov form), shipped as         │
   │     constexpr from microprice_offline.py                            │
   │   ▸ L3 / per-order tracking with intrusive-list PriceLevels         │
   └─────────────────────────────────────────────────────────────────────┘
```

Each tier is independently switchable in the backtester via CLI flags
(`--use-microprice on/off`, `--vpin-kill 0.50`, `--adaptive-sigma on`,
`--null-mode buy_and_hold`, …) so you can attribute every basis point of
performance change to the tier responsible.

---

## 7. The minute-bar ML head (`build_minute_features.py` + `ml_minute.py`)

A separate, simpler track. Trade tape → per-minute feature matrix → ridge
and logistic regression on three forecast tasks.

### 7.1 The feature matrix

For each minute bucket `m` we compute, from the trades that arrived in
`[m·60, (m+1)·60)`:

```
   Per-minute observables
   ──────────────────────
   close              last trade price in the minute
   ret_1m             log(close / prev_close)
   rv                 √(mean(intra-minute log-return²))   (Andersen-style RV)
   n_trades           tick count in the minute
   vol                Σ qty
   aggressor_buy_pct  buyer-initiated qty / total qty
   sv_imb             (buy_vol − sell_vol) / total_vol
   mean_trade_size    vol / n_trades
   max_trade_size     max qty in minute
   vpin               running 50-bucket VPIN snapshot at end of minute

   Lag features (avoid leakage; only use past)
   ────────────
   ret_lag1, ret_lag5, ret_lag15
   rv_lag1, rv_lag5
   sv_imb_lag1, sv_imb_lag5

   Targets
   ───────
   y_ret    = ret_1m of NEXT minute
   y_sign   = sign(y_ret)  ∈ {+1, −1}
   y_rv     = rv of NEXT minute
```

### 7.2 The walk-forward split

```
   timeline:  ░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░
              ↑                            ↑
              first 70%                    last 30%
              ──── TRAIN ────              ── TEST ──

   1. Fit standardization (μ, σ) on TRAIN ONLY.
   2. Apply to both → X_tr, X_te.
   3. Ridge / logistic on X_tr.
   4. Score on X_te.
   5. Compare to honest baselines:
        regression: persistence (predict y = last_rv) and zero-prediction
        classification: majority class
```

Why 70/30? The first 70% has enough data to fit μ/σ and the regression;
the last 30% spans regime changes the model didn't see.

### 7.3 What this is and what it isn't

This is **not** a trading model. The hit-rate vs. base-rate gap is small
(see actual numbers when you run `python3 ml_minute.py`), and the ridge
R² for next-minute return is essentially zero — as expected. What it is:

- **A diagnostic for whether the microstructure features (VPIN, sv_imb,
  rv) carry directional information at the minute scale.** Spoiler: they
  carry information about NEXT-minute RV (predictable; HAR-RV result), not
  about NEXT-minute return sign (very weak signal at retail-scale data).
- **A clean, sklearn-free numpy implementation** so you can read every
  formula. Closed-form ridge, gradient-descent logistic, walk-forward
  split — all in 180 lines.
- **A foundation for the foundation-model / DeepLOB direction in §F of the
  parent README's frontier section.** Replace ridge with a CNN/LSTM;
  replace the minute bar with the L2 snapshot tensor; replace 70/30 with
  proper rolling CV.

---

## 8. End-to-end reproducibility map

A unified picture of what you run and what files you should see (paths
relative to the repo root, not this `code/` directory):

```
   STEP                          COMMAND                                   PRODUCES
   ────                          ───────                                   ────────
   1. unit tests                 cd code && make test                      stdout: 100,057 asserts
   2. synthetic CPU bench        ./build/mm --n 50000 --verbose            latency table
   3. NASDAQ AAPL latency        bash data/_full_run.sh                    data/lobster_AAPL/*
                                                                           data/RESULTS.md (A)
   4. real Binance VPIN          python3 code/python/vpin_from_binance.py  data/vpin_btcusdt_*.csv
                                   data/BTCUSDT-aggTrades-2025-03-01.zip
   5. cross-asset VPIN-lite       (in _full_run.sh)                        data/vpin_lite_*.csv
   6. AS2008 backtest sweep      bash data/_backtest_sweep.sh              data/equity_btc_*.csv
                                 bash data/_backtest_wide.sh
   7. LOBSTER backtest           bash data/_lobster_backtest_v3.sh         stdout per symbol
   8. multi-day BTC + bootstrap  python3 code/python/multi_day_btc.py      stdout: Sharpe + CI
                                   data/btc_multi
   9. walk-forward γ selection   python3 code/python/walk_forward_btc.py   stdout: train/test
                                   data/btc_multi                          Sharpe degradation
  10. ML features + ridge        python3 code/python/build_minute_features.py
                                   data/btc_multi
                                 python3 code/python/ml_minute.py
                                   data/btc_minute_features
  11. data integrity check       bash data/_verify_real.sh                 stdout: real-data
                                                                           assertions

   The numbers in §0.3 of the parent README are reproducible from steps 3,
   4, 6, 7. The Tier 3 methodology numbers come from steps 8-9. The ML
   diagnostics come from step 10. Step 11 verifies that no synthetic/fake
   data crept into the pipeline.
```

---

## 9. Failure modes and how to debug them

A non-exhaustive list of the things that have actually broken and how
each one shows up:

```
   Symptom                              Likely cause                       Fix
   ───────                              ────────────                       ───
   `ofi` constant at 0                  on_book_update never sees a        ensure feed handler
                                        depth event with a valid           emits BOTH bid & ask
                                        bid+ask                            before first feature call
   microprice == mid                    Q_bid ≈ Q_ask (true)               not a bug
   microprice == NaN                    Q_bid + Q_ask == 0 (locked book)   features.hpp guards
                                                                           a.price > b.price
   VPIN frozen at 0                     sidecar not running OR shm path    check `ls /dev/shm`
                                        mismatch                           and that --vpin-shm
                                                                           matches
   VPIN reads NaN                       seqlock retry exhausted (writer    rare; under heavy load,
                                        is in tight loop)                  bump retry to 16
   "pool exhausted" assert              Capacity too small for live tape   recompile with bigger
                                                                           PoolAllocator<...,N>
   gross_edge negative                  using POST-trade mid for edge      ensure prev_mid is the
                                        calc                               mid BEFORE the trade
   Sharpe = 0                           daily pnl variance == 0            run more days
   sweep all losses, none profitable    no rebate model in fees            add --rebate-bp 0.2
                                        OR queue model overly aggressive   try --queue-model off
                                                                           to see if queue alone
                                                                           is the bottleneck
   lobster_run book_replace_ns ≈ 1µs    snapshot rebuild instead of        switch to message-level
                                        message diffs                      diffs (msg type 1/2/3/4)
```

---

## 10. What this code is, and what it is not

**Is:**

- A self-contained, header-only, dependency-free C++ market-making
  skeleton that compiles with stock g++-9 on Ubuntu 20.04 and produces
  empirically validated sub-microsecond latency on real NASDAQ tape.
- A working VPIN implementation in both signed-trade and BVC modes,
  on real Binance ticks, with a POSIX-shm bridge into the C++ hot path.
- A serious P&L decomposition framework that produces honest numbers
  (mostly negative — that is the point) and exposes Glosten-Milgrom
  equivalence in real data.

**Is not:**

- A production trading system. There is no real WebSocket consumer, no
  order router, no kernel-bypass, no risk manager, no ops tooling.
- A profitable strategy. Every backtest in this repo is **a sanity check
  on the mechanics**, not an alpha. The decomposition reliably shows
  gross ≈ AS — exactly Glosten-Milgrom — which is the textbook null.
- A complete replication of the cited papers. Stoikov 2018 microprice
  is in first-order form; the full Markov estimator is built offline but
  not shipped as a constexpr table.

---

## 11. Suggested next experiments

Concrete, scoped, ordered by value-per-day-of-work:

1. **Diff-based LOBSTER replay.** Replace `replace_book()` with
   message-level apply (event types 1/2/3/4). Recovers `book_apply_ns ≈ 64`
   on real data, matches synthetic. ~1 day.
2. **Add `boost::beast` Binance depth + trade consumer.** First time you
   run AS2008 on a live (testnet) feed. ~3 days.
3. **Ship the Stoikov microprice table.** Run `microprice_offline.py` over
   ~1 month of BTC L1 history, complete the fixed-point iteration, emit a
   `constexpr` table, drop into `features.hpp`. ~2 days.
4. **One commodity day from Databento.** $5–20. Run `vpin_from_binance.py`
   variant on CME crude or gold ticks. The current commodity VPIN numbers
   are bar-BVC; a tick-VPIN comparison with the BTC reference would be
   the first cross-asset apples-to-apples in this repo. ~0.5 day.
5. **Replace ridge in `ml_minute.py` with DeepLOB.** Pre-trained from
   Briola/Bartolucci/Aste's `LOBFrame` open-source release. First time
   you have a model that can plausibly beat the persistence baseline.
   ~5 days.
6. **Wire VPIN as σ̂ instead of as kill switch.** When VPIN rises, the
   *spread* should widen, not the quotes vanish. This is a softer use of
   the signal and Andersen-Bondarenko-friendly. ~1 day.

The first three together get you a live-trading scaffold; (4) gets you a
non-crypto comparison; (5) gets you to the 2024 ML frontier; (6) is the
single biggest research direction you can take with what you already have.
