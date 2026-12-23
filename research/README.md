# Does order-flow imbalance predict short-horizon returns on NASDAQ, after costs?

A small, reproducible market-microstructure study built on this repo's ITCH
5.0 book reconstruction. Same rule as the rest of the repo: **every number
here comes from `results/`, which `make -C research` regenerates from the
public NASDAQ sample file.** Nothing was typed in by hand.

**Short answer.**
- **Contemporaneous: yes, strongly.** Depth-normalised OFI over a 10 s
  interval explains 26–85% of that same interval's mid move out of sample,
  which reproduces Cont, Kukanov & Stoikov (2014).
- **Predictive: yes, but only over the next few seconds.** The useful signal
  is mostly queue imbalance; OFI alone adds little. It is gone by 60 s to 5 min.
- **Tradeable as a naive taker strategy: no.** The best forecast is worth
  about 1 bp gross, while crossing the spread twice and paying fees costs
  about 1.3–3.8 bp. All 36 strategy configurations lose money, and every net
  95% CI lies entirely below zero.

---

## 1. Question and hypotheses

Let OFI be Cont–Kukanov–Stoikov order-flow imbalance, the net signed change
in queue size at the best quotes. Two claims are tested:

1. **Replication (contemporaneous).** ΔP over (t−Δ, t] ≈ β · OFI over
   (t−Δ, t], with β ∝ 1/depth.
2. **Prediction (the real question).** Features known at t forecast the mid
   return over (t, t+h]. The features are OFI over (t−Δ, t], multi-level OFI,
   queue imbalance at t and trade imbalance. Each forecast is judged out of
   sample, after a multiple-testing correction and after costs.

## 2. Data

| | |
|---|---|
| Source | NASDAQ TotalView-ITCH 5.0 sample day **2019-12-30**, from NASDAQ's free public archive `emi.nasdaq.com/ITCH/` (3.52 GB gz, 268.7M messages) |
| Integrity | `data/SHA256SUMS` (committed); `fetch_data.sh` downloads and verifies it. Raw data is gitignored |
| Universe | **AAPL, MSFT, AMZN, INTC, CSCO, AMD**, fixed in `config.json` before any result was computed. Three are large-tick names (INTC/CSCO/AMD: one-tick spread ~90% of the time) and three are not (AAPL/AMZN, plus MSFT in between) |
| Session | 09:35–15:55 ET. The first and last 5 minutes are trimmed to stay clear of the auctions |
| Books | Rebuilt with `book::OrderBook` from every A/F/E/C/X/D/U message. 0 unknown order refs for all six symbols (`results/data_summary.csv`, `results/export_manifest.json`) |

Per-symbol summary (`results/data_summary.csv`):

| symbol | mean mid | mean half-spread | one-tick-spread share | mean L1 depth |
|---|---:|---:|---:|---:|
| AAPL | $289.4 | 0.50 bp | 12% | 229 sh |
| MSFT | $157.7 | 0.40 bp | 74% | 585 sh |
| AMZN | $1852 | 1.64 bp | 0.04% | 67 sh |
| INTC | $59.7 | 0.89 bp | 93% | 1782 sh |
| CSCO | $47.5 | 1.12 bp | 93% | 2999 sh |
| AMD | $45.3 | 1.23 bp | 90% | 1588 sh |

**Pipeline.**
1. `ofi_export` (C++, `cpp/`) streams the gzip day file and builds books
   only for the six symbols. On an M2 it took about 15 s
   (`export_elapsed_s` in `results/run_meta.json`) with about 21 MB peak RSS.
   The RSS figure is a one-off `/usr/bin/time -l` measurement, not a
   committed output.
2. After each event it writes a 96-byte top-5 snapshot, but only when the
   top 5 levels actually changed. An unchanged event contributes exactly zero
   OFI at levels 1–5, so nothing is lost.
3. The Python side (`ofi/`) memory-maps those files, about 0.1M–0.9M rows per
   symbol. Peak RSS for the whole analysis was about 0.6 GB (also a one-off
   `/usr/bin/time -l` measurement), which is safe on an 8 GB laptop.

## 3. Features and targets (`ofi/features.py`)

