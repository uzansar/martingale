"""Pytest verification suite for Martingale Exchange Polars pipeline and Plotly dashboard."""

from __future__ import annotations

import os
import sys
from pathlib import Path

import polars as pl
import pytest

PYTHON_DIR = Path(__file__).resolve().parent
PROJECT_ROOT = PYTHON_DIR.parent
DATA_DIR = PROJECT_ROOT / "data" / "processed"

if str(PYTHON_DIR) not in sys.path:
    sys.path.insert(0, str(PYTHON_DIR))

from app import (  # noqa: E402
    build_benchmarks_figure,
    build_l2_depth_figure,
    build_price_tape_figure,
    build_spread_obi_figure,
    build_sweeps_figures,
    run_live_simulation,
)
from dashboard import create_dashboard_figure, export_dashboard_html  # noqa: E402
from data_pipeline import MartingaleDataPipeline  # noqa: E402


@pytest.fixture(scope="module")
def pipeline() -> MartingaleDataPipeline:
    required = [
        "sim_steps.csv",
        "sim_trades.csv",
        "sim_l2_depth.csv",
        "experiment_sweeps.csv",
        "benchmarks.json",
    ]
    missing = [name for name in required if not (DATA_DIR / name).exists()]
    if missing:
        pytest.fail(f"Missing required exported datasets in {DATA_DIR}: {missing}")
    return MartingaleDataPipeline(data_dir=DATA_DIR)


def test_polars_loads_steps_and_derives_microstructure_invariants(
    pipeline: MartingaleDataPipeline,
) -> None:
    steps = pipeline.load_steps()
    assert steps.height == 500
    for col in ("spread_bps", "microprice", "rolling_l1_obi", "rolling_mid_price", "time_ms"):
        assert col in steps.columns

    valid_bbo = steps.filter(pl.col("best_bid").is_not_null() & pl.col("best_ask").is_not_null())
    assert valid_bbo.height > 0
    assert (valid_bbo["best_ask"] >= valid_bbo["best_bid"]).all()
    assert (steps["l1_obi"] >= -1.0).all() and (steps["l1_obi"] <= 1.0).all()
    assert (valid_bbo["spread_bps"] >= 0.0).all()


def test_polars_loads_trades_and_l2_depth_profile(pipeline: MartingaleDataPipeline) -> None:
    trades = pipeline.load_trades()
    assert trades.height > 1000
    assert "running_vwap" in trades.columns
    assert trades["cum_volume"].is_sorted()
    assert (trades["running_vwap"] > 0.0).all()

    profile = pipeline.summarize_l2_depth_profile()
    assert profile.height == 5
    total_share = profile["share_of_book_liquidity"].sum()
    assert total_share == pytest.approx(1.0, abs=1e-6)


def test_polars_verifies_experiment_sweeps_and_benchmark_speedups(
    pipeline: MartingaleDataPipeline,
) -> None:
    sweeps = pipeline.load_experiment_sweeps()
    inst = sweeps.filter(pl.col("experiment") == "institutional_size").sort("sweep_value")
    assert inst["sweep_value"].to_list() == [100.0, 300.0, 750.0, 1500.0]
    slippages = inst["inst_slippage_bps"].to_list()
    assert all(b > a for a, b in zip(slippages, slippages[1:])), (
        f"Expected monotonic institutional slippage, got {slippages}"
    )

    bench = pipeline.load_benchmarks()
    assert bench.height == 8
    fast = bench.filter(pl.col("variant") == "FlatOrderBook + ObjectPool")
    assert fast.height == 4
    assert (fast["speedup"] > 0.0).all()
    assert fast["speedup"].is_finite().all()
    # Gate strict wall-clock speedup thresholds to avoid shared-runner VM noise in CI
    if os.environ.get("MARTINGALE_ASSERT_PERF") == "1":
        assert (fast["speedup"] > 1.25).all(), (
            f"Unexpected speedups: {fast['speedup'].to_list()}"
        )
        add_cancel_speedup = fast.filter(pl.col("workload") == "AddAndCancel")["speedup"].item()
        assert add_cancel_speedup > 2.5


