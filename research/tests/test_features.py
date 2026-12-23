"""Hand-computed OFI on tiny synthetic books (CKS 2014, eq. for e_n)."""
import numpy as np
import pytest

from ofi import features as ft
from ofi.data import make_records


def book(ts, bids, asks, signed_exec=0):
    """bids/asks: list of (price_in_cents, size) best first."""
    return {
        "ts": ts,
        "bid_px": [p * 100 for p, _ in bids], "bid_sz": [q for _, q in bids],
        "ask_px": [p * 100 for p, _ in asks], "ask_sz": [q for _, q in asks],
        "signed_exec": signed_exec,
    }


def test_best_level_ofi_cases():
    rec = make_records([
        book(0, [(1000, 100)], [(1001, 200)]),
        book(1, [(1000, 150)], [(1001, 200)]),  # bid queue +50 same price -> +50
        book(2, [(1001, 30)], [(1002, 80)]),    # bid improves, ask retreats (see below)
    ])
    # row 2: bid price 1001 > 1000 -> +q_b,n = +30; ask price 1002 > 1001 ->
    # ask term: -q_a,n*1{P_a,n <= P_a,n-1} = 0, +q_a,n-1*1{P_a,n >= P_a,n-1} = +200
    e = ft.event_ofi(rec, levels=1)[:, 0]
    np.testing.assert_allclose(e, [0, 50, 30 + 200])


def test_price_drops_and_ask_improves():
    rec = make_records([
        book(0, [(1000, 100)], [(1002, 200)]),
        book(1, [(999, 70)], [(1002, 200)]),   # bid level wiped: -q_b,n-1 = -100
        book(2, [(999, 70)], [(1001, 40)]),    # new better ask: -q_a,n = -40
        book(3, [(999, 70)], [(1001, 10)]),    # ask queue -30 same price: +30
    ])
    e = ft.event_ofi(rec, levels=1)[:, 0]
    np.testing.assert_allclose(e, [0, -100, -40, 30])


def test_multilevel_and_empty_levels():
    rec = make_records([
        book(0, [(1000, 100), (999, 50)], [(1001, 10)]),
        book(1, [(1000, 100), (999, 80)], [(1001, 10), (1002, 25)]),
    ])
    e = ft.event_ofi(rec, levels=2)
    # L1 unchanged -> 0. L2 bid +30 same price; L2 ask appears from empty
    # (+inf -> 10.02): -q_a,n = -25.  Total L2 = 30 - 25 = 5.
    np.testing.assert_allclose(e[1], [0, 5])


def test_mid_spread_qi_and_crossed():
    rec = make_records([
        book(0, [(1000, 300)], [(1002, 100)]),
        book(1, [(1001, 300)], [(1001, 100)]),  # locked -> NaN mid
        book(2, [(1000, 300)], []),              # one-sided -> NaN
    ])
    mid = ft.mid_price(rec)
    assert mid[0] == pytest.approx(10.01)
    assert np.isnan(mid[1]) and np.isnan(mid[2])
    assert ft.queue_imbalance(rec)[0] == pytest.approx(0.5)
    assert ft.spread(rec)[0] == pytest.approx(0.02)


def test_interval_ofi_on_clock_grid():
    ns = 1_000_000_000
    rec = make_records([
        book(0 * ns, [(1000, 100)], [(1001, 100)]),
        book(int(0.5 * ns), [(1000, 120)], [(1001, 100)]),   # +20 in (0,1]
        book(1 * ns, [(1000, 120)], [(1001, 90)]),           # +10 in (0,1] (ts == grid point)
        book(int(1.5 * ns), [(1000, 100)], [(1001, 90)]),    # -20 in (1,2]
    ], )
    F = ft.build_features(rec, np.array([0, ns, 2 * ns]), depth_window=2, levels=1)
    np.testing.assert_allclose(F["OFI1"], [0, 30, -20])
    np.testing.assert_allclose(F["mid"], [10.005] * 3)


def test_trade_imbalance_sums_signed_exec():
    ns = 1_000_000_000
    rec = make_records([
        book(0, [(1000, 100)], [(1001, 100)]),
        book(ns // 2, [(1000, 100)], [(1001, 60)], signed_exec=40),
        book(ns, [(1000, 70)], [(1001, 60)], signed_exec=-30),
    ])
    F = ft.build_features(rec, np.array([0, ns]), depth_window=1, levels=1)
    np.testing.assert_allclose(F["TI"], [0, 10])


def test_forward_and_backward_returns():
    mid = np.array([100.0, 101.0, 99.99, 100.0])
    np.testing.assert_allclose(ft.forward_return_bps(mid, 2)[:2], [(99.99 / 100 - 1) * 1e4, (100 / 101 - 1) * 1e4])
    assert np.isnan(ft.forward_return_bps(mid, 2)[2:]).all()
    assert np.isnan(ft.backward_return_bps(mid)[0])