- **Event OFI, level m**, from CKS (2014) eq. 2, applied level by level as in
  multi-level OFI:
  `e_n = q^b_n·1{P^b_n ≥ P^b_{n−1}} − q^b_{n−1}·1{P^b_n ≤ P^b_{n−1}} − q^a_n·1{P^a_n ≤ P^a_{n−1}} + q^a_{n−1}·1{P^a_n ≥ P^a_{n−1}}`.
  Interval OFI is the sum of `e_n` over the interval, computed as a
  difference of cumulative sums.
- **OFI1_norm** is OFI1 divided by the average best-level depth over the
  trailing 5 minutes (past only). This is the depth-normalised quantity CKS
  show is linear in ΔP.
- **MLOFI5** is the vector of OFI at levels 1–5, fitted with ridge
  (α = 10 on standardised features).
- **QI** (queue imbalance) is `(q^b_1 − q^a_1)/(q^b_1 + q^a_1)` at t.
- **TI_norm** is signed executed volume over the interval, divided by the
  same depth. The aggressor side comes from which side of the book lost
  shares.
- **Samplings.** Clock 1 s, clock 10 s, and event time (every 100
  book-changing events).
- **Horizons, in steps.** {1, 10, 60} on the 1 s grid, {1, 6, 30} on the 10 s
  grid, {1, 10, 50} in event time.
- **Target.** `1e4·(mid(t+h)/mid(t) − 1)` in bps.
- **State lookup.** The state "at t" is always the last row with timestamp
  ≤ t (`searchsorted(..., 'right') − 1`). Locked, crossed and one-sided books
  give a NaN mid and are dropped.

## 4. Method (`ofi/evaluate.py`)

- **Walk-forward.** The session is cut into 6 equal blocks. Each of blocks
  2–6 is tested in turn, with the model trained on all earlier blocks
  (expanding window). This gives about 5 hours of out-of-sample data per
  configuration.
- **Purge and embargo.** A training row i needs the label at i + h, so it is
  dropped unless `i < first_test − 2h`. That covers the label span h plus a
  further embargo of h steps. Splits are made on the unfiltered grid, so the
  gap is exact in grid steps. Winsorisation quantiles, standardisation and
  entry thresholds are all fitted on training rows only.
- **Models.** OLS (or ridge for MLOFI5) with an intercept. These are the
  simplest models that could work.
- **Metrics.**
  - **OOS R² against the zero forecast**, `1 − SSE/Σy²`. This is the honest
    benchmark for returns, because any estimated mean would itself be a
    forecast.
  - **Hit rate**, counted only on rows where both the target and the
    forecast are nonzero. Large-tick names have 87–97% zero targets at the 1 s
    horizons (`frac_target_zero`), which makes their hit rates look
    flattering.
  - **Spearman IC.**
- **Confidence intervals** come from a **circular block bootstrap** (500
  replicates). Blocks are max(20, 10h) samples long, so the autocorrelation
  that overlapping h-step labels create stays inside each block.
- **Multiple testing.** Every configuration tried is counted: 6 symbols × 3
  samplings × 3 horizons × 6 models = **324 tests**. The count is generated
  from `config.json`, not written by hand. Each test's p-value comes from its
  IC and the bootstrap standard error, under a normal approximation. The
  family-wise error is controlled at 5% with **Holm**, and Bonferroni is
  reported as well. The 36 contemporaneous fits are a replication, not
  hypotheses, so they are reported separately.
- **Cost model (`ofi/strategy.py`).**
  - *Rule.* On the 1 s grid, use the out-of-sample forecasts from
    OFI1_norm+QI. Trade when the forecast is nonzero ("every slot") or when
    it exceeds the 90th percentile of the fold's training |forecast| ("top
    decile"). Hold for h ∈ {1, 10, 60} s. Trades never overlap.
  - *Gross P&L* is mid to mid.
  - *Net P&L* buys at the ask and sells at the bid on both legs, at the
    quotes observed at the decision times. It also pays the **Reg NMS Rule
    610(c) access-fee cap of $0.0030/share** on each leg and the
    **SEC Section 31 fee of $20.70 per $1M sold**. That Section 31 rate was
    in force until 2020-02-18; see SEC Release 34-87918.
  - *Spread only.* The same P&L with no fees is also reported. It is an
    **upper bound** for a taker: zero latency, guaranteed fills at the touch,
    and no fees at all.
  - *Fee level.* Charging the fee cap is conservative, which is why the
    fee-free number is shown alongside it.

