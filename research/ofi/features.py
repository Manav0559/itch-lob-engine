"""Order-flow features computed from top-K book snapshots.

Everything here is causal by construction: a value "at t" only uses rows with
timestamp <= t (``state_index``), and interval features over (t - dt, t] are
differences of cumulative sums at two such indices. tests/test_lookahead.py
checks this by truncating the input after t and asserting nothing changes.

Definitions
-----------
Event OFI at level m (Cont, Kukanov & Stoikov 2014 for m = 1; the multi-level
version of Xu, Lehalle et al. / Cont, Cucuringu & Zhang applies the same
formula level by level):

    e_n = q^b_n 1{P^b_n >= P^b_{n-1}} - q^b_{n-1} 1{P^b_n <= P^b_{n-1}}
        - q^a_n 1{P^a_n <= P^a_{n-1}} + q^a_{n-1} 1{P^a_n >= P^a_{n-1}}

OFI over an interval is the sum of e_n over the events in it. Missing levels
are treated as an empty queue at price 0 (bid) / +inf (ask), which makes a
newly appearing level count as pure inflow.
"""
from __future__ import annotations

import numpy as np

from .data import LEVELS, PRICE_SCALE

ASK_EMPTY = np.float64(np.iinfo(np.uint32).max)


def level_arrays(rec: np.ndarray) -> dict[str, np.ndarray]:
    """float64 (n, K) arrays with empty ask levels mapped to +inf-like price."""
    bid_px = rec["bid_px"].astype(np.float64)
    ask_px = rec["ask_px"].astype(np.float64)
    ask_px[ask_px == 0] = ASK_EMPTY
    return {
        "bid_px": bid_px,
        "bid_sz": rec["bid_sz"].astype(np.float64),
        "ask_px": ask_px,
        "ask_sz": rec["ask_sz"].astype(np.float64),
    }


def event_ofi(rec: np.ndarray, levels: int = LEVELS) -> np.ndarray:
    """(n, levels) event OFI e_n per level; row 0 is 0 (no predecessor)."""
    a = level_arrays(rec)
    bp, bq, ap, aq = (a[k][:, :levels] for k in ("bid_px", "bid_sz", "ask_px", "ask_sz"))
    e = np.zeros_like(bp)
    e[1:] = (
        bq[1:] * (bp[1:] >= bp[:-1])
        - bq[:-1] * (bp[1:] <= bp[:-1])
        - aq[1:] * (ap[1:] <= ap[:-1])
        + aq[:-1] * (ap[1:] >= ap[:-1])
    )
    return e


def mid_price(rec: np.ndarray) -> np.ndarray:
    """Mid in dollars; NaN where the book is one-sided, locked or crossed."""
    b = rec["bid_px"][:, 0].astype(np.float64)
    a = rec["ask_px"][:, 0].astype(np.float64)
    ok = (b > 0) & (a > 0) & (a > b)
    return np.where(ok, (a + b) / 2.0 / PRICE_SCALE, np.nan)


def spread(rec: np.ndarray) -> np.ndarray:
    b = rec["bid_px"][:, 0].astype(np.float64)
    a = rec["ask_px"][:, 0].astype(np.float64)
    ok = (b > 0) & (a > 0) & (a > b)
    return np.where(ok, (a - b) / PRICE_SCALE, np.nan)


def queue_imbalance(rec: np.ndarray) -> np.ndarray:
    """(q^b_1 - q^a_1) / (q^b_1 + q^a_1) in [-1, 1]; NaN for an empty top."""
    qb = rec["bid_sz"][:, 0].astype(np.float64)
    qa = rec["ask_sz"][:, 0].astype(np.float64)
    tot = qb + qa
    with np.errstate(invalid="ignore", divide="ignore"):
        return np.where(tot > 0, (qb - qa) / tot, np.nan)


def state_index(ts: np.ndarray, t: np.ndarray) -> np.ndarray:
    """Index of the last row with ts <= t (-1 if none). The causal lookup."""
    return np.searchsorted(ts, t, side="right") - 1


def cumulative(x: np.ndarray) -> np.ndarray:
    """Cumulative sum with a leading zero row so C[i+1] = sum(x[:i+1])."""
    c = np.zeros((x.shape[0] + 1,) + x.shape[1:], dtype=np.float64)
    np.cumsum(x, axis=0, out=c[1:])
    return c


