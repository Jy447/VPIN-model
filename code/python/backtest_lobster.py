"""
AS2008 backtest on real US equity LOBSTER data with:
  1. Queue-position fill model (fills require queue_ahead to clear)
  2. Per-fill adverse-selection measurement (forward-mid drift)
  3. PnL decomposition into:
        gross_edge_captured  =  sum_fills( signed_qty * (fill_px - mid_at_fill) )
        realized_AS_cost     =  sum_fills( signed_qty * (mid_after_window - mid_at_fill) )
        fee_cost             =  sum_fills( |fill_notional| * fee_rate )
        net_pnl              =  cash + inv * mid_last
                              ≈ gross_edge - realized_AS - fees + rebates

LOBSTER format
--------------
message file:  time_sec, event_type, order_id, size, price_x10000, direction
  event_type 1 submit, 2 cancel-partial, 3 delete, 4 exec-visible, 5 exec-hidden
  direction  1 = order is on BUY side, -1 = order is on SELL side.
             For an execution (4/5):
               direction = 1  =>  BUY-side limit was hit  =>  aggressor was a SELLER
               direction = -1 =>  SELL-side limit was hit =>  aggressor was a BUYER

orderbook file (10 levels): ask1_px, ask1_sz, bid1_px, bid1_sz, ask2_px, ... (40 cols)

Usage
-----
python3 backtest_lobster.py \\
    --msg ../../data/lobster_AAPL/AAPL_..._message_10.csv \\
    --book ../../data/lobster_AAPL/AAPL_..._orderbook_10.csv \\
    --gamma 2.0 --sigma 0.5 --k 0.5 --max-inv 50 --size 100 \\
    --fee-bp 0.3 --rebate-bp 0.2 --as-window-sec 30 \\
    --queue-model on
"""
from __future__ import annotations

import argparse
import bisect
import csv
import math
import statistics
from collections import deque
from dataclasses import dataclass, field
from pathlib import Path


@dataclass
class Params:
    gamma: float = 2.0
    sigma: float = 0.5
    k: float = 0.5
    horizon_sec: float = 23400.0
    max_inv: float = 50.0
    quote_size: float = 100.0
    fee_bp: float = 0.3
    rebate_bp: float = 0.2
    queue_model: bool = True
    as_window_sec: float = 30.0
    # Tier 1 improvements
    use_microprice: bool = True
    obi_threshold: float = 0.30
    vpin_kill: float = 1.0
    vpin_bucket_shares: float = 30000.0
    vpin_window: int = 50
    # Tier 2 variance reduction
    adaptive_sigma: bool = False         # OFI-based σ̂ from rolling mid-change variance
    sigma_window_events: int = 200
    dynamic_max_inv: bool = False        # max_inv ∝ 1/σ
    eod_taper_weight: float = 0.0        # 0 = AS2008 unmodified; >0 = γ grows toward close
    # Null-strategy modes for benchmarks
    null_mode: str = "off"               # off | always_touch | random_side | buy_and_hold
    # Stoikov 2018 microprice — load fixed-point table (None = first-order form)
    stoikov_table_json: "Path | None" = None
    # Hawkes process for arrivals — JSON from hawkes_arrivals.py.  When loaded,
    # half-spread δ is scaled by (λ_t / μ)^hawkes_widen_exp at quote time.
    hawkes_fit_json: "Path | None" = None
    hawkes_widen_exp: float = 0.5
    # Asymmetric per-side quoting: δ_bid = δ·(1 + asym·max(-OBI,0)),
    #                              δ_ask = δ·(1 + asym·max(+OBI,0))
    # 0 disables (symmetric AS2008).  0.5 widens the side OBI is leaning into.
    asym_obi_weight: float = 0.0
    # Queue-aware dynamic sizing.  Multiplies quote_size:
    #     factor = (1 - dyn_size_weight·(σ̂/σ_ref - 1)) clamped [0.25, 2]
    # AND scales further when behind the queue.  0 disables.
    dyn_size_weight: float = 0.0


@dataclass
class Fill:
    ts_sec: float
    side: str           # "buy" or "sell"
    qty: float
    fill_px: float
    mid_at_fill: float


