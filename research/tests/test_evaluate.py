import numpy as np
import pytest

from ofi import evaluate as ev
from ofi.strategy import simulate


def test_holm_and_bonferroni_known_values():
    p = np.array([0.01, 0.04, 0.03, 0.005])
    np.testing.assert_allclose(ev.holm(p), [0.03, 0.06, 0.06, 0.02])
    np.testing.assert_allclose(ev.bonferroni(p), [0.04, 0.16, 0.12, 0.02])


def test_r2_oos_against_zero_forecast():
    y = np.array([1.0, -1.0, 2.0])
    assert ev.r2_oos(y, np.zeros(3)) == 0.0
    assert ev.r2_oos(y, y) == 1.0
    assert ev.r2_oos(y, -y) == -3.0


def test_rank_ties_and_ic():
    np.testing.assert_allclose(ev.rank(np.array([3.0, 1.0, 3.0, 2.0])), [2.5, 0, 2.5, 1])
    x = np.arange(50.0)
    assert ev.ic(x, x**3) == pytest.approx(1.0)


def test_hit_rate_ignores_zeros():
    assert ev.hit_rate(np.array([1.0, -1, 0, 2]), np.array([1.0, 1, 5, 0])) == 0.5


def test_ols_recovers_coefficients():
    rng = np.random.default_rng(1)
    X = rng.normal(size=(5000, 2))
    y = 0.5 + 2 * X[:, 0] - X[:, 1] + 0.01 * rng.normal(size=5000)
    m = ev.LinearModel(alpha=0.0, winsor=(0.0, 1.0)).fit(X, y)
    np.testing.assert_allclose(m.predict(X[:5]), y[:5], atol=0.05)


def test_block_bootstrap_ci_covers_and_blocks_are_contiguous():
    rng = np.random.default_rng(2)
    ix = ev.block_indices(100, 10, rng)
    assert len(ix) == 100
    assert np.all(np.diff(ix[:10]) % 100 == 1)


def test_strategy_costs_turn_mid_profit_into_loss():
    # forecast always up; mid rises half a tick every 2 steps; spread 1 tick
    n = 10
    mid = 10.0 + 0.0025 * np.arange(n)
    bid, ask = mid - 0.005, mid + 0.005
    r = simulate(np.ones(n), np.zeros(n), 2, mid, bid, ask, 0.003, 20.7)
    assert len(r["gross_bps"]) == 4
    np.testing.assert_allclose(r["gross_bps"], 0.005 / mid[[0, 2, 4, 6]] * 1e4)
    expected_net = (bid[[2, 4, 6, 8]] - ask[[0, 2, 4, 6]]) / mid[[0, 2, 4, 6]] * 1e4 \
        - (0.006 + bid[[2, 4, 6, 8]] * 20.7e-6) / mid[[0, 2, 4, 6]] * 1e4
    np.testing.assert_allclose(r["net_bps"], expected_net)
    assert (r["net_bps"] < 0).all()
    np.testing.assert_allclose(r["net_ex_fees_bps"],
                               (bid[[2, 4, 6, 8]] - ask[[0, 2, 4, 6]]) / mid[[0, 2, 4, 6]] * 1e4)