def interval_sum(cum: np.ndarray, i_end: np.ndarray, i_start: np.ndarray) -> np.ndarray:
    """Sum of x over rows (i_start, i_end] given cumulative() output."""
    return cum[i_end + 1] - cum[i_start + 1]


def clock_grid(start_ns: int, end_ns: int, step_ns: int) -> np.ndarray:
    return np.arange(start_ns, end_ns + 1, step_ns, dtype=np.int64)


def event_grid(ts: np.ndarray, start_ns: int, end_ns: int, step_events: int) -> np.ndarray:
    """Sample times every `step_events` book-changing events inside the session."""
    lo = np.searchsorted(ts, start_ns, side="left")
    hi = np.searchsorted(ts, end_ns, side="right")
    return ts[lo:hi:step_events].astype(np.int64)


def build_features(
    rec: np.ndarray, grid: np.ndarray, depth_window: int, levels: int = LEVELS
) -> dict[str, np.ndarray]:
    """Feature matrix on sample times `grid` (sorted ns).

    Interval features cover (grid[k-1], grid[k]]; state features are read at
    grid[k]. depth_window is in grid steps (the trailing window used to
    normalise OFI by average best-level depth, past-only).
    """
    ts = rec["ts"]
    idx = state_index(ts, grid)
    prev = np.concatenate(([idx[0]], idx[:-1]))  # (grid[k-1], grid[k]]; first interval empty
    e = event_ofi(rec, levels)
    cum_e = cumulative(e)
    ofi = interval_sum(cum_e, idx, prev)  # (n_grid, levels)
    ti = interval_sum(cumulative(rec["signed_exec"].astype(np.float64)), idx, prev)

    safe = np.clip(idx, 0, None)
    valid = idx >= 0
    mid = np.where(valid, mid_price(rec)[safe], np.nan)
    spr = np.where(valid, spread(rec)[safe], np.nan)
    qi = np.where(valid, queue_imbalance(rec)[safe], np.nan)
    qb = np.where(valid, rec["bid_sz"][safe, 0].astype(np.float64), np.nan)
    qa = np.where(valid, rec["ask_sz"][safe, 0].astype(np.float64), np.nan)
    ask1 = np.where(valid, rec["ask_px"][safe, 0] / PRICE_SCALE, np.nan)
    bid1 = np.where(valid, rec["bid_px"][safe, 0] / PRICE_SCALE, np.nan)

    depth = trailing_mean((qb + qa) / 2.0, depth_window)
    with np.errstate(invalid="ignore", divide="ignore"):
        ofi1_norm = ofi[:, 0] / depth
        ti_norm = ti / depth
    out = {
        "t": grid,
        "mid": mid,
        "bid1": bid1,
        "ask1": ask1,
        "spread": spr,
        "QI": qi,
        "depth": depth,
        "OFI1": ofi[:, 0],
        "OFI1_norm": ofi1_norm,
        "TI": ti,
        "TI_norm": ti_norm,
    }
    for m in range(levels):
        out[f"OFI_L{m + 1}"] = ofi[:, m]
    return out


def trailing_mean(x: np.ndarray, window: int) -> np.ndarray:
    """Mean of x[k-window+1 .. k], ignoring NaN; uses only current and past."""
    v = np.where(np.isnan(x), 0.0, x)
    n = (~np.isnan(x)).astype(np.float64)
    cv, cn = np.concatenate(([0.0], np.cumsum(v))), np.concatenate(([0.0], np.cumsum(n)))
    k = np.arange(len(x))
    lo = np.clip(k - window + 1, 0, None)
    s, c = cv[k + 1] - cv[lo], cn[k + 1] - cn[lo]
    with np.errstate(invalid="ignore", divide="ignore"):
        return np.where(c > 0, s / c, np.nan)


def forward_return_bps(mid: np.ndarray, h: int) -> np.ndarray:
    """Target: 1e4 * (mid[k+h] / mid[k] - 1); NaN past the end. Uses the future
    by definition -- it is only ever a label, never a feature."""
    out = np.full_like(mid, np.nan)
    if h < len(mid):
        out[:-h] = (mid[h:] / mid[:-h] - 1.0) * 1e4
    return out


def backward_return_bps(mid: np.ndarray) -> np.ndarray:
    """Mid change over the same interval as the interval features (contemporaneous)."""
    out = np.full_like(mid, np.nan)
    out[1:] = (mid[1:] / mid[:-1] - 1.0) * 1e4
    return out
