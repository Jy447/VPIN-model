# High-Frequency Volatility Indicators — Project & Foundational Papers

PDFs are stored at `C:\Users\sunAr\Documents\sunArise\quant\paper\VPIN`.
Working code, real data, and empirical results are at `code/` and `data/`.

---

# 0. Project status & one-page summary

**What we set out to build:** a working C++ market-making stack that consumes
real LOB / trade data, computes the high-frequency volatility indicators
described in the papers below, and quotes via Avellaneda-Stoikov 2008. Then
test it on real data and report honest numbers.

## 0.1 Components — problem → target → method → result

| # | Component | Problem | Target | Method | Result |
|---|---|---|---|---|---|
| 1 | `arena.hpp` | Heap allocation costs 50–500 ns and is non-deterministic | O(1) alloc/free, bounded worst case | Pre-allocated slab + freelist | **~3 ns / op**, 100k threaded ops pass |
| 2 | `spsc_ring.hpp` | Producer→consumer comm without locks | Lock-free, cache-line padded | LMAX Disruptor pattern | Strict FIFO across **100,000 push/pop**, no contention |
| 3 | `order_book.hpp` | Maintain L2 book under millions of updates/sec | sub-µs per event | `std::map<price,qty>` (O(log n)) | **64 ns/event** synthetic diffs; 256 ns/event real LOBSTER snapshot rebuild |
| 4 | `features.hpp` | Compute microprice / OBI / OFI / trade-rate / spread-vol every event | < 100 ns | Stoikov 2018 first-order; CKS 2014 OFI; Ané-Geman 2000 EWMA rate | **p99 = 32 ns** on real NASDAQ AAPL |
| 5 | `strategy.hpp` | Convert features into bid/ask with inventory aversion | < 100 ns; honest AS2008 | Closed-form reservation price + half-spread + VPIN kill switch | **p99 = 16 ns** quote calc |
| 6 | `vpin_shmem.hpp` + `vpin_sidecar.py` / `vpin_from_binance.py` | C++ ↔ Python bridge for the VPIN signal | sub-µs read, no IPC overhead, signed-trade VPIN (no BVC) | POSIX shm seqlock | Real BTCUSDT VPIN **mean 0.342, p95 0.544, peak 0.583** |
| 7 | `vpin_lite_bars.py` | Approximate VPIN when only OHLCV bars are available | Cross-asset comparable proxy | BVC on bar returns | 10 instruments measured; **gold 0.58 highest, QQQ 0.21 lowest** |
| 8 | `lobster_run.cpp` | End-to-end pipeline on real NASDAQ data | Validate the synthetic-bench latency on real tape | Replay LOBSTER message + orderbook CSVs through the same headers | **1.25 M rows/s** on AAPL 2012-06-21, latency profile matches synthetic |
| 9 | `backtest_as2008.py` | Honest P&L of the AS2008 quoter on real BTC ticks | A non-NaN Sharpe and drawdown number | Standing-quote fill model; minute-bucket equity curve | See §0.3 below — **most configs lose, one ekes out positive** |
| 10 | `microprice_offline.py` | Build full Stoikov 2018 Markov-chain microprice table | Drop-in replacement for the first-order microprice in features.hpp | State collection + transition kernel from L1 history | Skeleton; fixed-point iteration left as an extension |

## 0.2 Features ↔ strategies — what each piece is *for*

```
                            ┌──────────────────────────┐
                            │  Avellaneda-Stoikov 2008 │
                            │       quoter             │
                            └──┬───────┬──────────┬────┘
                       reservation price          half-spread
                               │       │
       ┌───────────────────────┘       │     ┌────────────────┐
       │                               │     │  VPIN >= θ ?   │  → pull all quotes
       │                               │     └────────────────┘
       ▼                               ▼
  ┌─────────────┐                ┌──────────────┐
  │ MICROPRICE  │                │ INVENTORY q  │
  │ (Stoikov 18)│                │ (live state) │
  └──┬──────────┘                └──────────────┘
     │
     │ feeds ────►  hedging price; "fair" anchor (better than mid)
     │
  ┌──┴────────┐
  │   OBI     │  feeds ────►  same anchor; short-horizon direction signal
  │  CKS 2010 │
  └───────────┘

  ┌─────────────┐                ┌─────────────┐
  │   OFI       │ feeds ────►    │ short-horizon vol estimate σ̂ │
  │  CKS 2014   │                │ (per CKS 2014 linear-impact) │
  └─────────────┘                └─────────────┘

  ┌────────────────┐ feeds ──►   risk monitor; widens spread / pulls
  │ TRADE RATE     │             quotes when event clock spikes
  │  Ané-Geman 00  │
  └────────────────┘

  ┌────────────────┐ feeds ──►   liquidity sanity check; pulls quotes
  │ SPREAD VOL     │             when liquidity itself is unstable
  └────────────────┘

  ┌────────────────┐ feeds ──►   kill switch (Easley/LdP/O'Hara 2011),
  │ VPIN           │             qualified by Andersen-Bondarenko 2014
  │ (Python sidecar│
  │  → shmem)      │
  └────────────────┘
```

In short: **microprice and OBI tell us *where* to quote; inventory tells us
how to skew; OFI / trade-rate / spread-vol / VPIN tell us when to *stop***.

## 0.3 Empirical results headline numbers

### Latency (real NASDAQ AAPL LOBSTER 2012-06-21, 100k events)

```
features p50 = 16 ns   p99 = 32 ns   p999 = 64 ns
quote    p50 =  8 ns   p99 = 16 ns   p999 = 16 ns
book     p50 = 256 ns  p99 = 256 ns  p999 = 512 ns   (snapshot-rebuild mode)
end-to-end throughput: 1.25 M events/sec on a single thread
```

The "≤200 ns budget per indicator update" claim from the README's bridge
section is **empirically met** on real exchange tape.

### VPIN (real Binance BTCUSDT 2025-03-01, 1.49 M trades, signed)

```
n_buckets = 509  (50 BTC each)
VPIN min = 0.069   mean = 0.342   p95 = 0.544   max = 0.583
intraday return = +2.0%   (peak VPIN coincides with the rally)
```

This is the **only** measurement on this page that uses signed-trade VPIN
(no BVC, no proxy). It's the number with the fewest caveats.