## 5. Results

The full tables are in [`results/summary.md`](results/summary.md) and the
CSVs under `results/`. Bracketed ranges are 95% block-bootstrap CIs.

### 5.1 Replication: contemporaneous OFI explains most of the price move

OOS R² of the same-interval mid change on OFI1_norm, 10 s buckets:

| AAPL | MSFT | AMZN | INTC | CSCO | AMD |
|---:|---:|---:|---:|---:|---:|
| 0.73 | 0.85 | 0.26 | 0.79 | 0.79 | 0.77 |

This is in line with the roughly 65% average R² CKS report. Normalising by
depth matters most for the large-tick names: for INTC, raw OFI1 gives 0.45
and OFI1_norm gives 0.79. AMZN is the exception. Its book is thin (67 shares
at L1) with a $0.61 spread, so a lot of each price move happens through quote
replenishment inside a wide spread, and best-level OFI captures that poorly.

![contemporaneous](results/fig_contemporaneous.png)

**Price impact vs depth.** Fit β = ΔP/OFI separately on each of about twelve
32-minute windows per symbol. Within a symbol, regressing log β on log
depth gives a slope of **−0.67 (SE 0.10, 72 windows)**. Across symbols the
slope is −1.61. CKS's model predicts −1: a price level holds about D shares,
so pushing the price one tick takes about D shares of net flow. The sign and
order of magnitude match. The within-symbol slope is shallower than −1,
probably because depth is measured with error (a noisy regressor biases the
slope toward zero) and depth only changes slowly within a day.

![impact](results/fig_impact_vs_depth.png)

### 5.2 Prediction: real, but only over seconds

Headline model OFI1_norm+QI, out of sample:

| | 1 s grid, h = 1 s | 1 s grid, h = 10 s | 1 s grid, h = 60 s | event, h = 100 ev |
|---|---|---|---|---|
| AAPL | IC 0.14 [0.12, 0.15], R² 1.0% | −0.02 [−0.06, 0.01] | −0.08 [−0.18, 0.02] | 0.11 [0.09, 0.13], R² 1.0% |
| MSFT | 0.25 [0.24, 0.27], R² 5.5% | 0.13 [0.11, 0.17] | −0.03 [−0.12, 0.06] | 0.24 [0.22, 0.26], R² 5.7% |
| AMZN | 0.06 [0.04, 0.08], R² −1.2% | 0.08 [0.05, 0.11] | −0.01 [−0.08, 0.05] | 0.12 [0.05, 0.19], R² −5.4% |
| INTC | 0.21 [0.20, 0.23] | 0.26 [0.23, 0.29], R² 6.2% | 0.15 [0.10, 0.20] | 0.43 [0.40, 0.45], R² 19.4% |
| CSCO | 0.18 [0.17, 0.19] | 0.26 [0.22, 0.29], R² 5.2% | 0.09 [0.01, 0.18] | 0.45 [0.42, 0.48], R² 21.2% |
| AMD | 0.25 [0.24, 0.26], R² 4.1% | 0.21 [0.18, 0.24], R² 2.8% | 0.02 [−0.04, 0.09] | 0.39 [0.37, 0.41], R² 15.7% |

![oos ic](results/fig_oos_ic.png)

- **Multiple testing.** **98 of 324** configurations survive Holm at 5%
  (97 survive Bonferroni). **72 of those 98 are at the shortest horizon.**
  Both counts are in the survivor tables in `summary.md`.
  - At the long horizons (300 s on the 10 s grid, 50 events), **0** survive.
  - At 60 s, 2 of 36 survive.
  - Several long-horizon ICs are negative, but none is significant after
    correction.
