"""Regenerates every table and figure in research/results/ from the exported
snapshot files. Usage: python -m ofi.run <export_dir> <results_dir> [config.json]
"""
from __future__ import annotations

import hashlib
import json
import platform
import sys
import time
from pathlib import Path

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402
import numpy as np  # noqa: E402
import pandas as pd  # noqa: E402

from . import evaluate as ev  # noqa: E402
from . import features as ft  # noqa: E402
from .data import NS, hms_to_ns, load_manifest, load_symbol  # noqa: E402
from .strategy import simulate  # noqa: E402

MODEL_COLS = {
    "OFI1": ["OFI1"],
    "OFI1_norm": ["OFI1_norm"],
    "MLOFI5": [f"OFI_L{m}" for m in range(1, 6)],
    "QI": ["QI"],
    "TI_norm": ["TI_norm"],
    "OFI1_norm+QI": ["OFI1_norm", "QI"],
}


def grid_for(spec: dict, rec, start: int, end: int) -> tuple[np.ndarray, int]:
    if spec["kind"] == "clock":
        return ft.clock_grid(start, end, spec["step_s"] * NS), spec["step_s"]
    return ft.event_grid(rec["ts"], start, end, spec["step_events"]), 0


def oos_forecasts(F, cols, y, folds, h, alpha, winsor, entry_q=None):
    """Walk-forward OOS forecasts on the full grid (NaN outside test folds).

    Splits are made on the *unfiltered* grid index so the 2h purge is exact in
    grid steps; rows with any missing feature/target are then dropped from
    each side. Also returns, per test row, the entry threshold = entry_q
    quantile of |in-sample fitted forecast| on that fold's training rows.
    """
    X = np.column_stack([F[c] for c in cols])
    good = np.isfinite(X).all(axis=1) & np.isfinite(y)
    yhat = np.full(len(y), np.nan)
    thr = np.full(len(y), np.nan)
    b0 = np.full(len(y), np.nan)
    for tr, te in ev.walk_forward_splits(len(y), folds, h):
        tr, te = tr[good[tr]], te[good[te]]
        if len(tr) < 200 or len(te) == 0:
            continue
        model = ev.LinearModel(alpha=alpha if len(cols) > 2 else 0.0, winsor=winsor).fit(X[tr], y[tr])
        yhat[te] = model.predict(X[te])
        b0[te] = model.b0
        if entry_q is not None:
            thr[te] = np.quantile(np.abs(model.predict(X[tr])), entry_q)
    return yhat, thr, b0