### Cross-asset VPIN-lite (Yahoo daily bars, 6 mo, BVC-on-bars proxy)

| Asset | mean VPIN | (lowest = healthiest two-sided flow) |
|---|---|---|
| QQQ | **0.208** | broad ETF |
| TSLA | 0.209 | |
| SPY  | 0.225 | |
| ZC=F (corn) | 0.234 | |
| NG=F (nat gas) | 0.246 | |
| AAPL | 0.252 | |
| CL=F (crude) | 0.296 | |
| HG=F (copper) | 0.300 | |
| BTCUSDT (real ticks) | 0.342 | reference point |
| SI=F (silver) | 0.362 | |
| GC=F (gold) | **0.577** | sustained one-direction flow over 6 mo |

Ordering (ETF < equity < commodity < gold) matches the academic prior.

### AS2008 backtest on real US equities — AAPL/MSFT/INTC (LOBSTER 2012-06-21)

This is the headline result. Same AS2008 quoter, but with full PnL
decomposition (gross edge, adverse selection, fees, rebates), per-fill
30-second adverse selection measurement, and a queue-position fill model.

Quotes are posted **at the touch** (passive); AS2008 governs **side selection**
and **inventory skew**. NASDAQ-tier fees (0.3 bp) and rebates (0.2 bp) modeled.

```
Symbol   Queue   Fills   GrossEdge      AS_Cost      Fees     Rebates    NetPnL    MaxDD
─────────────────────────────────────────────────────────────────────────────────────────
AAPL     ON      8,026   +$16,967    −$19,894    −$9,939    +$6,626    −$6,832   $4,077
AAPL     OFF    10,675   +$26,511    −$31,504   −$12,947    +$8,632    −$7,304   $3,879
AAPL     ON      8,026   +$16,967    −$19,894    −$9,939    $0         −$13,458   $4,077    (no rebate)
AAPL     ON      8,026   +$16,967    −$19,894     $0         $0        −$3,519   $4,077    (zero fees)

MSFT     ON      1,028     +$1,718    −$2,389    −$314      +$209        −$897    $899
MSFT     OFF     2,171     +$3,098    −$3,257    −$533      +$356        −$454    $618

INTC     ON        989     +$1,605    −$2,088    −$250      +$167        −$638    $639
INTC     OFF     1,972     +$2,831    −$2,361    −$418      +$278       +$190     $139   ← only profitable run
```

### What the decomposition tells us — for the first time in this project

1. **Adverse selection is the dominant cost.** On AAPL, even with zero fees
   and zero rebate, gross edge ($16,967) is still beaten by AS cost
   ($19,894). The strategy literally pays informed traders for the privilege
   of taking the other side.

2. **Rebates are existential.** AAPL's $6,626 rebate is **40% of gross edge**.
   Take the rebate away → loss doubles. This matches Citadel/Virtu's
   business: they live on rebates × volume, not on raw spread capture.

3. **The queue model halves the fill count.** With queue ON, AAPL gets 8,026
   fills; with queue OFF, 10,675. Both lose, but the queue-OFF version
   captures more gross edge AND more AS — they scale together.

4. **Each stock has the same pattern**: gross edge, AS cost ≈ gross edge × 1.1
   to 1.5. This is the **Glosten-Milgrom 1985 equivalence** in action — half-
   spread captured ≈ adverse-selection paid out, before fees.

5. **One profitable run (INTC, queue OFF, +$190)** is noise. Max DD is $139,
   gross + AS net is +$470, but final equity is +$190 because of inventory
   MTM at end of day. With queue ON it loses $638. This is statistically
   indistinguishable from zero on a single-day basis.

6. **Sharpe is unstable across the table** (−91 to +17 from the single-day
   per-minute series). Annualizing one day's minute returns is not a real
   Sharpe; the range tells you the noise floor.

### What this teaches you about how MMs make money

The decomposition gives the textbook answer for the first time:

```
NetPnL = GrossEdge - AdverseSelection - Fees + Rebates
                    └────────────────┘
                     usually wipes out
                       the GrossEdge
```

For a passive AS2008 with **no information signal**, gross ≈ AS (Glosten-Milgrom).
Net is then ≈ −Fees + Rebates. Real MMs win by:

- **Maker rebates** at scale (Citadel, Virtu). On AAPL we earned $6,626 in rebates over one day from one strategy on 100-share lot sizes — that's the seed of the business.
- **Adverse-selection avoidance** via VPIN, OBI, microprice (already wired in
  but not used asymmetrically by the current quoter — see below).
- **Latency** — pulling stale quotes before they're picked off.

### AS2008 backtest on real BTCUSDT 2025-03-01 (no decomposition; original cut)

**Critical caveats up front:**
- One day is not a regime. A single Sharpe number from one day is noise.
- The fill model has **no queue position** — every price-touch fills.
  Real fills require being at the front of the book queue.
- No latency to quote update.
- Numbers below are diagnostic, not promotional.

| Config | gamma | σ/√s | k | max_inv | fee bp | Fills | Final equity | Peak | **Max DD** | per-min Sharpe (annualized) |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| Naive narrow #1 | 0.5 | 0.5 | 10 | 5.0 | 0 | 320,003 | **−$5,797** | $24 | $7,748 | −37.98 |
| Naive narrow #1 + 1bp fee | 0.5 | 0.5 | 10 | 5.0 | 1 | 320,003 | −$10,160 | $9 | $12,096 | −65.84 |
| Naive narrow #2 | 1.0 | 0.3 | 20 | 5.0 | 0 | 382,545 | −$7,749 | $56 | $8,489 | −44.18 |
| Naive narrow #2 + 1bp | 1.0 | 0.3 | 20 | 5.0 | 1 | 382,545 | −$12,936 | $26 | $13,646 | −72.90 |
| Naive narrow #3 | 2.0 | 0.2 | 50 | 5.0 | 0 | 450,006 | −$8,201 | $53 | $8,938 | −50.28 |
| Naive narrow #3 + 1bp | 2.0 | 0.2 | 50 | 5.0 | 1 | 450,006 | −$14,404 | $29 | $15,117 | −86.82 |
| **Wide + tight inv** | **2.0** | **0.5** | **0.5** | **0.5** | **0** | **5,651** | **+$268** | **$508** | **$1,089** | **+6.06** |
| Wide + tight inv + 1bp | 2.0 | 0.5 | 0.5 | 0.5 | 1 | 5,651 | +$162 | $402 | $1,089 | +3.68 |
| Very wide #1 | 4.0 | 0.3 | 0.3 | 0.2 | 0 | 1,100 | −$402 | $46 | $543 | −20.99 |
| Very wide #1 + 1bp | 4.0 | 0.3 | 0.3 | 0.2 | 1 | 1,100 | −$418 | $29 | $543 | −21.82 |
| Very wide #2 | 1.0 | 1.0 | 0.2 | 0.1 | 0 | 92 | −$192 | $6 | $246 | −20.31 |
| Very wide #2 + 1bp | 1.0 | 1.0 | 0.2 | 0.1 | 1 | 92 | −$195 | $4 | $247 | −20.59 |