- **What carries the signal is queue imbalance, not OFI.** Count the
  configurations each model gets past Holm:
  - OFI1_norm+QI: 26
  - QI alone: 22
  - MLOFI5: 18
  - OFI1: 13
  - OFI1_norm: 12
  - trade imbalance: 7

  At 1 s / h = 1 the median IC is 0.20 for QI and 0.07 for OFI1_norm. Lagged
  OFI is mostly already in the price, which is exactly what the
  contemporaneous result implies. The imbalance of the *current* queues is
  what predicts the next tick.
- **The predictability is a large-tick effect.**
  - INTC, CSCO and AMD (one-tick spread about 90% of the time) carry the
    largest ICs. When a one-tick queue nearly empties, the next mid move is
    close to determined.
  - AAPL and AMZN reprice continuously within multi-tick spreads, and their
    ICs are small. AMZN's R² is negative even where its IC is positive: the
    forecast ranks moves correctly but gets their size wrong.
- **Post-hoc R² diagnostic, not a new test.** The pre-registered model
  includes an intercept. At long horizons that intercept extrapolates the
  training window's intraday drift, which produces large negative R²; for
  MSFT at 300 s it is −45%. Dropping the intercept, while keeping the same
  slopes and therefore the same ranks, ICs and p-values, gives:
  - 300 s R² between −8.7% and +0.2%;
  - 90 of 324 configurations with an R² CI above zero.

  This variant was added after seeing the first run, so it is labelled
  post-hoc in `summary.md`.

### 5.3 After costs: it does not survive

Mean bps per trade on the 1 s grid, top-decile signals (full table in
`results/strategy.csv`):

| | h | trades | gross | spread only (no fees) | net (spread + fees) | half-spread |
|---|---:|---:|---|---|---|---:|
| MSFT | 10 s | 676 | +0.27 [0.19, 0.36] | −0.44 [−0.51, −0.35] | −1.03 [−1.11, −0.95] | 0.33 |
| INTC | 60 s | 198 | +1.08 [0.78, 1.40] | −0.59 [−0.88, −0.30] | −1.80 [−2.15, −1.49] | 0.84 |
| CSCO | 10 s | 301 | +0.63 [0.52, 0.76] | −1.47 [−1.59, −1.37] | −2.94 [−3.06, −2.82] | 1.05 |
| AMD | 10 s | 545 | +0.76 [0.51, 1.01] | −1.46 [−1.69, −1.21] | −2.99 [−3.23, −2.77] | 1.10 |
| AMZN | 10 s | 694 | +0.48 [0.33, 0.62] | −2.37 [−2.53, −2.19] | −2.61 [−2.77, −2.44] | 1.44 |
| AAPL | 10 s | 712 | +0.15 [0.03, 0.28] | −0.73 [−0.88, −0.60] | −1.14 [−1.29, −1.01] | 0.44 |

The gross edge is statistically real: most gross CIs exclude zero. But even
the best gross edge, about 1 bp, is smaller than the round-trip taker cost
for every symbol: two half-spreads plus fees comes to 1.3–3.8 bp.
**All 36 configurations** (6 symbols × 3 horizons × 2 entry rules) **have a
net CI entirely below zero.**

The fee is charged at the regulatory *cap*, and many takers pay less, so the
verdict should not hinge on it. It doesn't. Drop fees entirely and pay only
the spread: all 36 spread-only CIs are still below zero, and the best
spread-only mean is −0.44 bp (MSFT, 10 s). The zero-latency, full-fill
assumption flatters every one of these numbers.

![costs](results/fig_costs.png)

## 6. Why the signal exists, and why it stops there

- **Mechanics.** Mid only moves when a best queue is emptied, by trades or
  cancels, or when a new level is posted inside the spread.
  - OFI counts exactly those flows. Bid-side adds, and ask-side cancels and
    executions, push toward an up-tick; the mirror-image flows push down.
  - So, *by accounting*, ΔP ≈ (net flow)/(depth per tick). This is why the
    contemporaneous R² is high and why β falls with depth.
  - It is closer to an identity of the price-formation process than to an
    exploitable inefficiency.
- **Why there is any predictability.** Order flow is persistent (order
  splitting, herding), and queue depletion is visible before it finishes:
  - a 50-share bid facing a 3,000-share ask will probably be the queue that
    empties first;
  - QI is a direct read of how close each side is to depletion;
  - that is why it predicts the *next* move, and why the effect is strongest
    when the tick is large relative to price, because queues are long and the
    price can only move by depleting them.
