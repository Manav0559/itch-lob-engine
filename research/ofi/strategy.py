"""Naive OFI strategy under a taker cost model.

Rule (per symbol, on the walk-forward out-of-sample forecasts only): at grid
step i, if |forecast_i| exceeds the threshold fitted on that fold's training
forecasts, take sign(forecast_i) for exactly h steps, then flatten. Trades
never overlap (the next entry is considered at i + h).

Gross P&L marks both legs at the mid. Net P&L crosses the spread on both legs
at the quotes observed at the decision times (buy at the ask, sell at the
bid) and pays a per-share access fee on both legs plus SEC Section 31 on the
sell leg. Zero latency and full fills at the touch are assumed, which makes
the spread-only number (net_ex_fees_bps) an upper bound on what a real taker
would earn; the fee is charged at the Reg NMS access-fee cap, which is
conservative, so net_bps is reported alongside it rather than instead of it.
"""
from __future__ import annotations

import numpy as np


def simulate(
    yhat: np.ndarray,
    thr: np.ndarray,
    h: int,
    mid: np.ndarray,
    bid: np.ndarray,
    ask: np.ndarray,
    fee_per_share: float,
    sec_per_million: float,
) -> dict[str, np.ndarray]:
    n = len(yhat)
    gross, net, net_ex_fees, half_spread, side = [], [], [], [], []
    i = 0
    while i + h < n:
        f, th = yhat[i], thr[i]
        ok = (
            np.isfinite(f)
            and np.isfinite(th)
            and abs(f) > th
            and np.isfinite(mid[i])
            and np.isfinite(mid[i + h])
        )
        if not ok:
            i += 1
            continue
        s = 1.0 if f > 0 else -1.0
        m0 = mid[i]
        g = s * (mid[i + h] / m0 - 1.0) * 1e4
        if s > 0:
            px = bid[i + h] - ask[i]  # buy at ask, sell at bid
            sell_notional = bid[i + h]
        else:
            px = bid[i] - ask[i + h]  # sell at bid, buy back at ask
            sell_notional = bid[i]
        fees = (2 * fee_per_share + sell_notional * sec_per_million * 1e-6) / m0 * 1e4
        gross.append(g)
        net.append(px / m0 * 1e4 - fees)
        net_ex_fees.append(px / m0 * 1e4)
        half_spread.append((ask[i] - bid[i]) / 2 / m0 * 1e4)
        side.append(s)
        i += h
    return {
        "gross_bps": np.asarray(gross),
        "net_bps": np.asarray(net),
        "net_ex_fees_bps": np.asarray(net_ex_fees),
        "half_spread_bps": np.asarray(half_spread),
        "side": np.asarray(side),
    }