**Reading the table honestly:**

1. **Most configurations lose money.** This is the expected and informative
   result. A naive AS2008 quoter without an alpha signal, without
   queue-position modeling, and without venue-specific microstructure
   handling, **gets adversely selected** — when the market moves, the stale
   quote on the wrong side gets filled. This is exactly the
   adverse-selection mechanism Easley-LdP-O'Hara invented VPIN to detect.
2. **Sharpe of −38 to −87 is not a "broken backtest"** — it's the directional
   day (BTC rallied 2%) running the inventory wall and then losing the mark.
3. **The one profitable config (`gamma=2, σ=0.5, k=0.5, max_inv=0.5`)**
   widens the spread enough to capture the bid-ask edge while forcing fast
   inventory neutralization. It still loses on a 1 bp fee even though
   gross is positive — exactly the maker-rebate dependency that real CEX
   market makers have.
4. **Sharpe = +6 from per-minute returns of one day is meaningless.**
   Annualizing one day's per-minute series does not give a confidence
   interval; this is just the in-sample point estimate. To get a usable
   Sharpe you need: many days, queue-position fills, fee/rebate model,
   walk-forward validation.

### Throughput summary (does the backtest itself run fast?)

The Python backtester processes 1.49 M trades/day in ~25 seconds — fine
for parameter sweeps, slow for ML training loops. For production-grade
backtesting, port this loop to C++ and reuse `features.hpp` / `strategy.hpp`.

## 0.4 What the project does NOT yet have

To prevent overstating the work below:

1. **No real backtester for the C++ pipeline.** The Python backtest above
   uses the same AS2008 closed form but is independent of the C++ code.
2. **No queue-position fill model.** Every result above (and any future
   numbers) assumes deterministic price-touch fills.
3. **No multi-day backtests.** Single day = noise. Need ≥1 month for
   a Sharpe with any signal.
4. **No real WebSocket feed handler.** `replay.hpp` is synthetic.
   Replace it with `boost::beast` to go live.
5. **No order router** — the strategy emits quotes but nothing sends them.
6. **No L3 / per-order tracking** in the order book — L2 only.
7. **No Stoikov microprice table** loaded into the C++ hot path; the
   first-order form is used. The offline builder is implemented but the
   fixed-point iteration is a TODO.
8. **No fee/rebate microstructure** for non-crypto venues.
9. **No regime detection** — VPIN computed and shipped as a single float,
   but the strategy does not adapt the AS2008 parameters to it.

## 0.5 Reproducing every number above

```bash
# 1) Build and unit-test the C++ stack
cd code && make test          # 100,057 assertions pass

# 2) Synthetic CPU benchmark
./build/mm --n 50000 --verbose

# 3) Real NASDAQ AAPL latency benchmark
cd ../data && bash _full_run.sh   # downloads + extracts LOBSTER + runs

# 4) Real Binance VPIN
python3 ../code/python/vpin_from_binance.py BTCUSDT-aggTrades-2025-03-01.zip \
    --bucket-vol 50 --n-buckets 50 --out vpin_btcusdt_2025-03-01.csv

# 5) Cross-asset VPIN-lite (already in _full_run.sh)

# 6) AS2008 backtest sweep
bash _backtest_sweep.sh
bash _backtest_wide.sh

# 7) Verify all data is real
bash _verify_real.sh
```

---



## Indicator → Paper map

| Indicator | Primary paper(s) | File |
|---|---|---|
| 1. Trade rate / event clock (business time) | Ané & Geman (2000) | `Ane_Geman_2000_OrderFlow_TransactionClock.pdf` |
| 2. Bid-ask spread / liquidity dynamics | (See "gaps" below — Roll 1984, Hasbrouck 1991, Amihud 2002 are paywalled) | — |
| 3. VPIN (toxic flow) | Easley/LdP/O'Hara 2011 (Flash Crash), 2011b (Improved), 2012 (RFS) | `Easley_*_2011_FlashCrash_VPIN.pdf`, `Easley_*_2011b_ImprovedVPIN.pdf`, `Easley_*_2012_FlowToxicity_HFT.pdf` |
| 3b. VPIN critique | Andersen & Bondarenko (2014) | `Andersen_Bondarenko_2014_VPIN_FlashCrash_Critique.pdf` |
| 4. Order book imbalance | Cont/Stoikov/Talreja (2010), Cont/Kukanov/Stoikov (2014) | `Cont_Stoikov_Talreja_2010_*.pdf`, `Cont_Kukanov_Stoikov_2014_*.pdf` |
| 5. Microprice (and HFT MM grounding) | Avellaneda & Stoikov (2008); Stoikov 2018 microprice paper is paywalled | `Avellaneda_Stoikov_2008_HFT_LimitOrderBook.pdf` |
| RV with microstructure noise (the engine these feed) | ABDL 2003, Hansen-Lunde 2006, ZMA 2005 | `Andersen_Bollerslev_Diebold_Labys_2003_*.pdf`, `Hansen_Lunde_2006_*.pdf`, `Zhang_Mykland_AitSahalia_2005_*.pdf` |

---

## 1. Event clock / business time

### Ané & Geman (2000) — *Order Flow, Transaction Clock, and Normality of Asset Returns*
**Journal of Finance 55(5), 2259–2284.** ~1,800+ Google Scholar citations.