def main(export_dir: str, results_dir: str, config_path: str) -> None:
    t_start = time.time()
    cfg = json.loads(Path(config_path).read_text())
    out = Path(results_dir)
    out.mkdir(parents=True, exist_ok=True)
    start, end = hms_to_ns(cfg["session_start"]), hms_to_ns(cfg["session_end"])
    folds = cfg["walk_forward"]["folds"]
    alpha = cfg["ridge_alpha"]
    winsor = tuple(cfg["winsor_quantiles"])
    bs = cfg["bootstrap"]
    strat = cfg["strategy"]

    pred_rows, contemp_rows, strat_rows, impact_rows, data_rows = [], [], [], [], []
    contemp_plot = {}

    for si, sym in enumerate(cfg["symbols"]):
        rec = load_symbol(export_dir, sym)
        rec = np.asarray(rec[(rec["ts"] >= start - 600 * NS) & (rec["ts"] <= end + 600 * NS)])
        sess = rec[(rec["ts"] >= start) & (rec["ts"] <= end)]
        mid_s = ft.mid_price(sess)
        spr_s = ft.spread(sess)
        data_rows.append({
            "symbol": sym,
            "book_rows_in_session": len(sess),
            "mean_mid_usd": float(np.nanmean(mid_s)),
            "mean_spread_usd": float(np.nanmean(spr_s)),
            "pct_time_rows_one_tick_spread": float(np.nanmean(np.isclose(spr_s, 0.01))),
            "mean_half_spread_bps": float(np.nanmean(spr_s / 2 / mid_s * 1e4)),
            "mean_L1_depth_shares": float(np.mean((sess["bid_sz"][:, 0] + sess["ask_sz"][:, 0].astype(float)) / 2)),
            "pct_rows_locked_crossed_or_onesided": float(np.mean(~np.isfinite(mid_s))),
        })

        for gi, (sname, spec) in enumerate(cfg["samplings"].items()):
            grid, step_s = grid_for(spec, rec, start, end)
            window = max(1, cfg["depth_norm_window_s"] // step_s) if step_s else 30
            F = ft.build_features(rec, grid, window)
            mid = F["mid"]

            # --- contemporaneous replication (not a forecast; CKS-style)
            yc = ft.backward_return_bps(mid)
            for model in ("OFI1", "OFI1_norm"):
                yhat, _, _ = oos_forecasts(F, MODEL_COLS[model], yc, folds, 1, alpha, winsor)
                m = np.isfinite(yhat) & np.isfinite(yc)
                contemp_rows.append({
                    "symbol": sym, "sampling": sname, "model": model, "n_oos": int(m.sum()),
                    "r2_oos": ev.r2_oos(yc[m], yhat[m]), "ic": ev.ic(yc[m], yhat[m]),
                })
            if sname == "clock_10s":
                contemp_plot[sym] = (F["OFI1_norm"], yc / 1e4 * mid / 0.01)  # move in ticks

                # --- price impact vs depth, ~30-min windows (CKS Sec. 4)
                edges = np.linspace(start, end, 13)
                ofi, dmid = F["OFI1"], np.concatenate(([np.nan], np.diff(mid)))
                for a, b in zip(edges[:-1], edges[1:]):
                    w = (grid > a) & (grid <= b) & np.isfinite(ofi) & np.isfinite(dmid)
                    x, yy = ofi[w], dmid[w]
                    if len(x) < 30 or np.var(x) == 0:
                        continue
                    beta = float(np.cov(x, yy)[0, 1] / np.var(x, ddof=1))
                    impact_rows.append({
                        "symbol": sym, "window_start_ns": int(a), "beta_usd_per_share": beta,
                        "mean_L1_depth": float(np.nanmean(F["depth"][w])), "n": int(w.sum()),
                    })

            # --- predictive grid (the hypotheses we count)
            for h in spec["horizons"]:
                y = ft.forward_return_bps(mid, h)
                for mi, model in enumerate(cfg["models"]):
                    want_thr = (sname == strat["sampling"] and model == strat["model"] and h in strat["horizons"])
                    yhat, thr, b0 = oos_forecasts(
                        F, MODEL_COLS[model], y, folds, h, alpha, winsor,
                        strat["entry_quantile_of_train_abs_forecast"] if want_thr else None,
                    )
                    m = np.isfinite(yhat) & np.isfinite(y)
                    yy, ff = y[m], yhat[m]
                    block = max(bs["block_min"], bs["block_per_horizon"] * h)
                    # Post-hoc diagnostic (added after the first run, see README):
                    # the same fitted slope without the training-window intercept.
                    # Ranks are unchanged, so IC and the tested p-values are identical.
                    ff0 = ff - b0[m]
                    # One independent, seeded stream per configuration: adding or
                    # removing an output elsewhere never shifts these CIs.
                    rng = np.random.default_rng([bs["seed"], si, gi, h, mi])
                    dist = ev.bootstrap_metrics(yy, ff, block, bs["replicates"], rng, yhat_alt=ff0)
                    row = {
                        "symbol": sym, "sampling": sname, "horizon_steps": h, "model": model,
                        "n_oos": int(m.sum()), "frac_target_zero": float(np.mean(yy == 0)),
                        "r2_oos": ev.r2_oos(yy, ff), "hit": ev.hit_rate(yy, ff), "ic": ev.ic(yy, ff),
                        "block": block,
                        "r2_oos_noint_posthoc": ev.r2_oos(yy, ff0), "hit_noint_posthoc": ev.hit_rate(yy, ff0),
                    }
                    for k in ("r2", "hit", "ic", "r2_alt"):
                        lo, hi = np.nanpercentile(dist[k], [2.5, 97.5])
                        row[f"{k}_lo"], row[f"{k}_hi"] = float(lo), float(hi)
                    row["ic_se"] = float(np.nanstd(dist["ic"], ddof=1))
                    row["p_ic"] = ev.normal_two_sided_p(row["ic"], row["ic_se"])
                    pred_rows.append(row)

                    if want_thr:
                        for li, (label, use_thr) in enumerate((("every_slot", np.zeros_like(thr)), ("top_decile", thr))):
                            use_thr = np.where(np.isfinite(yhat), use_thr, np.nan)
                            tr = simulate(yhat, use_thr, h, mid, F["bid1"], F["ask1"],
                                          strat["access_fee_usd_per_share"],
                                          strat["sec_section31_usd_per_million_sold"])
                            srow = {"symbol": sym, "horizon_steps": h, "entry": label, "n_trades": len(tr["gross_bps"])}
                            for ki, k in enumerate(("gross_bps", "net_ex_fees_bps", "net_bps", "half_spread_bps")):
                                v = tr[k]
                                srow[f"mean_{k}"] = float(v.mean()) if len(v) else float("nan")
                                if k != "half_spread_bps" and len(v) > 20:
                                    rng = np.random.default_rng([bs["seed"], si, h, li, ki, 1])
                                    reps = [v[ev.block_indices(len(v), 10, rng)].mean() for _ in range(bs["replicates"])]
                                    srow[f"{k}_lo"], srow[f"{k}_hi"] = (float(x) for x in np.percentile(reps, [2.5, 97.5]))
                            strat_rows.append(srow)
        del rec, sess

    pred = pd.DataFrame(pred_rows)
    pred["p_holm"] = ev.holm(pred["p_ic"].fillna(1.0).to_numpy())
    pred["p_bonferroni"] = ev.bonferroni(pred["p_ic"].fillna(1.0).to_numpy())
    pred["sig_holm_5pct"] = pred["p_holm"] < cfg["alpha"]
    contemp = pd.DataFrame(contemp_rows)
    strat_df = pd.DataFrame(strat_rows)
    impact = pd.DataFrame(impact_rows)
    data_df = pd.DataFrame(data_rows)
    manifest = load_manifest(export_dir)
    mrows = {r["symbol"]: r for r in manifest["symbols"]}
    for k in ("messages", "rows", "unknown_refs"):
        data_df[f"export_{k}"] = [mrows[s_][k] for s_ in data_df["symbol"]]
    (out / "export_manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")

    pred.to_csv(out / "predictive.csv", index=False, float_format="%.6g")
    contemp.to_csv(out / "contemporaneous.csv", index=False, float_format="%.6g")
    strat_df.to_csv(out / "strategy.csv", index=False, float_format="%.6g")
    impact.to_csv(out / "impact_vs_depth.csv", index=False, float_format="%.6g")
    data_df.to_csv(out / "data_summary.csv", index=False, float_format="%.6g")

    impact_fit = fit_impact_depth(impact)
    write_summary(out, cfg, pred, contemp, strat_df, impact_fit, data_df)
    make_figures(out, cfg, pred, contemp_plot, strat_df, impact)

    meta = {
        "source_file": manifest["source"],
        "frames_in_day_file": manifest["frames"],
        "export_elapsed_s": manifest.get("elapsed_s"),
        "config_sha256": hashlib.sha256(Path(config_path).read_bytes()).hexdigest(),
        "n_predictive_configurations": int(len(pred)),
        "n_contemporaneous_configurations": int(len(contemp)),
        "python": platform.python_version(),
        "numpy": np.__version__,
        "pandas": pd.__version__,
        "runtime_s": round(time.time() - t_start, 1),
    }
    (out / "run_meta.json").write_text(json.dumps(meta, indent=2) + "\n")
    print(json.dumps(meta, indent=2))


def fit_impact_depth(impact: pd.DataFrame) -> dict:
    """Pooled log(beta) = c_sym - lambda * log(depth): within-symbol slope."""
    d = impact[(impact["beta_usd_per_share"] > 0) & (impact["mean_L1_depth"] > 0)].copy()
    d["lb"], d["ld"] = np.log(d["beta_usd_per_share"]), np.log(d["mean_L1_depth"])
    d["lb"] -= d.groupby("symbol")["lb"].transform("mean")
    d["ld"] -= d.groupby("symbol")["ld"].transform("mean")
    x, y = d["ld"].to_numpy(), d["lb"].to_numpy()
    slope = float(x @ y / (x @ x))
    resid = y - slope * x
    dof = len(x) - 1 - d["symbol"].nunique()
    se = float(np.sqrt(resid @ resid / dof / (x @ x)))
    # cross-section: per-symbol mean log beta vs mean log depth
    g = impact[impact["beta_usd_per_share"] > 0].groupby("symbol").agg(
        lb=("beta_usd_per_share", lambda s: np.log(s).mean()), ld=("mean_L1_depth", lambda s: np.log(s).mean()))
    cs = float(np.polyfit(g["ld"], g["lb"], 1)[0])
    return {"within_slope": slope, "within_se": se, "n_windows": int(len(x)),
            "cross_section_slope": cs, "n_symbols": int(len(g))}


def fmt_ci(v, lo, hi, nd=3, pct=False):
    if pct:
        return f"{100 * v:.1f}% [{100 * lo:.1f}, {100 * hi:.1f}]"
    return f"{v:.{nd}f} [{lo:.{nd}f}, {hi:.{nd}f}]"


def write_summary(out, cfg, pred, contemp, strat_df, imp, data_df):
    L = []
    L.append("# Results (auto-generated by `make -C research analyze`; do not edit)\n")
    L.append(f"Day: {cfg['day']}  |  session {cfg['session_start']}-{cfg['session_end']} ET  |  "
             f"symbols: {', '.join(cfg['symbols'])}\n")
    L.append("## Data\n")
    L.append(data_df.to_markdown(index=False, floatfmt=".4g") + "\n")
    L.append("## Contemporaneous fit (replication of Cont-Kukanov-Stoikov; OOS walk-forward R^2)\n")
    pv = contemp.pivot_table(index=["sampling", "model"], columns="symbol", values="r2_oos")
    L.append(pv.to_markdown(floatfmt=".3f") + "\n")
    n = len(pred)
    nsig = int(pred["sig_holm_5pct"].sum())
    L.append(f"## Predictive results: {n} configurations tested "
             f"({len(cfg['symbols'])} symbols x 3 samplings x 3 horizons x {len(cfg['models'])} models)\n")
    L.append(f"Significant after Holm (FWER 5%): **{nsig} / {n}**; "
             f"after Bonferroni: {int((pred['p_bonferroni'] < cfg['alpha']).sum())} / {n}. "
             f"Positive OOS R^2 point estimates: {int((pred['r2_oos'] > 0).sum())} / {n}; "
             f"positive with CI excluding 0: {int((pred['r2_lo'] > 0).sum())} / {n}.\n")
    by_model = pred.groupby("model")["sig_holm_5pct"].agg(["sum", "count"]).rename(
        columns={"sum": "holm_survivors", "count": "tested"})
    L.append("Holm survivors by model:\n")
    L.append(by_model.to_markdown() + "\n")
    by_h = pred.groupby(["sampling", "horizon_steps"])["sig_holm_5pct"].agg(["sum", "count"]).rename(
        columns={"sum": "holm_survivors", "count": "tested"})
    L.append("Holm survivors by sampling x horizon:\n")
    L.append(by_h.to_markdown() + "\n")
    L.append("### Headline model (OFI1_norm+QI), every symbol x sampling x horizon\n")
    h = pred[pred["model"] == "OFI1_norm+QI"].copy()
    h["R2_oos % [95% CI]"] = [fmt_ci(a * 100, b * 100, c * 100, 2) for a, b, c in zip(h.r2_oos, h.r2_lo, h.r2_hi)]
    h["IC [95% CI]"] = [fmt_ci(a, b, c) for a, b, c in zip(h.ic, h.ic_lo, h.ic_hi)]
    h["hit [95% CI]"] = [fmt_ci(a, b, c, pct=True) for a, b, c in zip(h.hit, h.hit_lo, h.hit_hi)]
    L.append(h[["symbol", "sampling", "horizon_steps", "n_oos", "R2_oos % [95% CI]", "IC [95% CI]",
                "hit [95% CI]", "p_holm"]].to_markdown(index=False, floatfmt=".3g") + "\n")
    L.append("### Post-hoc: the same headline forecasts without the training-window intercept\n")
    L.append("Added after the first run showed long-horizon R^2 dominated by extrapolated intraday drift. "
             "IC (and therefore every p-value above) is unchanged; only R^2/hit move.\n")
    h["R2_oos_noint % [95% CI]"] = [fmt_ci(a * 100, b * 100, c * 100, 2) for a, b, c in
                                    zip(h.r2_oos_noint_posthoc, h.r2_alt_lo, h.r2_alt_hi)]
    L.append(h[["symbol", "sampling", "horizon_steps", "R2_oos % [95% CI]", "R2_oos_noint % [95% CI]"]]
             .to_markdown(index=False) + "\n")
    L.append(f"Positive no-intercept R^2 with CI excluding 0 (all models): "
             f"{int((pred['r2_alt_lo'] > 0).sum())} / {n}.\n")
    L.append("### Model comparison: median OOS R^2 (%) and median IC across symbols\n")
    agg = pred.groupby(["sampling", "horizon_steps", "model"]).agg(
        med_r2_pct=("r2_oos", lambda s: 100 * s.median()),
        med_r2_noint_pct=("r2_oos_noint_posthoc", lambda s: 100 * s.median()), med_ic=("ic", "median"),
        n_sig_holm=("sig_holm_5pct", "sum")).reset_index()
    L.append(agg.to_markdown(index=False, floatfmt=".3f") + "\n")
    L.append("## Naive strategy after costs (clock_1s, OFI1_norm+QI, taker both legs, zero latency)\n")
    s = strat_df.copy()
    s["gross bps/trade [95% CI]"] = [fmt_ci(a, b, c, 2) for a, b, c in zip(s.mean_gross_bps, s.gross_bps_lo, s.gross_bps_hi)]
    s["spread-only net [95% CI]"] = [fmt_ci(a, b, c, 2) for a, b, c in
                                     zip(s.mean_net_ex_fees_bps, s.net_ex_fees_bps_lo, s.net_ex_fees_bps_hi)]
    s["net bps/trade [95% CI]"] = [fmt_ci(a, b, c, 2) for a, b, c in zip(s.mean_net_bps, s.net_bps_lo, s.net_bps_hi)]
    L.append(f"Configurations with net CI entirely below 0: {int((s.net_bps_hi < 0).sum())} / {len(s)}; "
             f"spread-only (no fees) CI entirely below 0: {int((s.net_ex_fees_bps_hi < 0).sum())} / {len(s)}; "
             f"max mean gross: {s.mean_gross_bps.max():.2f} bp; max mean spread-only net: "
             f"{s.mean_net_ex_fees_bps.max():.2f} bp.\n")
    L.append(s[["symbol", "horizon_steps", "entry", "n_trades", "gross bps/trade [95% CI]",
                "spread-only net [95% CI]", "net bps/trade [95% CI]", "mean_half_spread_bps"]].to_markdown(index=False, floatfmt=".2f") + "\n")
    L.append("## Price impact vs depth (10s buckets, ~32-min windows)\n")
    L.append(f"Within-symbol slope of log(beta) on log(mean L1 depth): **{imp['within_slope']:.2f} "
             f"(SE {imp['within_se']:.2f}, {imp['n_windows']} windows)**; cross-sectional slope across "
             f"{imp['n_symbols']} symbols: {imp['cross_section_slope']:.2f}. CKS predict about -1.\n")
    (out / "summary.md").write_text("\n".join(L))


def make_figures(out, cfg, pred, contemp_plot, strat_df, impact):
    syms = cfg["symbols"]
    # 1. contemporaneous binned scatter
    fig, axes = plt.subplots(2, 3, figsize=(12, 7), sharey=False)
    for ax, sym in zip(axes.ravel(), syms):
        x, y = contemp_plot[sym]
        m = np.isfinite(x) & np.isfinite(y)
        x, y = x[m], y[m]
        q = np.quantile(x, np.linspace(0.01, 0.99, 31))
        b = np.digitize(x, q)
        xs = [x[b == k].mean() for k in range(1, len(q)) if (b == k).any()]
        ys = [y[b == k].mean() for k in range(1, len(q)) if (b == k).any()]
        ax.scatter(x, y, s=2, alpha=0.08, color="#9aa7b8")
        ax.plot(xs, ys, "o-", color="#1f4e79", ms=3)
        ax.set_xlim(q[0], q[-1])
        ax.set_ylim(np.quantile(y, 0.005), np.quantile(y, 0.995))
        ax.set_title(sym)
        ax.set_xlabel("OFI1 / avg L1 depth (10s)")
        ax.set_ylabel("mid change (ticks, same 10s)")
    fig.suptitle("Contemporaneous: OFI explains the same-interval mid move (binned means in blue)")
    fig.tight_layout()
    fig.savefig(out / "fig_contemporaneous.png", dpi=120)
    plt.close(fig)

    # 2. OOS IC with CIs, headline model
    fig, axes = plt.subplots(1, 3, figsize=(13, 4), sharey=True)
    h = pred[pred["model"] == "OFI1_norm+QI"]
    for ax, (sname, spec) in zip(axes, cfg["samplings"].items()):
        for j, sym in enumerate(syms):
            d = h[(h["sampling"] == sname) & (h["symbol"] == sym)].sort_values("horizon_steps")
            xs = np.arange(len(d)) + (j - 2.5) * 0.08
            ax.errorbar(xs, d["ic"], yerr=[d["ic"] - d["ic_lo"], d["ic_hi"] - d["ic"]], fmt="o", ms=4,
                        capsize=2, label=sym)
        ax.axhline(0, color="k", lw=0.8)
        ax.set_xticks(range(len(spec["horizons"])))
        ax.set_xticklabels([f"h={x}" for x in spec["horizons"]])
        ax.set_title(sname)
    axes[0].set_ylabel("OOS rank IC (95% block-bootstrap CI)")
    axes[-1].legend(fontsize=8)
    fig.suptitle("Predictive: out-of-sample IC of OFI1_norm+QI by horizon")
    fig.tight_layout()
    fig.savefig(out / "fig_oos_ic.png", dpi=120)
    plt.close(fig)

    # 3. gross vs net
    s = strat_df[strat_df["entry"] == "top_decile"]
    hs = sorted(s["horizon_steps"].unique())
    fig, axes = plt.subplots(1, len(hs), figsize=(4.2 * len(hs), 4), sharey=False)
    for ax, hh in zip(np.atleast_1d(axes), hs):
        d = s[s["horizon_steps"] == hh].set_index("symbol").reindex(syms)
        xx = np.arange(len(syms))
        ax.bar(xx - 0.2, d["mean_gross_bps"], 0.4, label="gross (mid-to-mid)", color="#1f4e79")
        ax.bar(xx + 0.2, d["mean_net_bps"], 0.4, label="net (taker + fees)", color="#c0504d")
        ax.axhline(0, color="k", lw=0.8)
        ax.set_xticks(xx)
        ax.set_xticklabels(syms, fontsize=8)
        ax.set_title(f"h = {hh}s, top-decile signals")
        ax.set_ylabel("bps per trade")
    np.atleast_1d(axes)[0].legend(fontsize=8)
    fig.tight_layout()
    fig.savefig(out / "fig_costs.png", dpi=120)
    plt.close(fig)

    # 4. impact vs depth
    fig, ax = plt.subplots(figsize=(6, 4.5))
    for sym in syms:
        d = impact[(impact["symbol"] == sym) & (impact["beta_usd_per_share"] > 0)]
        ax.loglog(d["mean_L1_depth"], d["beta_usd_per_share"], "o", ms=4, label=sym)
    xx = np.logspace(np.log10(impact["mean_L1_depth"].min()), np.log10(impact["mean_L1_depth"].max()), 10)
    ax.loglog(xx, 0.01 / xx * np.median(impact["beta_usd_per_share"] * impact["mean_L1_depth"] / 0.01), "k--",
              lw=1, label="slope -1 (beta ~ 1/depth)")
    ax.set_xlabel("mean L1 depth (shares)")
    ax.set_ylabel("price impact beta ($ per share of OFI)")
    ax.legend(fontsize=7)
    fig.tight_layout()
    fig.savefig(out / "fig_impact_vs_depth.png", dpi=120)
    plt.close(fig)


if __name__ == "__main__":
    a = sys.argv[1:]
    main(a[0], a[1], a[2] if len(a) > 2 else str(Path(__file__).resolve().parents[1] / "config.json"))