def iter_lobster(msg_path: Path, book_path: Path, levels: int = 10):
    """Yields (ts_sec, evt_type, size, px, direction, top_of_book_dict)."""
    cols = levels * 4
    with msg_path.open() as mf, book_path.open() as bf:
        for ml, bl in zip(mf, bf):
            mp = ml.rstrip().split(",")
            if len(mp) < 6:
                continue
            try:
                t = float(mp[0])
                evt = int(mp[1])
                size = int(mp[3])
                px = int(mp[4]) / 10000.0
                d = int(mp[5])
            except ValueError:
                continue
            bp = bl.rstrip().split(",")
            if len(bp) < cols:
                continue
            try:
                ask_px = int(bp[0]) / 10000.0
                ask_sz = int(bp[1])
                bid_px = int(bp[2]) / 10000.0
                bid_sz = int(bp[3])
            except ValueError:
                continue
            yield t, evt, size, px, d, bid_px, bid_sz, ask_px, ask_sz


def load_stoikov_table(path: "Path | None"):
    """Returns a callable (spread_ticks, bid_q, ask_q) -> mid adjustment in
    price units (NOT ticks).  None if no table provided."""
    if path is None:
        return None
    import json as _json
    blob = _json.loads(Path(path).read_text())
    M = blob["M"]                                # {"sp,im": value} in dollars
    n_sp = int(blob["spread_states"])
    n_im = int(blob["imbalance_buckets"])
    flat = [0.0] * (n_sp * n_im)
    for k, v in M.items():
        sp, im = (int(x) for x in k.split(","))
        flat[sp * n_im + im] = float(v)

    def lookup(spread_ticks: float, bid_q: float, ask_q: float) -> float:
        sp = max(0, min(n_sp - 1, int(round(spread_ticks)) - 1))
        total = bid_q + ask_q
        if total <= 0:
            im = n_im // 2
        else:
            im = min(n_im - 1, int((bid_q / total) * n_im))
        return flat[sp * n_im + im]
    return lookup


def load_hawkes_fit(path: "Path | None"):
    """Returns (μ, α, β) or None."""
    if path is None:
        return None
    import json as _json
    blob = _json.loads(Path(path).read_text())
    return float(blob["mu"]), float(blob["alpha"]), float(blob["beta"])