def test_plotly_dashboard_builds_and_exports_html(
    pipeline: MartingaleDataPipeline, tmp_path: Path
) -> None:
    fig = create_dashboard_figure(pipeline)
    assert len(fig.data) >= 15

    html_out = tmp_path / "martingale_dashboard.html"
    exported = export_dashboard_html(data_dir=DATA_DIR, output_path=html_out)
    assert exported.exists()
    content = exported.read_text(encoding="utf-8")
    assert "Martingale Exchange" in content
    assert len(content) > 10_000


def test_streamlit_app_figure_builders_and_single_run_subprocess(
    pipeline: MartingaleDataPipeline,
) -> None:
    steps = pipeline.load_steps()
    trades = pipeline.load_trades()
    l2_profile = pipeline.summarize_l2_depth_profile()
    sweeps = pipeline.load_experiment_sweeps()
    bench = pipeline.load_benchmarks()

    assert len(build_price_tape_figure(steps, trades).data) >= 5
    assert len(build_spread_obi_figure(steps).data) == 2
    assert len(build_l2_depth_figure(l2_profile).data) == 2
    fig_inst, fig_spread, fig_mom = build_sweeps_figures(sweeps)
    assert len(fig_inst.data) == 3
    assert len(fig_spread.data) == 2
    assert len(fig_mom.data) == 2
    assert len(build_benchmarks_figure(bench).data) >= 5

    live_steps, live_trades, live_l2, live_summary = run_live_simulation(
        {
            "seed": 314,
            "steps": 150,
            "mm_half_spread": 2,
            "mm_skew_divisor": 50,
            "random_traders": 4,
            "momentum_traders": 2,
            "inst_side": "SELL",
            "inst_qty": 300,
            "inst_slice": 30,
        }
    )
    assert live_steps.height == 150
    assert live_trades.height > 20
    assert live_l2.height == 5
    assert live_summary.height == 1


def test_pipeline_handles_empty_and_all_null_csvs_and_empty_benchmarks(tmp_path: Path) -> None:
    (tmp_path / "sim_steps.csv").write_text(
        "step_index,timestamp_ns,reference_mid_price,best_bid,best_bid_qty,"
        "best_ask,best_ask_qty,mid_price,spread_ticks,l1_obi,trade_count,step_volume\n"
        "0,1000000,10000,,0,,0,,,0.0,0,0\n",
        encoding="utf-8",
    )
    (tmp_path / "sim_trades.csv").write_text(
        "trade_id,sequence_number,timestamp_ns,instrument_id,price,quantity,"
        "aggressor_side,buyer_order_id,seller_order_id\n",
        encoding="utf-8",
    )
    (tmp_path / "sim_l2_depth.csv").write_text(
        "md_sequence,timestamp_ns,instrument_id,side,level,price,quantity,order_count\n",
        encoding="utf-8",
    )
    (tmp_path / "experiment_sweeps.csv").write_text(
        "experiment,sweep_param,sweep_value,num_steps,trade_count,total_volume,"
        "mean_spread_ticks,mean_spread_bps,mean_l1_imbalance,mean_top3_imbalance,"
        "vwap,realized_volatility_bps,trades_per_second,volume_per_second,"
        "order_flow_imbalance,inst_executed_qty,inst_slippage_bps,"
        "inst_permanent_impact_bps,inst_temporary_impact_bps\n",
        encoding="utf-8",
    )
    (tmp_path / "benchmarks.json").write_text('{"benchmarks": []}', encoding="utf-8")

    p = MartingaleDataPipeline(data_dir=tmp_path)
    steps = p.load_steps()
    assert steps.height == 1
    assert steps["spread_bps"].null_count() == 1
    assert p.load_trades().is_empty()
    assert p.load_l2_depth().is_empty()
    assert p.summarize_l2_depth_profile().is_empty()
    assert p.load_experiment_sweeps().is_empty()
    bench = p.load_benchmarks()
    assert bench.is_empty()
    assert "speedup" in bench.columns

    # Explicit total_snapshots denominator accounts for empty-book snapshots
    l2_nonempty = pl.DataFrame(
        {
            "md_sequence": [1, 1],
            "timestamp_ns": [1_000_000, 1_000_000],
            "instrument_id": [1, 1],
            "side": ["BUY", "SELL"],
            "level": [0, 0],
            "price": [9999.0, 10001.0],
            "quantity": [100, 100],
            "order_count": [1, 1],
            "time_ms": [1.0, 1.0],
        }
    )
    profile = p.summarize_l2_depth_profile(l2_df=l2_nonempty, total_snapshots=4)
    assert profile["mean_bid_qty"].item() == pytest.approx(25.0)
    assert profile["mean_ask_qty"].item() == pytest.approx(25.0)


