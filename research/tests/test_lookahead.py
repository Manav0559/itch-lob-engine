"""Lookahead guards: features at t never depend on data after t; the
walk-forward split leaves a >= 2h gap; labels are strictly forward."""
import numpy as np

from ofi import evaluate as ev
from ofi import features as ft
from ofi.data import make_records

NS = 1_000_000_000


def random_book_stream(n, seed=0):
    rng = np.random.default_rng(seed)
    rows, bid, t = [], 1000, 0
    for _ in range(n):
        t += int(rng.integers(1, NS // 5))
        bid += int(rng.integers(-1, 2))
        rows.append({
            "ts": t,
            "bid_px": [(bid - k) * 100 for k in range(5)],
            "bid_sz": rng.integers(1, 500, 5).tolist(),
            "ask_px": [(bid + 1 + k) * 100 for k in range(5)],
            "ask_sz": rng.integers(1, 500, 5).tolist(),
            "signed_exec": int(rng.integers(-50, 51)),
        })
    return make_records(rows)


def test_features_unchanged_when_future_is_truncated_or_perturbed():
    rec = random_book_stream(3000)
    grid = ft.clock_grid(NS, int(rec["ts"][-1]) - NS, NS)
    full = ft.build_features(rec, grid, depth_window=10)
    for cut in (len(grid) // 4, len(grid) // 2, 3 * len(grid) // 4):
        t = grid[cut]
        keep = rec["ts"] <= t
        # (a) truncate everything after t
        trunc = ft.build_features(rec[keep], grid[: cut + 1], depth_window=10)
        # (b) replace the future with garbage
        noisy = rec.copy()
        noisy["bid_sz"][~keep] = 1
        noisy["ask_px"][~keep] += 700
        pert = ft.build_features(noisy, grid, depth_window=10)
        for k in ("OFI1", "OFI1_norm", "OFI_L3", "QI", "mid", "TI_norm", "depth", "spread"):
            np.testing.assert_array_equal(full[k][: cut + 1], trunc[k], err_msg=k)
            np.testing.assert_array_equal(full[k][: cut + 1], pert[k][: cut + 1], err_msg=k)


def test_state_index_is_last_row_at_or_before_t():
    ts = np.array([10, 20, 20, 30])
    np.testing.assert_array_equal(ft.state_index(ts, np.array([5, 10, 19, 20, 29, 30, 99])),
                                  [-1, 0, 0, 2, 2, 3, 3])


def test_walk_forward_purge_and_embargo():
    n, h = 1000, 7
    seen_test = set()
    for tr, te in ev.walk_forward_splits(n, folds=6, h=h):
        assert tr.max() + h < te.min() - h  # label span ends > h steps before test
        assert tr.max() < te.min()
        assert not seen_test & set(te.tolist())
        seen_test |= set(te.tolist())


def test_target_is_strictly_future():
    mid = np.arange(1.0, 11.0)
    y = ft.forward_return_bps(mid, 3)
    # changing mid at k must not change y at k' >= k (only earlier labels)
    mid2 = mid.copy()
    mid2[6] = 50.0
    y2 = ft.forward_return_bps(mid2, 3)
    changed = np.flatnonzero(~np.isclose(np.nan_to_num(y), np.nan_to_num(y2)))
    assert changed.tolist() == [3, 6]