def run(msg_path: Path, book_path: Path, p: Params):
    stoikov = load_stoikov_table(p.stoikov_table_json)
    hawkes = load_hawkes_fit(p.hawkes_fit_json)
    hawkes_R = 0.0          # recursive intensity sum  Σ exp(−β·(t−t_i))
    hawkes_last_t = None
    hawkes_lambda = None    # current intensity (lazy)
    hawkes_widen_log_sum = 0.0
    hawkes_widen_count = 0
    cash = 0.0
    inv = 0.0
    standing_bid = None
    standing_ask = None
    standing_active = False
    standing_post_bid = False
    standing_post_ask = False
    last_quoted_bid_px = None
    last_quoted_ask_px = None
    queue_ahead_bid = 0.0
    queue_ahead_ask = 0.0

    fills: list[Fill] = []
    ts_list: list[float] = []
    mid_list: list[float] = []

    n_quoted = 0
    n_pulled = 0
    n_buy_fills = 0
    n_sell_fills = 0
    n_obi_block_bid = 0
    n_obi_block_ask = 0
    n_vpin_kill = 0
    t0 = None
    mid_open = None
    mid_last = None

    # VPIN state (computed inline from trade events)
    vpin_window = deque(maxlen=p.vpin_window)
    vpin_cur_buy = 0.0
    vpin_cur_sell = 0.0
    vpin_cur_total = 0.0
    current_vpin = 0.0

    # Tier-2 adaptive σ from rolling mid history.
    mid_history = deque(maxlen=p.sigma_window_events)
    ts_history  = deque(maxlen=p.sigma_window_events)
    sigma_dynamic = p.sigma

    # Random-side null (deterministic seed for reproducibility).
    import random
    null_rng = random.Random(0xDEADBEEF)
    bh_anchor_set = False
    bh_anchor_px = 0.0

    for t_sec, evt, size, px, d, bid_px, bid_sz, ask_px, ask_sz in iter_lobster(msg_path, book_path):
        if t0 is None:
            t0 = t_sec
        if ask_px <= bid_px:
            continue
        mid = 0.5 * (bid_px + ask_px)
        if mid_open is None:
            mid_open = mid
        mid_last = mid

        ts_list.append(t_sec)
        mid_list.append(mid)

        # ---- Compute features used by the IMPROVED quoter ----
        total_top = bid_sz + ask_sz
        obi = ((bid_sz - ask_sz) / total_top) if total_top > 0 else 0.0
        if stoikov is not None:
            spread_ticks_now = round((ask_px - bid_px) * 100)   # dollars × 100 = cents = ticks
            microprice = mid + stoikov(spread_ticks_now, bid_sz, ask_sz)
        else:
            microprice = ((bid_px * ask_sz + ask_px * bid_sz) / total_top) if total_top > 0 else mid

        # ---- Hawkes intensity update on each visible execution ----
        if hawkes is not None and evt in (4, 5):
            mu_h, alpha_h, beta_h = hawkes
            if hawkes_last_t is None:
                hawkes_R = 0.0
            else:
                hawkes_R = math.exp(-beta_h * (t_sec - hawkes_last_t)) * (1.0 + hawkes_R)
            hawkes_lambda = mu_h + alpha_h * hawkes_R
            hawkes_last_t = t_sec

        # ---- 1) Fill check on trade events using PREVIOUSLY standing quotes ----
        if evt in (4, 5):
            aggressor_buy = (d == -1)
            # Update inline VPIN state.
            if aggressor_buy:
                vpin_cur_buy += size
            else:
                vpin_cur_sell += size
            vpin_cur_total += size
            if vpin_cur_total >= p.vpin_bucket_shares:
                imb = abs(vpin_cur_buy - vpin_cur_sell) / vpin_cur_total
                vpin_window.append(imb)
                current_vpin = sum(vpin_window) / len(vpin_window)
                vpin_cur_buy = 0.0
                vpin_cur_sell = 0.0
                vpin_cur_total = 0.0
            fee_rate = p.fee_bp * 1e-4
            rebate_rate = p.rebate_bp * 1e-4

            if standing_active and standing_bid is not None and standing_ask is not None:
                # Decrement queue ahead based on prints at our level.
                if p.queue_model:
                    if last_quoted_bid_px is not None and abs(px - last_quoted_bid_px) < 1e-9 and not aggressor_buy:
                        queue_ahead_bid -= size
                    if last_quoted_ask_px is not None and abs(px - last_quoted_ask_px) < 1e-9 and aggressor_buy:
                        queue_ahead_ask -= size

                # Dynamic sizing factor — applies three multiplicative scalings:
                #   vol     : 1/σ̂      (smaller in volatile regimes)
                #   hawkes  : 1/(λ/μ)^x (smaller during arrival-rate clusters)
                #   queue   : 1−queue_ahead/q_ref  (smaller when shoved back)
                # All combined into bid_factor / ask_factor, then blended with
                # the unit baseline by dyn_size_weight ∈ [0,1].
                if p.dyn_size_weight > 0.0:
                    sigma_ref = max(p.sigma, 1e-6)
                    vol_factor = sigma_ref / max(sigma_dynamic if p.adaptive_sigma else sigma_ref, 1e-6)
                    vol_factor = min(2.0, max(0.25, vol_factor))
                    if hawkes is not None and hawkes_lambda is not None:
                        mu_h = hawkes[0]
                        ratio = max(1e-6, hawkes_lambda / max(mu_h, 1e-9))
                        hawkes_factor = ratio ** (-p.hawkes_widen_exp)   # >1 cluster ⇒ <1
                        hawkes_factor = min(2.0, max(0.25, hawkes_factor))
                    else:
                        hawkes_factor = 1.0
                    q_ref = max(1.0, p.quote_size * 100.0)   # 100× quote size as ref depth
                    qf_bid = max(0.25, 1.0 - max(queue_ahead_bid, 0.0) / q_ref)
                    qf_ask = max(0.25, 1.0 - max(queue_ahead_ask, 0.0) / q_ref)
                    raw_bid = vol_factor * hawkes_factor * qf_bid
                    raw_ask = vol_factor * hawkes_factor * qf_ask
                    bid_factor = 1.0 + p.dyn_size_weight * (raw_bid - 1.0)
                    ask_factor = 1.0 + p.dyn_size_weight * (raw_ask - 1.0)
                else:
                    bid_factor = ask_factor = 1.0

                if aggressor_buy and px >= standing_ask and inv > -p.max_inv and standing_post_ask:
                    can_fill = (not p.queue_model) or queue_ahead_ask <= 0
                    if can_fill:
                        fill_qty = min(p.quote_size * ask_factor, size, p.max_inv + inv)
                        if fill_qty > 0:
                            mid_at = mid
                            fee = fill_qty * standing_ask * fee_rate
                            rebate = fill_qty * standing_ask * rebate_rate
                            cash += fill_qty * standing_ask - fee + rebate
                            inv -= fill_qty
                            fills.append(Fill(t_sec, "sell", fill_qty, standing_ask, mid_at))
                            n_sell_fills += 1
                elif (not aggressor_buy) and px <= standing_bid and inv < p.max_inv and standing_post_bid:
                    can_fill = (not p.queue_model) or queue_ahead_bid <= 0
                    if can_fill:
                        fill_qty = min(p.quote_size * bid_factor, size, p.max_inv - inv)
                        if fill_qty > 0:
                            mid_at = mid
                            fee = fill_qty * standing_bid * fee_rate
                            rebate = fill_qty * standing_bid * rebate_rate
                            cash -= fill_qty * standing_bid + fee - rebate
                            inv += fill_qty
                            fills.append(Fill(t_sec, "buy", fill_qty, standing_bid, mid_at))
                            n_buy_fills += 1

        # ---- 2) Recompute quotes that will stand until the NEXT event ----
        rem = max(0.0, p.horizon_sec - (t_sec - t0))
        tau = rem / p.horizon_sec
        sig2 = p.sigma * p.sigma

        # ---- Tier 2: adaptive σ from rolling realized vol of mid ----
        mid_history.append(mid)
        ts_history.append(t_sec)
        if p.adaptive_sigma and len(mid_history) >= 20:
            diffs = [mid_history[i] - mid_history[i-1] for i in range(1, len(mid_history))]
            ev_std = statistics.stdev(diffs) if len(diffs) > 1 else 0.0
            dt_avg = (ts_history[-1] - ts_history[0]) / max(len(ts_history) - 1, 1)
            sigma_dynamic = ev_std / max(math.sqrt(max(dt_avg, 1e-6)), 1e-9)
            if sigma_dynamic <= 0:
                sigma_dynamic = p.sigma
        sigma_use = sigma_dynamic if p.adaptive_sigma else p.sigma
        sig2 = sigma_use * sigma_use

        # Tier 2: dynamic max_inv ∝ 1/σ.
        if p.dynamic_max_inv:
            ref_sigma = max(p.sigma, 1e-6)
            inv_cap = p.max_inv * (ref_sigma / max(sigma_use, 1e-6))
            inv_cap = min(max(inv_cap, 0.05 * p.max_inv), 4.0 * p.max_inv)
        else:
            inv_cap = p.max_inv

        # Tier 2: EOD γ taper — gamma grows quadratically toward session close.
        session_progress = 1.0 - tau
        gamma_eff = p.gamma * (1.0 + p.eod_taper_weight * session_progress * session_progress)

        # AS2008 reservation price.
        anchor = microprice if p.use_microprice else mid
        r = anchor - inv * gamma_eff * sig2 * tau

        # AS2008 half-spread (closed form).  Used by Hawkes scaling and
        # asymmetric form below.  At-the-touch posting (the default) ignores
        # the price computed here and posts at bid_px / ask_px; the spread is
        # only used to feed the queue model and per-side widen for the
        # active-form variant.
        delta = 0.5 * (gamma_eff * sig2 * tau
                       + (2.0 / max(p.gamma, 1e-9)) * math.log(1.0 + p.gamma / p.k))

        # Hawkes widen: when current intensity λ_t exceeds baseline μ, widen δ.
        # A 4× cluster at hawkes_widen_exp=0.5 gives 2× spread.
        if hawkes is not None and hawkes_lambda is not None:
            mu_h = hawkes[0]
            ratio = max(1e-6, hawkes_lambda / max(mu_h, 1e-9))
            widen = ratio ** p.hawkes_widen_exp
            delta *= widen
            hawkes_widen_log_sum += math.log(widen)
            hawkes_widen_count += 1

        # Asymmetric per-side: widen the side OBI is leaning into.
        # OBI > 0 → bid stack heavy → ask is the side we'll get picked off on.
        d_bid = delta * (1.0 + p.asym_obi_weight * max(-obi, 0.0))
        d_ask = delta * (1.0 + p.asym_obi_weight * max(+obi, 0.0))

        # Buy-and-hold null: handled at end-of-run via mid_open/mid_last; here we just don't quote.
        bid = bid_px
        ask = ask_px

        side_long  = (inv >  0.5 * inv_cap)
        side_short = (inv < -0.5 * inv_cap)

        mispriced_up   = (r > ask_px)
        mispriced_down = (r < bid_px)

        if p.null_mode in ("always_touch",):
            obi_block_bid = obi_block_ask = False
            vpin_kill = False
        elif p.null_mode in ("random_side",):
            obi_block_bid = obi_block_ask = False
            vpin_kill = False
        else:
            obi_block_bid = (obi < -p.obi_threshold)
            obi_block_ask = (obi >  p.obi_threshold)
            vpin_kill = (current_vpin >= p.vpin_kill)
        if obi_block_bid: n_obi_block_bid += 1
        if obi_block_ask: n_obi_block_ask += 1
        if vpin_kill: n_vpin_kill += 1

        if p.null_mode == "buy_and_hold":
            post_bid = post_ask = False
        elif p.null_mode == "always_touch":
            post_bid = (inv <  inv_cap)
            post_ask = (inv > -inv_cap)
        elif p.null_mode == "random_side":
            choice = null_rng.random() < 0.5
            post_bid = choice and (inv <  inv_cap)
            post_ask = (not choice) and (inv > -inv_cap)
        else:
            post_bid = ((inv <  inv_cap) and not side_long  and not mispriced_down
                        and not obi_block_bid and not vpin_kill)
            post_ask = ((inv > -inv_cap) and not side_short and not mispriced_up
                        and not obi_block_ask and not vpin_kill)
        active = post_bid or post_ask
        if active:
            n_quoted += 1
        else:
            n_pulled += 1

        # Reset queue position when our price level changes.
        if p.queue_model:
            if active and (last_quoted_bid_px is None or abs(bid - last_quoted_bid_px) > 1e-9):
                # New bid level — go to back of queue (use book size at our level).
                queue_ahead_bid = bid_sz if abs(bid - bid_px) < 1e-9 else 0.0
            if active and (last_quoted_ask_px is None or abs(ask - last_quoted_ask_px) > 1e-9):
                queue_ahead_ask = ask_sz if abs(ask - ask_px) < 1e-9 else 0.0

        standing_bid = bid
        standing_ask = ask
        standing_active = active
        standing_post_bid = post_bid
        standing_post_ask = post_ask
        last_quoted_bid_px = bid
        last_quoted_ask_px = ask

    if mid_last is None:
        raise SystemExit("no usable rows")

    # ---- 3) Adverse-selection: forward-mid drift after each fill ----
    gross_edge = 0.0
    realized_as = 0.0
    fee_total = 0.0
    rebate_total = 0.0

    for f in fills:
        # signed_qty: +qty for a buy fill, -qty for a sell fill.
        signed_qty = +f.qty if f.side == "buy" else -f.qty
        # Edge captured at the moment of fill (our price relative to mid).
        if f.side == "buy":
            gross_edge += f.qty * (f.mid_at_fill - f.fill_px)
        else:
            gross_edge += f.qty * (f.fill_px - f.mid_at_fill)
        # Adverse selection: mid drift over horizon × signed_qty
        target_ts = f.ts_sec + p.as_window_sec
        idx = bisect.bisect_left(ts_list, target_ts)
        if idx >= len(mid_list):
            future_mid = mid_list[-1]
        else:
            future_mid = mid_list[idx]
        drift = future_mid - f.mid_at_fill
        # If we are LONG (signed_qty > 0) and mid drops (drift < 0), we lose => AS cost = -signed_qty*drift > 0 if drift<0 but signed +.
        # General formulation: realized AS cost on this fill = -signed_qty * drift (positive = adverse).
        as_cost = -signed_qty * drift
        realized_as += as_cost
        # Fees and rebates for reporting.
        fee_total += f.qty * f.fill_px * p.fee_bp * 1e-4
        rebate_total += f.qty * f.fill_px * p.rebate_bp * 1e-4

    final_eq = cash + inv * mid_last

    # Buy-and-hold null override: simulate buying max_inv at the open, holding to close.
    if p.null_mode == "buy_and_hold":
        held = p.max_inv
        bh_pnl = held * (mid_last - mid_open)
        cash = -held * mid_open
        inv = held
        final_eq = bh_pnl
        fills = []  # PnL decomposition becomes 0 except inventory MTM

    # Per-minute equity for Sharpe-ish.
    minute_pnl = {}
    for ts, mid in zip(ts_list, mid_list):
        # We can't reconstruct equity history without storing it; approximate using fills.
        pass
    # Build equity trajectory over fills.
    eq_curve = [(ts_list[0], 0.0)]
    cash_t = 0.0; inv_t = 0.0
    fi = 0
    for ts, mid in zip(ts_list, mid_list):
        while fi < len(fills) and fills[fi].ts_sec <= ts:
            f = fills[fi]
            if f.side == "buy":
                cash_t -= f.qty * f.fill_px
                inv_t += f.qty
            else:
                cash_t += f.qty * f.fill_px
                inv_t -= f.qty
            fi += 1
        eq_curve.append((ts, cash_t + inv_t * mid))

    # Convert to per-minute P&L returns.
    minute_eq = {}
    for ts, eq in eq_curve:
        m = int(ts // 60)
        minute_eq[m] = eq
    minutes = sorted(minute_eq)
    eq_series = [minute_eq[m] for m in minutes]
    minute_returns = [eq_series[i] - eq_series[i - 1] for i in range(1, len(eq_series))]
    mu = statistics.mean(minute_returns) if minute_returns else 0.0
    sd = statistics.stdev(minute_returns) if len(minute_returns) > 1 else 0.0
    minutes_per_year = 252 * 6.5 * 60  # US trading minutes/year
    sharpe = (mu * minutes_per_year) / (sd * math.sqrt(minutes_per_year)) if sd > 0 else 0.0

    peak = -1e18; max_dd = 0.0
    for _, eq in eq_curve:
        if eq > peak: peak = eq
        if peak - eq > max_dd: max_dd = peak - eq

    print()
    print("=" * 76)
    print(f"AS2008 LOBSTER backtest — {msg_path.name.split('_')[0]}")
    print("=" * 76)
    print(f"params:  gamma={p.gamma}  sigma={p.sigma}  k={p.k}  max_inv={p.max_inv}  size={p.quote_size}")
    print(f"fees:    fee={p.fee_bp}bp  rebate={p.rebate_bp}bp  queue_model={p.queue_model}  AS_window={p.as_window_sec}s")
    print()
    print(f"events:           {len(ts_list):,}")
    print(f"mid:              ${mid_open:.4f} -> ${mid_last:.4f}  ({(mid_last/mid_open-1)*100:+.3f}%)")
    print(f"quote-active %:   {100*n_quoted/(n_quoted+n_pulled):.1f}%")
    print(f"obi blocks:       bid={n_obi_block_bid:,}  ask={n_obi_block_ask:,}    "
          f"vpin kills: {n_vpin_kill:,}    final VPIN: {current_vpin:.3f}")
    print(f"buy/sell fills:   {n_buy_fills:,} / {n_sell_fills:,}    total {len(fills):,}")
    print(f"final inventory:  {inv:+.2f} shares")
    print(f"final cash:       ${cash:+,.2f}")
    print(f"final equity:     ${final_eq:+,.2f}")
    print()
    print("--- PnL decomposition ---")
    print(f"  gross edge captured:      ${gross_edge:+,.2f}")
    print(f"  realized adverse-sel:     ${-realized_as:+,.2f}    (negative = cost)")
    print(f"  fees paid:                ${-fee_total:+,.2f}")
    print(f"  rebates received:         ${+rebate_total:+,.2f}")
    print(f"  decomposition sum:        ${gross_edge - realized_as - fee_total + rebate_total:+,.2f}")
    print(f"  actual final equity:      ${final_eq:+,.2f}    (diff = unrealized inv MTM)")
    print()
    print(f"max drawdown (intra):     ${max_dd:,.2f}")
    print(f"per-min Sharpe-annualized:{sharpe:+.2f}    (1 day; not statistically meaningful)")
    return {
        "symbol": msg_path.name.split("_")[0],
        "fills": len(fills),
        "buy_fills": n_buy_fills,
        "sell_fills": n_sell_fills,
        "gross_edge": gross_edge,
        "adverse_sel_cost": realized_as,
        "fees": fee_total,
        "rebates": rebate_total,
        "final_equity": final_eq,
        "max_dd": max_dd,
        "sharpe": sharpe,
        "n_events": len(ts_list),
        "mid_open": mid_open,
        "mid_last": mid_last,
    }


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--msg", type=Path, required=True)
    ap.add_argument("--book", type=Path, required=True)
    ap.add_argument("--gamma", type=float, default=2.0)
    ap.add_argument("--sigma", type=float, default=0.5)
    ap.add_argument("--k", type=float, default=0.5)
    ap.add_argument("--max-inv", type=float, default=50.0)
    ap.add_argument("--size", type=float, default=100.0)
    ap.add_argument("--fee-bp", type=float, default=0.3)
    ap.add_argument("--rebate-bp", type=float, default=0.2)
    ap.add_argument("--as-window-sec", type=float, default=30.0)
    ap.add_argument("--queue-model", choices=["on", "off"], default="on")
    ap.add_argument("--use-microprice", choices=["on", "off"], default="on")
    ap.add_argument("--obi-threshold", type=float, default=0.30,
                    help="block bid when OBI < -thr; block ask when OBI > +thr. 1.0 = off")
    ap.add_argument("--vpin-kill", type=float, default=1.0,
                    help="pull both sides when VPIN >= this. 1.0 = off")
    ap.add_argument("--vpin-bucket-shares", type=float, default=30000.0)
    ap.add_argument("--vpin-window", type=int, default=50)
    # Tier 2
    ap.add_argument("--adaptive-sigma", choices=["on", "off"], default="off")
    ap.add_argument("--sigma-window-events", type=int, default=200)
    ap.add_argument("--dynamic-max-inv", choices=["on", "off"], default="off")
    ap.add_argument("--eod-taper-weight", type=float, default=0.0)
    # Null benchmarks
    ap.add_argument("--null-mode",
                    choices=["off", "always_touch", "random_side", "buy_and_hold"],
                    default="off")
    # Stoikov 2018 fixed-point microprice table (JSON from microprice_offline.py)
    ap.add_argument("--stoikov-table", type=Path, default=None,
                    help="Optional path to Stoikov microprice table JSON")
    # Hawkes process — fitted (μ,α,β) JSON; widens δ when intensity > μ.
    ap.add_argument("--hawkes-fit", type=Path, default=None,
                    help="Optional path to Hawkes fit JSON (from hawkes_arrivals.py)")
    ap.add_argument("--hawkes-widen-exp", type=float, default=0.5,
                    help="δ ← δ · (λ_t/μ)^exp.  0 disables, 0.5 = sqrt scaling")
    # Asymmetric per-side widening based on OBI sign.
    ap.add_argument("--asym-obi-weight", type=float, default=0.0,
                    help="Asymmetric per-side δ widening from OBI; 0=symmetric")
    # Queue-aware dynamic sizing.
    ap.add_argument("--dyn-size-weight", type=float, default=0.0,
                    help="Dynamic size scaling weight; 0=fixed quote_size")
    args = ap.parse_args()

    p = Params(
        gamma=args.gamma, sigma=args.sigma, k=args.k,
        max_inv=args.max_inv, quote_size=args.size,
        fee_bp=args.fee_bp, rebate_bp=args.rebate_bp,
        queue_model=(args.queue_model == "on"),
        as_window_sec=args.as_window_sec,
        use_microprice=(args.use_microprice == "on"),
        obi_threshold=args.obi_threshold,
        vpin_kill=args.vpin_kill,
        vpin_bucket_shares=args.vpin_bucket_shares,
        vpin_window=args.vpin_window,
        adaptive_sigma=(args.adaptive_sigma == "on"),
        sigma_window_events=args.sigma_window_events,
        dynamic_max_inv=(args.dynamic_max_inv == "on"),
        eod_taper_weight=args.eod_taper_weight,
        null_mode=args.null_mode,
        stoikov_table_json=args.stoikov_table,
        hawkes_fit_json=args.hawkes_fit,
        hawkes_widen_exp=args.hawkes_widen_exp,
        asym_obi_weight=args.asym_obi_weight,
        dyn_size_weight=args.dyn_size_weight,
    )
    run(args.msg, args.book, p)


if __name__ == "__main__":
    main()