def test_benchmark_figures_align_shuffled_workloads_and_include_stl_p99(tmp_path: Path) -> None:
    import json

    # Copy baseline CSVs and write a shuffled benchmarks.json where FlatOrderBook rows are reversed
    for name in ("sim_steps.csv", "sim_trades.csv", "sim_l2_depth.csv", "experiment_sweeps.csv"):
        (tmp_path / name).write_text((DATA_DIR / name).read_text(encoding="utf-8"), encoding="utf-8")

    shuffled_benchmarks = {
        "benchmarks": [
            {"name": "BM_OrderBook_AddAndCancel", "iterations": 1, "items_per_second": 20e6, "P50_ns": 50.0, "P99_ns": 90.0},
            {"name": "BM_FastMatchingEngine_MixedWorkload_10k", "iterations": 1, "items_per_second": 12e6, "P50_ns": 70.0, "P99_ns": 120.0},
            {"name": "BM_MatchingEngine_RestingLimitOrders", "iterations": 1, "items_per_second": 10e6, "P50_ns": 80.0, "P99_ns": 140.0},
            {"name": "BM_FastMatchingEngine_CrossingLimitOrders", "iterations": 1, "items_per_second": 24e6, "P50_ns": 35.0, "P99_ns": 65.0},
            {"name": "BM_MatchingEngine_CrossingLimitOrders", "iterations": 1, "items_per_second": 12e6, "P50_ns": 75.0, "P99_ns": 130.0},
            {"name": "BM_FastMatchingEngine_RestingLimitOrders", "iterations": 1, "items_per_second": 20e6, "P50_ns": 40.0, "P99_ns": 70.0},
            {"name": "BM_MatchingEngine_MixedWorkload_10k", "iterations": 1, "items_per_second": 8e6, "P50_ns": 110.0, "P99_ns": 190.0},
            {"name": "BM_FlatOrderBook_AddAndCancel", "iterations": 1, "items_per_second": 80e6, "P50_ns": 25.0, "P99_ns": 40.0},
        ]
    }
    (tmp_path / "benchmarks.json").write_text(json.dumps(shuffled_benchmarks), encoding="utf-8")

    p = MartingaleDataPipeline(data_dir=tmp_path)
    bench_df = p.load_benchmarks()

    app_fig = build_benchmarks_figure(bench_df)
    app_traces = {t.name: t for t in app_fig.data}
    assert "STL P99 (ns)" in app_traces
    assert list(app_traces["FlatOrderBook P50 (ns)"].x) == [
        "AddAndCancel",
        "RestingLimitOrders",
        "CrossingLimitOrders",
        "MixedWorkload_10k",
    ]
    assert list(app_traces["FlatOrderBook P50 (ns)"].y) == [25.0, 40.0, 35.0, 70.0]
    assert list(app_traces["STL P99 (ns)"].y) == [90.0, 140.0, 130.0, 190.0]

    dash_fig = create_dashboard_figure(p)
    dash_traces = {t.name: t for t in dash_fig.data}
    assert "STL P99 (ns)" in dash_traces
    assert list(dash_traces["FlatOrderBook P50 (ns)"].y) == [25.0, 40.0, 35.0, 70.0]


def test_resolve_engine_command_wraps_wsl_env_bin_and_package_imports(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    import os
    import python.app as pkg_app
    import python.dashboard as pkg_dashboard
    import python.data_pipeline as pkg_pipeline

    assert pkg_app.MartingaleDataPipeline is pkg_pipeline.MartingaleDataPipeline
    assert pkg_dashboard.MartingaleDataPipeline is pkg_pipeline.MartingaleDataPipeline

    monkeypatch.setenv("MARTINGALE_EXPERIMENTS_BIN", "/mnt/c/tmp/martingale_experiments")
    if os.name == "nt":
        cmd, use_wsl = pkg_app.resolve_engine_command()
        assert cmd == ["wsl", "-e", "/mnt/c/tmp/martingale_experiments"]
        assert use_wsl is True
