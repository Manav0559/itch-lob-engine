"""Walk-forward out-of-sample evaluation, block-bootstrap CIs, Holm/Bonferroni."""
from __future__ import annotations

import math
from dataclasses import dataclass

import numpy as np


# ---------------------------------------------------------------- splits

def walk_forward_splits(n: int, folds: int, h: int):
    """Expanding-window splits over n time-ordered samples.

    Yields (train_idx, test_idx) for test folds 1..folds-1. A training sample i
    has a label that looks h steps ahead (uses rows up to i + h), so it is
    purged unless i + h < first_test - h, i.e. i < first_test - 2h: the label
    span h plus an embargo of another h samples between the last label any
    training row can see and the first test row.
    """
    edges = np.linspace(0, n, folds + 1).astype(int)
    for k in range(1, folds):
        first_test, end_test = edges[k], edges[k + 1]
        train_end = max(0, first_test - 2 * h)
        yield np.arange(0, train_end), np.arange(first_test, end_test)


# ---------------------------------------------------------------- models

@dataclass
class LinearModel:
    """OLS (alpha=0) or ridge on train-standardised, train-winsorised features."""

    alpha: float = 0.0
    winsor: tuple[float, float] = (0.005, 0.995)

    def fit(self, X: np.ndarray, y: np.ndarray) -> "LinearModel":
        self.lo = np.nanquantile(X, self.winsor[0], axis=0)
        self.hi = np.nanquantile(X, self.winsor[1], axis=0)
        Z = np.clip(X, self.lo, self.hi)
        self.mu, self.sd = Z.mean(axis=0), Z.std(axis=0)
        self.sd[self.sd == 0] = 1.0
        Z = (Z - self.mu) / self.sd
        self.b0 = y.mean()
        A = Z.T @ Z + self.alpha * np.eye(Z.shape[1])
        self.beta = np.linalg.solve(A, Z.T @ (y - self.b0))
        return self

    def predict(self, X: np.ndarray) -> np.ndarray:
        Z = (np.clip(X, self.lo, self.hi) - self.mu) / self.sd
        return self.b0 + Z @ self.beta


# ---------------------------------------------------------------- metrics

def r2_oos(y: np.ndarray, yhat: np.ndarray) -> float:
    """1 - SSE/sum(y^2): out-of-sample R^2 against the zero forecast (the
    natural benchmark for returns; a mean forecast would itself be estimated)."""
    return float(1.0 - np.sum((y - yhat) ** 2) / np.sum(y**2))


def hit_rate(y: np.ndarray, yhat: np.ndarray) -> float:
    """Sign agreement on samples where both the target and forecast are nonzero."""
    m = (y != 0) & (yhat != 0)
    return float(np.mean(np.sign(y[m]) == np.sign(yhat[m]))) if m.any() else float("nan")


def rank(x: np.ndarray) -> np.ndarray:
    """Average ranks (ties share their mean rank)."""
    order = np.argsort(x, kind="mergesort")
    xs = x[order]
    r = np.empty(len(x), dtype=np.float64)
    n = len(x)
    # vectorised tie handling
    starts = np.flatnonzero(np.concatenate(([True], xs[1:] != xs[:-1])))
    ends = np.concatenate((starts[1:], [n]))
    avg = (starts + ends - 1) / 2.0
    r[order] = np.repeat(avg, ends - starts)
    return r


def corr(a: np.ndarray, b: np.ndarray) -> float:
    a = a - a.mean()
    b = b - b.mean()
    d = math.sqrt(float(a @ a) * float(b @ b))
    return float(a @ b / d) if d > 0 else float("nan")


def ic(y: np.ndarray, yhat: np.ndarray) -> float:
    """Spearman rank IC."""
    return corr(rank(yhat), rank(y))


# ---------------------------------------------------------------- bootstrap

def block_indices(n: int, block: int, rng: np.random.Generator) -> np.ndarray:
    """One circular-block-bootstrap resample of range(n)."""
    nb = int(math.ceil(n / block))
    starts = rng.integers(0, n, size=nb)
    return ((starts[:, None] + np.arange(block)[None, :]) % n).ravel()[:n]


def bootstrap_metrics(y, yhat, block: int, reps: int, rng, yhat_alt=None) -> dict[str, np.ndarray]:
    """Bootstrap distributions of R2_oos, hit rate and IC.

    Blocks are contiguous in time and much longer than the label overlap
    (block >= 10h by config), so the serial dependence that overlapping
    h-step targets create is preserved inside blocks. IC replicates reuse the
    full-sample ranks (Pearson correlation of resampled rank pairs), a
    standard fast approximation to re-ranking each replicate.
    """
    ry, rf = rank(y), rank(yhat)
    out = {"r2": np.empty(reps), "hit": np.empty(reps), "ic": np.empty(reps), "r2_alt": np.empty(reps)}
    for b in range(reps):
        ix = block_indices(len(y), block, rng)
        out["r2"][b] = r2_oos(y[ix], yhat[ix])
        out["r2_alt"][b] = r2_oos(y[ix], yhat_alt[ix]) if yhat_alt is not None else np.nan
        out["hit"][b] = hit_rate(y[ix], yhat[ix])
        out["ic"][b] = corr(rf[ix], ry[ix])
    return out


def normal_two_sided_p(est: float, se: float) -> float:
    if not np.isfinite(se) or se <= 0:
        return float("nan")
    z = abs(est) / se
    return float(math.erfc(z / math.sqrt(2.0)))


# ---------------------------------------------------------------- multiple testing

def holm(p: np.ndarray) -> np.ndarray:
    """Holm step-down adjusted p-values (FWER control, any dependence)."""
    p = np.asarray(p, dtype=np.float64)
    m = len(p)
    order = np.argsort(p)
    adj = np.empty(m)
    running = 0.0
    for rank_i, j in enumerate(order):
        running = max(running, min(1.0, (m - rank_i) * p[j]))
        adj[j] = running
    return adj


def bonferroni(p: np.ndarray) -> np.ndarray:
    return np.minimum(1.0, np.asarray(p) * len(p))