- **Why it doesn't pay.**
  - The forecastable part is a fraction of one tick, a fraction of a basis
    point on average.
  - The participants who can harvest it are market makers already *at* the
    queue. They use QI to avoid being picked off, or to capture the spread
    rather than pay it.
  - A taker reacting to the same public information pays the spread the
    signal is trying to predict.
  - At longer horizons the information is fully absorbed, and on this day the
    forecast becomes noise (IC indistinguishable from 0).

## 7. Limitations (read these before quoting a number)

- **One day.** 2019-12-30 falls in a thin holiday week. Walk-forward is only
  intraday, so there is no cross-day holdout. Regime dependence is untested.
- **Nasdaq-only book.** ITCH shows Nasdaq's own book. Nasdaq handles only a
  fraction of consolidated volume for these names, so "mid" here means the
  Nasdaq mid, not the NBBO. Order flow on other venues is invisible.
- **Hidden liquidity.** Non-displayed and midpoint executions ('P'
  messages) are not in the book, so neither OFI nor TI sees them.
- **Statistics.**
  - p-values use a normal approximation with the bootstrap standard error.
    Holm-significant results have tiny p-values, so that approximation
    affects how small they look, not whether they are significant.
  - Long-horizon CIs (e.g. 10 s × h = 30, block = 300 samples, only about
    6 blocks) are unreliable.
  - The post-hoc no-intercept R² is a diagnostic, not a pre-registered
    result.
- **Cost model.** It assumes zero latency, full fills at the touch and no
  market impact for our own trades, all of which bias P&L *upward*. Fees at
  the access-fee cap bias it *downward*, but the spread-only result already
  settles the verdict.
  There is no maker strategy, because judging one needs queue-position and
  adverse-selection simulation.
- **Tick-size asymmetry.** Pooling large-tick and small-tick names behind a
  single headline would hide that the effect is concentrated in the former,
  which is why every table is per symbol.

## 8. What I'd do next

1. **Cross-day holdout.** Fit on 2019-12-30 and test untouched on another
   public day, e.g. 2020-01-30. That is a true out-of-sample test that also
   checks regime dependence.
2. **Nonlinear QI.** Fit a logistic or binned model for P(next move up | QI,
   spread state), as in Gould & Bonart (2016), and condition on spread = 1
   tick.
3. **A maker version.** Use QI to *avoid* adverse selection on passive
   quotes. Simulate it with queue position via the repo's `exec::FillSimulator`.
   This is where the signal plausibly has value.
4. **Better execution assumptions.** Add a latency sweep (0/50/500 µs) and
   NBBO from SIP data, to see how fast the gross edge decays.
5. **More data.** Use more symbols and days with a hierarchical (pooled)
   estimate. Report a deflated Sharpe for any strategy variant chosen from a
   sweep.

## 9. Reproduce

```bash
# prerequisites: cmake, a C++20 compiler, zlib, uv
make -C research            # fetch+verify (skips if present) -> build -> export -> analyze
make -C research test       # 18 unit tests incl. hand-computed OFI and lookahead guards
```

| step | time on an M2 / 8 GB |
|---|---|
| download | ~25 min (3.5 GB) |
| export | ~15 s |
| analysis | ~40 s |

Download time depends on the connection. The export and analysis times are
written to `results/run_meta.json`.

A rerun reproduces `results/summary.md` byte for byte: the bootstrap is
seeded, and Python dependencies are pinned in `uv.lock`.

| path | what |
|---|---|
| `config.json` | pre-registered universe, grid, fees, seeds |
| `cpp/topk_exporter.hpp`, `cpp/ofi_export_main.cpp` | C++ exporter (ctest: `ofi_export_selftest`) |
| `ofi/features.py` | OFI / MLOFI / QI / TI, causal lookups |
| `ofi/evaluate.py` | walk-forward, metrics, block bootstrap, Holm |
| `ofi/strategy.py` | taker cost model |
| `ofi/run.py` | regenerates `results/` |
| `tests/` | hand-computed OFI on tiny books, lookahead guards, stats helpers |