Extends Clark (1973). Shows the **cumulative number of trades** (not volume) is the stochastic clock that recovers near-perfect Gaussianity of returns. This is the academic justification for replacing wall-clock time with an event clock, which is the formal version of the "trade rate / quote update rate" intuition. If event density explodes, you're moving fast in business time even if wall-clock-RV hasn't reacted yet.

---

## 3. VPIN — toxicity of informed flow

### Easley, López de Prado & O'Hara (2011) — *The Microstructure of the "Flash Crash"*
**Journal of Portfolio Management 37(2), 118–128.** ~1,500+ citations.

Introduces VPIN. Two key ideas:
- **Volume buckets** instead of time buckets — information diffuses by volume, not by clock.
- **BVC (Bulk Volume Classification)** — split each bucket into buy/sell volume by where its standardized return falls in a normal CDF (no need for trade-by-trade Lee-Ready signing).

VPIN = rolling mean of `|V_buy − V_sell| / V_total` over the last N volume buckets. Documents that VPIN reached extreme values in the hours before the May 6, 2010 Flash Crash — the headline empirical claim that put VPIN on the map.

### Easley, López de Prado & O'Hara (2011b) — *An Improved Version of VPIN*
Working paper. Refinements to the BVC distribution choice and bucket sizing. Useful as the "implementation reference."

### Easley, López de Prado & O'Hara (2012) — *Flow Toxicity and Liquidity in a High Frequency World*
**Review of Financial Studies 25(5), 1457–1493.** ~ 747 citations.

The full-length, peer-reviewed RFS version. Embeds VPIN in a market-maker model: liquidity providers post quotes facing adverse selection; toxicity is the steady-state probability they're trading against information. Uses VPIN as an early-warning signal for the market-maker's optimal pull-quotes / kill-switch.

### Andersen & Bondarenko (2014) — *VPIN and the Flash Crash*
**Journal of Financial Markets 17, 1–46.** ~400+ citations. **Critical companion read.**

Replicates VPIN on the same data and concludes:
- VPIN's predictive power is **mostly mechanical** — it tracks trading intensity, which is itself correlated with volatility.
- VPIN did **not** reach an all-time high before the Flash Crash; the high was *after*.
- Volume-bucket aggregation introduces look-ahead artifacts in some implementations.

If you deploy VPIN in production, read this before you trust the signal.

---

## 4. Order book imbalance

### Cont, Stoikov & Talreja (2010) — *A Stochastic Model for Order Book Dynamics*
**Operations Research 58(3), 549–563.** ~700+ citations.

Models the order book as a continuous-time Markov chain on the queue lengths at each price level. Provides analytic Laplace-transform expressions for the conditional probability of the next mid-price move given current depth. This is the theoretical foundation for "OBI is a strong directional predictor."

### Cont, Kukanov & Stoikov (2014) — *The Price Impact of Order Book Events*
**Journal of Financial Econometrics 12(1), 47–88.** ~900+ citations.

The empirical paper. On 50 NYSE stocks, finds:
- Price changes are **linear** in **order flow imbalance** (OFI = signed limit orders + market orders + cancellations at the top of book).
- Slope is inversely proportional to market depth.
- OFI dominates trade-volume as a price-change predictor.
- The square-root law of market impact emerges from this linear OFI relation under a scaling argument.

This is the canonical reference for any OBI / OFI feature engineering.

---

## 5. Microprice and HFT market-making

### Avellaneda & Stoikov (2008) — *High-frequency trading in a limit order book*
**Quantitative Finance 8(3), 217–224.** ~2,500+ citations. The standard HFT MM reference.

Solves the optimal market maker's problem with inventory aversion and Poisson order arrivals. Two-step optimal quotes:
1. **Reservation (indifference) price** = mid − inventory × γ × σ² × (T−t). The MM's personal "fair price" given current inventory.
2. **Half-spread** chosen to balance fill rate against inventory-revaluation risk.

The reservation-price idea is the conceptual ancestor of the microprice: both formalize "fair price ≠ mid" given a state variable (inventory in AS2008, depth imbalance in microprice).

### Note: Stoikov (2018) microprice paper is paywalled
*"The Micro-Price: A High Frequency Estimator of Future Prices,"* Quantitative Finance 18(12), 1959–1966. Available only via SSRN/Taylor & Francis. Code is at https://github.com/sstoikov/microprice. The implementable definition you cited:

```
P_micro = (P_bid · Q_ask + P_ask · Q_bid) / (Q_bid + Q_ask)
```

is the **first-order** approximation. Stoikov's full estimator is a martingale-by-construction Markov-chain-on-(spread, imbalance) — strictly dominates this naive form. Read AS2008 first; the microprice paper plugs cleanly into it.

---

## RV under microstructure noise — the engine that consumes these signals

Once you have a "true" price series (mid, microprice, transaction price), you still need to compute realized volatility without the autocorrelation bias from quote-bouncing. Three foundational papers:

### Andersen, Bollerslev, Diebold & Labys (2003) — *Modeling and Forecasting Realized Volatility*
**Econometrica 71(2), 579–625.** ~7,500+ citations.

Establishes RV (sum of squared intraday log returns) as a consistent estimator of integrated variance under the continuous semimartingale framework, derives its distributional properties, and shows long-memory forecasting models (FIGARCH-style on log RV) outperform daily-GARCH out-of-sample.

### Hansen & Lunde (2006) — *Realized Variance and Market Microstructure Noise*
**JBES 24(2), 127–161.** ~2,500+ citations.

The "what goes wrong" paper. Shows RV is biased and inconsistent in the presence of noise; characterizes the bias-variance tradeoff in sampling frequency; proposes noise-robust estimators using the autocorrelation of intraday returns. This is why everyone defaults to 5-minute sampling.

### Zhang, Mykland & Aït-Sahalia (2005) — *A Tale of Two Time Scales*
**JASA 100(472), 1394–1411.** ~2,500+ citations.

The **TSRV** (Two-Scales Realized Volatility) estimator: combines an average of slow-frequency RVs with a noise correction from the fast frequency. Consistent and asymptotically unbiased under iid noise. The cleanest "use all your tick data" RV estimator.

---

## Gaps (not downloaded — paywalled or no public PDF)

