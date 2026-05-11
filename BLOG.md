# Why my AS2008 market maker keeps losing money — a §0.3 retrospective

*A short retrospective on the AS2008 backtest table in [§0.3 of the README](README.md), what each
row actually meant, and why "negative net P&L on every config" is the textbook
correct outcome — not a bug.*

---

## TL;DR

I built a working C++ market-making stack — Avellaneda-Stoikov 2008 quoter,
Stoikov 2018 microprice, VPIN sidecar, sub-µs hot path. I ran it on real
NASDAQ AAPL/MSFT/INTC/AMZN/GOOG LOBSTER data and on real Binance BTCUSDT
ticks. I then spent a week tuning every knob.

**Most configurations lose money. The one that doesn't loses on a 1 bp fee.**

That's not a bug. That's Glosten-Milgrom 1985 measured live: every dollar of
half-spread you collect, the market drifts back through your fill the
**other** half of the time and takes it back. **Gross ≈ AS**, every config.

---

## The decomposition that makes it obvious

Real AAPL 2012-06-21, 8,026 fills, queue-position fill model on:

```
gross edge captured   +$16,967     ← what we *should* have made on the spread
realized AS cost      −$19,894     ← what informed traders took back
fees                   −$9,939
rebates                +$6,626
─────────────────────────────────
net                    −$6,832
```

The single-line summary: **AS_cost > gross_edge.** Even with zero fees
and zero rebate, this strategy is structurally break-even before
information costs.

## Why this is *exactly* what Glosten-Milgrom predicts

Two cases when a passive bid gets filled:

| Tick type | What happens | Effect |
|---|---|---|
| Calm | Mid stays put → we keep the half-spread | +δ |
| Toxic | Someone picks us off → mid drifts the wrong way | −δ |

Across many fills, those two cases are roughly equally common.
**Half-spread captured ≈ half-spread paid out.** The 1985 paper proved
this; the rest of the literature is about how to escape it.

There are exactly three ways out:

1. **Latency.** Pull stale quotes before the toxic taker arrives. Tier 4.
2. **Signal alpha.** Predict the move; skew the bid AWAY when toxic flow is
   detected. DeepLOB / OBI / OFI / VPIN-as-signal-not-as-killswitch.
3. **Rebates × volume.** Citadel/Virtu shape — the rebate per fill is
   fixed, so volume scales the only positive line. At ten million shares
   per day this is a real business; at 5,345 shares, it's $3,239 of pocket
   change.

My project has none of these levers in production form. Negative net is
the correct result.

## What I'd change about the §0.3 narrative now

When I wrote §0.3, I framed every losing config as "AS2008 doesn't work."
That's the wrong framing. The right framing is **"AS2008 works exactly as
specified — it's a structurally break-even strategy without an information
edge."** The decomposition table is the value of the project, not the net
P&L.

Concretely, three things I'd reorder:

1. **Lead with the decomposition, not the net.** The net column tells you
   "I lost money." The gross/AS/fees/rebates columns tell you *why* — and
   that's the actually-useful output of a backtest.

2. **Don't apologize for the negative number.** Apologizing for measuring
   Glosten-Milgrom equivalence is like apologizing for measuring the gas
   constant. It's a real number; the apology obscures the lesson.

3. **Frame the config sweep as a noise-floor measurement.** Of the twelve
   AAPL configs, eleven lose. That's the noise floor. The one that wins
   (queue-OFF on INTC, +$190) has max-DD of $139 — within the noise. A
   single-day Sharpe of +6 from per-minute returns is meaningless. Saying
   so up front would have prevented the most common reading mistake.

## What actually moves the number

After the §0.3 results were published, I ran a Tier-1 + Tier-2 sweep
(microprice anchor, Hawkes-fitted arrivals, asymmetric-OBI quoting,
dynamic sizing). Total improvement across 5 LOBSTER stocks:

```
total net P&L    -$3,913 → -$3,264   (+$649, +16.6%)
total AS_cost    reduced by  $1,422  (~14%)
total max DD     reduced by    $512
```

**Of those four levers, only dynamic sizing fired.** The other three need
*active-form quoting* (`bid = anchor − δ` instead of at-the-touch) to
enter the price path. In at-the-touch mode, microprice / Hawkes / asym
can only flip skip/post booleans, which is worth basis points, not
percentages.

So the next-step priority is **active-form AS2008**, not more signals.
A single half-day fix would activate three already-built levers. After
that, DeepLOB (the only path to actual directional alpha).

## Lessons I'd tell my past self

1. **Build the decomposition before the strategy.** I had Net P&L for
   weeks before I split out gross/AS/fees/rebates. Adding the
   decomposition was a 2-hour change that made every prior result
   meaningful for the first time.

2. **Pull-quotes is a binary kill; widen-quotes is a knob.** The
   Easley-LdP-O'Hara 2012 paper does NOT actually prove a unique optimal
   pull threshold — that's a coding shortcut everyone (including me) has
   inherited from the 2011 *Journal of Portfolio Management* version.
   Real MMs widen first, pull only at extremes.

3. **Single-day Sharpe is noise.** I have a five-stock × twelve-config ×
   one-day sweep that I tried to read as if it were a real backtest. It
   isn't. It's a shape-of-the-noise measurement.

4. **The literature's R²s are NOT predictive R²s.** Cont-Kukanov-Stoikov's
   famous "OFI ↔ price-change R² = 0.65" is **in-sample, contemporaneous,
   10-second-aggregated**. The OOS predictive R² at the
   millisecond-quoter horizon is ~0.05. Most published microstructure
   numbers have this gap somewhere; I should have read each one with the
   "what regime does this *actually* hold in?" filter on.

5. **Engineering wins compound; signal wins don't.** The diff-based
   LOBSTER replay (4× faster) and Stoikov constexpr table (martingale
   anchor) survive every future change. The signal-flavor-of-the-week
   gets replaced when the next paper drops.

---

*Code: `github.com/Jy447/VPIN-model`. Reading order: README §0 → §F →
this post. Total project ≈ 1.2k lines C++ + 1.2k lines Python + 25
papers worth of micro-citations.*