## 10. Ten questions a quant-research interviewer is likely to ask

1. **CKS report R² ≈ 65%. Why isn't that a trading signal?**
   It is contemporaneous. OFI over (t−Δ, t] explains ΔP over the same
   window, which is close to an accounting identity of how prices move in a
   limit order book. Predictive R² from lagged features is single-digit
   percent here, and only at horizons of seconds.

2. **How do you know there is no lookahead?**
   - Every state lookup is `searchsorted(ts, t, 'right') − 1`.
   - `tests/test_lookahead.py` recomputes every feature with the data after t
     truncated, and again with it replaced by garbage, and asserts the
     features up to t are bit-identical. The same file asserts the
     walk-forward gap and the strictly-forward label alignment.
   - Winsorisation quantiles and thresholds are fitted on training rows only.

3. **Why the 2h purge?**
   With overlapping h-step labels, the last training label would otherwise
   use prices from inside the test window. Purging h removes that overlap,
   and the extra h is an embargo against serial correlation of the features
   themselves.

4. **Why a block bootstrap, and how did you pick the block length?**
   Overlapping targets and persistent order flow make the samples
   autocorrelated. An iid bootstrap would understate the CIs. Blocks are at
   least 10× the label overlap (max(20, 10h)). The cost is that long horizons
   have few blocks and therefore unreliable CIs, which the README says.

5. **You ran 324 tests. Why trust any of them?**
   Every configuration was counted from the pre-registered grid and Holm
   applied (FWER 5%). Most survivors have adjusted p-values many orders of
   magnitude below 0.05, though the weakest are close to it. More tellingly,
   they cluster where theory says they should: short horizons and large-tick
   names. A data-mining artefact would scatter at random.

6. **Why R² against zero instead of against the mean?**
   For returns the mean is itself an estimated forecast. Here that
   intercept, which extrapolated intraday drift, was precisely what produced
   the large negative long-horizon R², as the post-hoc diagnostic shows.

7. **Why does QI beat OFI as a predictor?**
   Lagged OFI has mostly been impounded already. QI is a state variable that
   measures how close each best queue is to depletion, and the next mid
   change happens through depletion. With a large tick the price can't
   adjust continuously, so the information sits in the queues.

8. **The hit rate is 88% for CSCO. Isn't that huge?**
   It is measured only where both the target and the forecast are nonzero,
   and 97% of CSCO's 1-second targets are zero. Conditional on a move, the
   direction is predictable; that is an R² of about 0 and a fraction of a bp.

9. **Why does the strategy lose, and what would make it work?**
   - The gross edge is up to about 1 bp; a round trip costs two half-spreads
     plus fees, 1.3–3.8 bp.
   - Even with fees removed, no configuration breaks even.
   - The signal could be worth money to a maker:
     - skew quotes or cancel ahead of adverse fills;
     - join the side likely to be hit after a move.
   - Testing that needs queue-position simulation and latency modelling, not
     a mid-price backtest.

10. **What would change your conclusion?**
    - A cross-day holdout where the gross edge grows with volatility (this
      day was thin).
    - NBBO-based mids showing that Nasdaq-only data understates the signal.
    - A maker simulation with realistic fills that comes out net positive.

    On the current evidence: the predictability is real, statistically
    robust and economically too small for a taker.
    - It has largely decayed by 60 s: 2 of 36 configurations survive there,
      e.g. INTC with IC 0.15.
    - It is gone by 5 minutes: 0 of 36 survive.

## References

- R. Cont, A. Kukanov, S. Stoikov (2014), *The Price Impact of Order Book Events*, J. Financial Econometrics 12(1).
- K. Xu, M. Gould, S. Howison (2019), *Multi-Level Order-Flow Imbalance in a Limit Order Book*, Market Microstructure and Liquidity.
- M. Gould, J. Bonart (2016), *Queue Imbalance as a One-Tick-Ahead Price Predictor in a Limit Order Book*, Market Microstructure and Liquidity.
- S. Holm (1979), *A Simple Sequentially Rejective Multiple Test Procedure*, Scand. J. Statistics.
- SEC Release 34-87918 (Section 31 fee rates); Reg NMS Rule 610(c) (access-fee cap).