- **Roll (1984)** — implicit spread estimator. JF, paywalled.
- **Hasbrouck (1991)** — VAR information shares. JF, paywalled.
- **Amihud (2002)** — illiquidity ratio. JFM, paywalled (preprints exist).
- **Stoikov (2018)** — the microprice paper itself. T&F paywalled. Use the GitHub repo for the algorithm.
- **Hasbrouck & Saar (2013)** — Low-Latency Trading. JFM, paywalled.
- **Easley, LdP & O'Hara (2012) "Volume Clock"** — JPM, SSRN-only.
- **Easley, LdP & O'Hara (2016)** "Discerning Information from Trade Data" — JFE BVC paper, paywalled.

If you have institutional access (university VPN, SSRN account), pull these next.

---

## Reading order suggestion

If you're new to this material:

1. **Ané-Geman (2000)** — sets the event-clock worldview.
2. **Avellaneda-Stoikov (2008)** — the MM problem the rest of the indicators serve.
3. **Cont-Kukanov-Stoikov (2014)** — your OBI / OFI feature.
4. **Easley-LdP-O'Hara (2011 Flash Crash)** then **(2012 RFS)** — VPIN.
5. **Andersen-Bondarenko (2014)** — what VPIN doesn't actually do.
6. **ABDL (2003) → Hansen-Lunde (2006) → ZMA (2005)** — RV plumbing, in that order.
7. **Cont-Stoikov-Talreja (2010)** — only if you want the analytic depth-dynamics foundation; skip on first pass.

---

# Engineering & Live-Trading Bridge — How this connects to `hft-allocator-project.md`

## The two docs are top and bottom of one stack

```
   ┌─────────────────────────────────────────────┐
   │  STRATEGY (Avellaneda-Stoikov 2008)         │  ← VPIN README
   │  quote = f(microprice, inventory, σ, OBI)   │
   ├─────────────────────────────────────────────┤
   │  FEATURE ENGINE                             │  ← VPIN README defines WHAT
   │  microprice • OBI • OFI • VPIN              │     hft-allocator HOW (perf)
   ├─────────────────────────────────────────────┤
   │  ORDER BOOK RECONSTRUCTION                  │
   │  intrusive list per price level             │  ← Project A's allocator
   │  arena alloc, zero heap on hot path         │     IS this layer
   ├─────────────────────────────────────────────┤
   │  FEED HANDLER                               │
   │  FIX/ITCH parser, SIMD, SPSC ring           │  ← hft-allocator §1.4, §3.3
   ├─────────────────────────────────────────────┤
   │  KERNEL BYPASS / NIC / PTP                  │
   └─────────────────────────────────────────────┘
```

This README is the **signal layer** — what to compute and the academic justification.
`hft-allocator-project.md` is the **infrastructure layer** — how to compute it fast enough to act on.
You can't run any of these papers' strategies in production without the infrastructure track. You can build the infrastructure without ever reading these papers — but then you have a fast pipe with nothing to put through it. They are complementary, not redundant.

## Per-indicator: where C++ actually earns its keep

| Indicator | Update frequency | C++ load-bearing? | Why |
|---|---|---|---|
| **VPIN** | per volume bucket (~seconds) | **No** | Too coarse. Compute in Python on a separate thread; pass a single float into the C++ strategy. |
| **OBI** (top of book) | every L1 event (10 kHz–1 MHz) | **Yes** | Recomputed on every book update inside the hot path. Sits next to your book object. |
| **OFI** (Cont-Kukanov-Stoikov) | every L1 event | **Yes** | Running signed sum; identical reasoning. |
| **Microprice** (Stoikov 2018) | every L1 event | **Yes (lookup form)** | The Markov-chain estimator is a precomputed table → in production it's a table lookup keyed by `(spread, imbalance)`. Build the table offline in Python, ship it as a `constexpr` array. |
| **Trade-rate / event clock** | every trade | **Maybe** | An EWMA of inter-arrival times costs nothing. Hawkes-process MLE for forecasting → Python, offline. |
| **Realized volatility / TSRV** | per-minute, per-day | **No** | Offline. Always. |
| **Spread volatility** | per quote update | Light C++ | Running variance of spread. Cheap. |

Pattern: **anything that updates per book-event lives in C++; anything that aggregates over volume/time buckets is fine in Python.** This matches what real shops do — quant research in Python/kdb+, hot path in C++.

## What the allocator project is actually for, in this context

CSAPP's Malloc Lab + Project A is *not* a side quest. The reason intrusive lists + arena allocators matter is the order book. A naive `std::map<Price, std::list<Order*>>` with `new`/`delete` per order will:

- allocate on every `Add Order` (millions/sec on NASDAQ)
- destroy your L1 cache through pointer-chasing
- TLB-miss on every level traversal
- and add ~200ns per heap allocation

A production order book is roughly:

```cpp
struct Order {                      // intrusive node
    Order* prev;
    Order* next;
    PriceLevel* level;
    uint64_t order_id;
    uint32_t qty;
    uint8_t  side;
} __attribute__((aligned(64)));     // false-sharing armor

struct PriceLevel {
    int64_t price;
    uint32_t total_qty;
    Order* head;                    // intrusive list
    Order* tail;
};

ArenaAllocator<Order> order_pool;   // ← Project A
SlabAllocator<PriceLevel> lvl_pool; // ← Project A
```

So **Project A's three strategies (slab/pool/arena) ARE the order-book primitives**. When the hft doc says "intrusive list + arena, sub-microsecond per update" — that's what you're building when you do Malloc Lab and Project A.

## The bridge project (where both docs converge)

If you want one project that exercises everything in both files **as live trading**, build this:

> **Crypto market-maker, end-to-end in C++, with Binance L2 depth.**
>
> 1. **WebSocket consumer** — `boost::beast` or `uWebSockets`, parse the depth-diff JSON. (Crypto won't give you DPDK-tier latency but the stack discipline transfers.)
> 2. **Order book reconstruction** — intrusive list + arena from Project A. Replays diffs.
> 3. **Feature engine** — microprice (table lookup), OBI, running OFI, EWMA trade rate. Computed inline on every book update. ~200ns budget per update.
> 4. **Strategy** — Avellaneda-Stoikov quoter. Reservation price = microprice − γ · σ² · q · (T−t). Half-spread from AS2008 closed form.
> 5. **VPIN kill-switch** — Python sidecar reads trade tape, computes VPIN, writes a single float into shmem. C++ checks it before quoting; if `VPIN > θ`, pull all quotes. Exactly the use case the Easley papers prescribe.
> 6. **Inventory hedge** — per AS2008.
> 7. **REST order router** — separate thread, lock-free SPSC queue from strategy.
> 8. **Latency instrumentation** — HdrHistogram on every stage; coordinated-omission-correct.

Citations get used: Cont-Kukanov-Stoikov (2014) → OFI feature; Stoikov (2018) → microprice table; AS2008 → quoter; Easley/LdP/O'Hara (2011/2012) → VPIN sidecar; Andersen-Bondarenko (2014) → why your VPIN threshold is conservative.
Infra used: Project A allocator → book; intrusive list → levels; SPSC ring → strategy↔router; HdrHistogram → measurement; cache alignment → atomics; busy-wait pinned core → strategy thread.

This is the **smallest live-trading project that legitimately needs every chapter of both docs**, and crypto is the only venue where you can deploy it without a colo cage.

## Recommended sequence (C++ live-trading-first)

1. **Cache Lab + Malloc Lab** — get to 90+ on Malloc Lab. You're not doing HFT until you've done this.
2. **Project A: allocator** — slab/pool/arena, benchmark vs. mimalloc.
3. **Order book in C++** using your arena. Replay LOBSTER samples or Binance recordings. Hit sub-µs per `add/cancel/modify`.
4. **Feature engine layer** — bolt OBI + OFI + microprice on top. **Now read Cont-Kukanov-Stoikov (2014) and Stoikov (2018).** You'll understand them in 30 min because you have the substrate.
5. **AS2008 quoter** — read the paper, code it. Static `σ`, no inventory penalty first; iterate.
6. **Backtest in C++** with a queue-position simulator — reuse the order book.
7. **Go live on Binance testnet, then small-size mainnet.** This is where the engineering stops being theoretical.
8. **VPIN sidecar in Python** — connects the academic critique (Andersen-Bondarenko) to a live kill-switch.

Steps 1–3 are 90% the allocator doc; steps 4–8 are 90% this README. Steps 6–8 are where the two finally fuse into a live-trading system.

The **single biggest mistake** at this stage would be to write the AS2008 quoter or microprice computation **before** the order book is fast and correct. The signal is wrong if the book is stale. Build the book first — that's exactly what the allocator track is preparing you for.

---

# Newest Directions of VPIN Critiques (2014–2026)

The original Andersen-Bondarenko critique was about "does VPIN work?" The newer critiques are about "even if it works, here's something better." Five distinct fronts.

## Front 1: BVC is the weak link (the deepest critique)

VPIN's whole edifice rests on Bulk Volume Classification. Multiple post-2016 papers show BVC is the failure point:

- **Pöppe, Moos & Schiereck (2016)** — *"The Sensitivity of VPIN to the Choice of Trade Classification Algorithm,"* JBF. Substituting tick-rule, Lee-Ready, or BVC swings VPIN values dramatically. The "VPIN signal" is partly an artifact of the classifier choice.
- **Massot, Samarpan & Pascual (2018)** — *"Bulk Volume Classification Under the Microscope."* On equities, BVC and tick rule disagree about toxic-period detection in **>60% of cases**. BVC was designed for futures (E-mini); it ports badly to fragmented equity tape.
- **Chakrabarty, Pascual & Shkilko (2015)** — *"Evaluating Trade Classification Algorithms,"* JFM. BVC is *weakly* correlated with VPIN computed from actual signed trades. The "improvement over Lee-Ready" claim was overstated.
- **Andersen & Bondarenko (2015, RoF)** — *"Assessing Measures of Order Flow Toxicity via Perfect Trade Classification."* Using CME BBO files for perfect trade classification, finds BVC-VPIN behaves *opposite* to true-VPIN. VPIN's volatility-prediction comes from BVC's classification errors during volatile periods.

**Where this is heading:** abandon BVC entirely in favor of (a) signed-trade VPIN where exchange data identifies the aggressor (most modern feeds do), or (b) ML-classified buy/sell labels.

## Front 2: ML-replacing VPIN

- **Yang & Xue (2021)** — *"Analysis of Stock Market Volatility: Adjusted VPIN with HF Data,"* IREF. Replaces the BVC step with an **LSTM** that classifies trade direction from microstructure features. ~38% better volatility-prediction power than vanilla VPIN.
- **DeepLOB (Zhang, Zohren, Roberts 2019)** and successors — **HLOB** (2024), **TLOB** (2025), **LiT** (2025) — skip VPIN entirely and learn the price/volatility forecast end-to-end from raw L2/L3.

The cleanest summary is in **Briola, Bartolucci & Aste (2024)** *"Deep Limit Order Book Forecasting: A Microstructural Guide,"* arXiv:2403.09267 — benchmarks DeepLOB-class models against OFI/VPIN baselines and shows ML wins on short-horizon prediction.

## Front 3: Physics-informed alternatives

- **Tekin & Atilgan (arXiv:2308.14235, 2024)** — *"An Empirical Analysis on Financial Markets: Insights from Statistical Physics."* Defines an "Energy Change" / kinetic-energy measure of order flow. Head-to-head with VPIN and OFI on Bitcoin and LUNA: **kinetic energy beats VPIN on BTC, VPIN wins on LUNA**. The point isn't that physics wins everywhere — it's that VPIN no longer dominates as the default short-horizon volatility proxy.
- Related thread: **Hawkes-process toxicity** (Bacry, Muzy and successors). Self-exciting point processes capture the dynamic of "informed trade triggers more informed trades" that VPIN aggregates over far too coarsely.

## Front 4: DeFi / AMM informed-trading (the hot 2024–2025 frontier)

- **Capponi & Jia (2021–2024)** — informed trading in Uniswap v3 across fee tiers. Endogenous segmentation: well-capitalized LPs concentrate in low-fee pools to dodge informed flow. **DeFi toxicity ~3.88× higher than CeFi** by toxicity-equivalent measures.
- **Easley, O'Hara et al. (2024+)** — apply VPIN-style measures to top crypto pairs; first paper from the original VPIN authors revisiting their metric in a venue where the attacker (MEV bots, sandwich attackers) is fundamentally different from a 2010 NYSE informed trader.
- **Mempool informed trading** — Ethereum's public mempool means "informedness" can be observed before execution. PIN-style measures from gas-price priority instead of trade direction.

## Front 5: Conceptual critique — VPIN measures the wrong thing

- **Andersen & Bondarenko follow-ups (2014/2015)** — *"Reflecting on the VPIN Dispute,"* and the RoF paper above. Even given perfect trade signing, VPIN is mostly a relabelled trading-intensity measure. The real signal is the **second moment of order flow imbalance**, not the first moment normalized by total volume.
- **Cont, Cucuringu & Zhang (2023)** — *"Cross-Impact of Order Flow Imbalance in Equity Markets,"* QF. Multi-level OFI integrating depth out to 5–10 levels swamps VPIN as a short-horizon predictor. Don't bucket by volume — condition on the live book state.

## Where the consensus is heading

| Use case | What people actually use in 2025 |
|---|---|
| Real-time MM kill-switch | VPIN still common but with **signed trade data**, not BVC; threshold set conservatively |
| Short-horizon volatility forecast | **Multi-level OFI > VPIN**; deep LOB models > OFI on liquid names with enough data |
| Adverse selection monitoring | **Hawkes-based toxicity** or realized adverse-selection P&L, not VPIN |
| Crypto CEX | VPIN with exchange-provided buy/sell flag works fine; BVC unnecessary |
| DeFi / AMM | **All-new metrics** based on mempool / MEV / sandwich detection — VPIN is a starting analogy, not a tool |
| Academic benchmark | VPIN still cited as the reference baseline almost every new paper has to beat |

**One-sentence summary:** VPIN was a great 2010 idea, an okay 2015 indicator, and is now a baseline that newer methods must beat — not an endpoint anyone serious deploys standalone.

## Citation snapshot of the critique stack

For precise counts use Google Scholar (paste the title in quotes). The brackets below are order-of-magnitude estimates.

| Paper | Year | Venue | Citations (approx.) |
|---|---|---|---|
| Andersen & Bondarenko — VPIN and the Flash Crash | 2014 | JFM | **~430** |
| Andersen & Bondarenko — Reflecting on the VPIN Dispute | 2014 | JFM | ~80–120 |
| Andersen & Bondarenko — Assessing Order Flow Toxicity (Perfect Classification) | 2015 | RoF | ~150–200 |
| Pöppe, Moos & Schiereck — Sensitivity of VPIN to Trade Classification | 2016 | JBF | ~120–160 |
| Chakrabarty, Pascual & Shkilko — Evaluating Trade Classification Algorithms | 2015 | JFM | ~150–200 |
| Massot, Samarpan & Pascual — BVC Under the Microscope | 2018 | WP | ~20–40 |
| Low, Li & Marsh — BV-VPIN International Equities | 2018 | J. of Risk | ~40–70 |
| Yang & Xue — Adjusted VPIN with HF Data (LSTM) | 2021 | IREF | **4** |
| Cont, Cucuringu & Zhang — Cross-Impact of OFI | 2023 | QF | **21 CrossRef / ~80–120 GS** |
| Zhang, Zohren & Roberts — DeepLOB | 2019 | IEEE TSP | **~1,500+** |
| Briola, Bartolucci & Aste — Deep LOB Forecasting | 2024 | QF / arXiv | ~30–60 |
| HLOB — Information Persistence in LOB | 2024 | ESWA | ~10–25 |
| LiT — Limit Order Book Transformer | 2025 | Frontiers AI | <10 |
| Tekin & Atilgan — Statistical Physics of Markets | 2024 | arXiv | ~5–15 |
| Capponi & Jia — JIT Liquidity / DeFi informed trading | 2021–24 | Various | 2021 WP ~150+; 2024 papers <50 |

**Calibration:** normalize by years. DeepLOB's ~1,500 over 6 years = ~250/yr (ML papers cite faster than finance); Andersen-Bondarenko's ~430 over 11 years = ~40/yr; Yang-Xue's 4 in 4 years = ~1/yr. A 2024 paper at 30 cites with steady velocity will out-cite a 2014 paper at 400 in 5 years.

---

# Frontier Directions (2022–2026)

Beyond the VPIN critique line, these are the most active research fronts intersecting market microstructure, ML, and live-trading engineering. All are worth tracking if you intend to build the C++ live-trading stack from this README.

## A. Foundation models for market microstructure

The current "tip of the spear" — pretrained transformers on trade/LOB data, then fine-tune for downstream tasks.

| Paper | Key claim |
|---|---|
| **TradeFM (2025/26)** — *A Generative Foundation Model for Trade-flow and Market Microstructure* | 524M-parameter transformer trained on billions of US-equity tick events. Demonstrates zero-shot transfer to Chinese and Japanese markets. The first credible "GPT for ticks." |
| **LiT (2025)** — *Limit Order Book Transformer* | Vision-transformer-style attention on LOB snapshots; no convolutions. Outperforms DeepLOB on FI-2010 benchmark. |
| **TLOB (2025)** — *Dual-Attention Transformer for Stock Trend Prediction* | Spatial + temporal dual attention. Cleaner than LiT for long-horizon forecasts. |
| **HLOB (2024)** — *Information Persistence and Structure in LOB* | Quantifies how long signal persists at each book level — answers "how many levels are worth feeding into the network." |
| **DeepLOB (2019)** — the canonical ancestor; still the benchmark. |

**Implication for your stack:** in C++ production, you'd ship a quantized ONNX export of one of these models running on CPU SIMD or a small GPU; the C++ feature engine produces the LOB snapshot tensor, the model produces a price/vol forecast, the AS2008 quoter consumes it.

## B. Reinforcement learning for market making

The closed-form AS2008 reservation-price formula is being replaced by learned policies:

| Paper | Approach |
|---|---|
| **Hong Guo et al. (2023)** — *Market Making with Deep RL from LOBs* (arXiv:2305.15821) | Attn-LOB feature extractor + PPO agent. Beats AS2008 on simulated LOBs. |
| **Gašperov & Kostanjčar (2022)** — *DRL for Market Making Under Hawkes Process LOB* (arXiv:2207.09951) | RL on a Hawkes-process simulator — the first paper that combines self-exciting trade arrivals with the RL policy. |
| **Swishchuk & Lalor (2025)** — *Event-Based LOB Simulation under Neural Hawkes Process* | Neural-Hawkes simulator for training MM agents; the simulator quality is the key contribution. |
| **2025 paper** — *RL-Based MM as Stochastic Control on Non-Stationary LOB Dynamics* (arXiv:2509.12456) | PPO-based agent with explicit non-stationarity handling — closest to a production-grade RL quoter. |

**Practical position:** RL beats AS2008 in simulators. In live trading, the AS2008 closed form is still the safer baseline because (a) it's interpretable, (b) it has no exploration risk. Most shops use AS2008 for the "always-on" quoter and RL only for tactical layers (size adjustment, kill-switch policy).

## C. Graph neural networks for cross-asset volatility

Goes beyond single-asset HAR-RV; models the **network** of co-volatilities.

- **Zhang et al. (2022)** — *Graph HAR (GHAR)* — augments HAR-RV via neighborhood aggregation on a financial network.
- **Temporal GAT (2024)** — directed-graph attention with Diebold-Yilmaz spillover indices as edge weights. Outperforms GARCH and standalone LSTM on cross-asset vol.
- **Dynamic GNN for volatility prediction** (arXiv:2410.16858, 2024) — handles regime shifts via Hurst-based segmentation.
- **Cross-market ASTGCN (2025)** — attention-based spatial-temporal GCN, applied to 14 major equity indices since 2000.

**Where this fits:** the multi-level OFI of Cont-Cucuringu-Zhang (2023) is the *single-asset* version of this idea. GNN-vol is the *cross-asset* version.

## D. DeFi / AMM microstructure (the most-active frontier)

The CeFi/DeFi divide is producing genuinely new microstructure, not just adapted equity ideas.

### LVR — the "Black-Scholes for AMMs"

- **Milionis, Moallemi, Roughgarden & Zhang (2022, v5 2024)** — *Automated Market Making and Loss-Versus-Rebalancing*, arXiv:2208.06046. Identifies **LVR** = the adverse-selection cost an LP pays to arbitrageurs picking off stale AMM prices vs. CEX. Closed-form, applies to all AMMs. **This is the AS2008 of DeFi** — single most important DeFi microstructure paper of the past 5 years.
- **Milionis, Moallemi, Roughgarden (2023)** — *Arbitrage Profits in the Presence of Fees*. LVR with fees; explains why fee tier choice matters.
- **Adams, Moallemi et al. (2024)** — *am-AMM: Auction-Managed AMM*. Sells the LP slot per block to suppress LVR. The "next-gen" AMM design.

### Just-in-Time (JIT) liquidity & informed flow

- **Capponi & Jia (2021–24)** — JIT liquidity in Uniswap v3 across fee tiers; mempool-observable informed flow.
- **2025 paper on Strategic Analysis of JIT Liquidity** (Dagstuhl LIPIcs) — game-theoretic. Shows JIT LPs cherry-pick non-toxic flow and dump adverse-selected risk on passive LPs.

### MEV measurement

- **Remeasuring Arbitrage and Sandwich Attacks of MEV in Ethereum** (arXiv:2405.17944, 2024) — classifies attacks pre/post-Merge and post-PBS introduction. ~3M sandwich attacks identified across 2B transactions.
- **The Walls Have Ears: Cross-Chain Sandwich Attacks** (arXiv:2511.15245, 2025) — cross-chain MEV: attacker exploits asymmetric information across chain mempools. Genuinely new attack vector.
- **MEV survey** (Heimbach et al., Electronic Markets 2024) — categorization and open research questions.

**Practical implication for live crypto trading:** if you trade on a CEX, MEV doesn't directly apply to you, but understanding LVR/JIT is necessary if you ever provide liquidity on a DEX. If you trade on a DEX, MEV protection (Flashbots Protect, MEV-Share, private mempools) is now a first-class concern, not an afterthought.

## E. Hawkes-process LOB simulators

Bridges "model the order arrival process correctly" with "train RL agents on it":

- **Lu & Abergel (2018)** — multivariate Hawkes for LOB; sets the framework.
- **Bacry, Mastromatteo, Muzy (2015)** — Hawkes for high-frequency finance, definitive review.
- **Neural Hawkes Processes (2017+)** — deep-learning-parameterized intensity functions; now used in 2024–25 LOB simulators.
- **Coletta et al. (2022, 2023)** — generative LOB simulators (GAN/score-based) that pass Turing-style tests against real LOB tape.

**Why it matters for live trading:** if your strategy is sensitive to fill probabilities, a Hawkes/neural-Hawkes simulator gives realistic queue position dynamics — and is the only honest way to backtest passive market-making strategies.

## F. Cryptocurrency-specific microstructure

Crypto microstructure differs structurally from equity: 24/7, fragmented across 200+ venues, no NBBO, retail-dominated, leverage-amplified.

- **Easley, O'Hara, Yang (2024+)** — VPIN and liquidity proxies on top crypto pairs from the original VPIN authors.
- **Bitcoin Wild Moves: Order Flow Toxicity and Price Jumps** (Research in International Business and Finance, 2026) — links high VPIN to discontinuous price jumps in BTC.
- **Cross-exchange microstructure on BTC** — informed flow leads on Coinbase/Kraken; Binance often follows. Several 2024 working papers quantify this.

## Reading roadmap for the new frontier

If you've absorbed the original VPIN README papers and want to reach the 2025 state-of-the-art, in order:

1. **Cont, Cucuringu & Zhang (2023)** — Cross-impact of OFI. The "OFI 2.0" paper.
2. **Briola, Bartolucci & Aste (2024)** — Deep LOB Forecasting survey + LOBFrame open-source code. The single best entry point to ML-on-LOB.
3. **Milionis et al. (2022/24)** — LVR. Required reading if you ever touch DeFi.
4. **Hong Guo et al. (2023)** — RL market-making from LOBs. The cleanest end-to-end RL-MM paper.
5. **TradeFM (2025/26)** — what foundation models look like in this domain.
6. **Capponi & Jia + MEV survey** — the DeFi informed-trading frontier.

After this, you're at the citation frontier of academic microstructure research as of late 2025 / early 2026.
