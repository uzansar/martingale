# AGENTS.md — Martingale Exchange Context Guide

Comprehensive architectural, operational, and verification context for AI coding agents working in **Martingale Exchange**.

---

## 1. Project Overview & Endpoints

- **Repository:** `https://github.com/uzansar/martingale` (default branch: `main`, license/ownership: `uzansar`)
- **Live Deployed App:** `https://martingale-exchange.onrender.com/` (Render Docker Blueprint via `render.yaml`, auto-deploys on `main`)
- **GitHub Wiki:** `https://github.com/uzansar/martingale/wiki` (`Home`, `Architecture-Overview`, `Engineering-Decision-Log-(ADRs)`, `Performance-and-Benchmarking-Log`, `Market-Microstructure-Research`)
- **Purpose:** Deterministic **C++20** electronic exchange core (fixed-point limit order book, price-time priority matching engine, templatized gateway, binary event journal + replay, decoupled market data feed, pooled flat-book optimization, persistent NDJSON exchange daemon, agent-based market simulator, and quantitative microstructure analyzer) paired with a **FastAPI WebSocket gateway (`server/`)**, **dark live paper-trading terminal (`web/`)**, and **Python 3.12 (`Polars` + `Plotly` + `Streamlit`)** analytics dashboard.
- **Milestones Status:** All **6 / 6 Milestones** (`#1`–`#24`) are completed and closed, plus **Track C (Phases 0–4)** live interactive paper-trading terminal, FastAPI WebSocket bridge, and Docker/Render deployment (`#25`–`#34` open for review).

---

## 2. Repository & Symbol Map

### C++20 Core (`include/martingale/` — `martingale_core` `INTERFACE` target in `CMakeLists.txt`)
All engine components live in `namespace martingale`:

| Module / Path | Key Symbols & Responsibilities |
| :--- | :--- |
| `include/martingale/core/types.hpp` | Fixed-point primitives: `Price = std::int64_t`, `Quantity = std::uint64_t`, `OrderId = std::uint64_t`, `TradeId = std::uint64_t`, `InstrumentId = std::uint32_t`, `Timestamp = std::uint64_t`, `SequenceNumber = std::uint64_t`, `kCacheLineSize = 64`; `std::uint8_t`-backed `Side`, `OrderType`, `OrderStatus`; sentinels (`kInvalidPrice`, `kMarketOrderPrice`, `kInvalidOrderId`, etc.). |
| `include/martingale/core/order.hpp` | `Order` (`48 B`, trivially copyable; leaves `16 B` for FIFO links inside one `64 B` cache line), `fill()`, `filled_quantity()`, `is_filled()`, `is_active()`. |
| `include/martingale/core/trade.hpp` | `Trade` (`alignas(64)`, `sizeof == 64 B`, trivially copyable execution record with `aggressor_side`, `sequence_number`, `buyer_order_id`, `seller_order_id`). |
| `include/martingale/book/price_level.hpp` | STL baseline `PriceLevel` wrapping `std::list<Order>` with `O(1)` aggregate `total_quantity_` tracking. |
| `include/martingale/book/order_book.hpp` | STL baseline `OrderBook` (`std::map` bids descending / asks ascending + `std::unordered_map` `O(1)` cancel lookup) and `DepthLevel`. |
| `include/martingale/book/flat_order_book.hpp` | Optimized `FlatOrderBook` (`kDefaultPoolCapacity = 16384`), `IntrusiveOrderNode` (`64 B` aligned), `IntrusivePriceLevel`, sorted contiguous price vectors + power-of-two open-addressed `lookup_table_`. |
| `include/martingale/performance/object_pool.hpp` | Pre-allocated slab-growing `ObjectPool<T>` with `O(1)` LIFO free-list reuse (`acquire()`, `release()`). |
| `include/martingale/performance/latency_recorder.hpp` | `LatencyRecorder` and `LatencyStats` computing exact nearest-rank percentiles (`Min`, `Mean`, `P50`, `P90`, `P95`, `P99`, `P99.9`, `Max`) and `throughput_ops_per_sec`. |
| `include/martingale/engine/matching_engine.hpp` | Templated `BasicMatchingEngine<BookType>` (`MatchingEngine` = STL `OrderBook`, `FastMatchingEngine` = `FlatOrderBook`); multi-instrument routing (`register_instrument`, `book`, `submit_order`, `cancel_order`, `reserve_trades`, `OrderResult`, trivially copyable `OrderExecutionResult`, and buffer-reusing `submit_order(Order, std::vector<Trade>&)`). |
| `include/martingale/gateway/order_gateway.hpp` | Templatized `OrderGateway<BookType = OrderBook>` (with CTAD deduction guide and `FastOrderGateway = OrderGateway<FlatOrderBook>`), `validate_and_submit()` (allocating & buffer-reusing `GatewayExecutionResult` overloads), `validate_and_cancel`, `RejectReason` enum, `GatewayOrderResult`, `GatewayCancelResult`. |
| `include/martingale/journal/event_journal.hpp` | `JournalEventType`, `JournalRecord` (trivially copyable, `alignas(64)`), `EventJournal` (`save_to_stream` / `load_from_stream` with `MTGLJRN1` magic header, buffer-reusing `record_submission()`), and templatized `ReplayEngine::replay_into()` over `BasicMatchingEngine<BookType>`. |
| `include/martingale/market_data/market_data_publisher.hpp` | C++20 concept `OrderBookLike`, `MarketDataEventType`, `BboQuote`, `OrderBookSnapshot`, and `MarketDataPublisher`. |
| `include/martingale/server/exchange_daemon.hpp` | Persistent `ExchangeDaemon` (`ExchangeDaemonConfig`, `MarketRegime`) wiring `FastMatchingEngine`, `FastOrderGateway`, `EventJournal`, synthetic agents, pure-C++20 NDJSON command/event parser-serializer, 4 market regimes (`calm`, `flash_crash`, `whale_order`, `liquidity_drought`), and atomic `MTGLJRN1` WAL persistence/recovery. |
| `include/martingale/simulator/agents.hpp` | `TradingAgent`, `MarketMakerAgent`, `RandomTraderAgent`, `MomentumTraderAgent`, `InstitutionalTraderAgent`, and `AgentMetrics`. |
| `include/martingale/simulator/market_simulator.hpp` | Seeded (`std::mt19937_64`) `MarketSimulator`, `SimulationConfig`, `SimulationStepRecord`, `SimulationResult`. |
| `include/martingale/research/microstructure_metrics.hpp` | `MicrostructureAnalyzer`, `MicrostructureSummary`, `ExecutionImpactMetrics`, `TradeIntensityMetrics`, `LiquidityDepthBucket`, plus CSV exporters (`steps_to_csv`, `trades_to_csv`, `l2_snapshots_to_csv`, `summary_to_csv_header`, `summary_to_csv_row`). |

### Executables, Tests, Benchmarks, Python & Deployment

- **C++ CLI Binaries:**
  - [`src/run_experiments.cpp`](src/run_experiments.cpp) → target `martingale_experiments`:
    - Default mode: runs 3 sweeps (**Institutional Size** `{100, 300, 750, 1500}`, **MM Half-Spread** `{1, 2, 4}`, **Momentum Traders** `{0, 1, 3, 5}`) and with `--export-dir <dir>` writes `sim_steps.csv`, `sim_trades.csv`, `sim_l2_depth.csv`, and `experiment_sweeps.csv`.
    - `--single-run` mode: runs one custom simulation (`--seed`, `--steps`, `--mm-half-spread`, `--mm-skew-divisor`, `--random-traders`, `--momentum-traders`, `--inst-side`, `--inst-qty`, `--inst-slice`, `--export-dir`), writing `sim_steps.csv`, `sim_trades.csv`, `sim_l2_depth.csv`, and `sim_summary.csv`.
  - [`src/exchange_server.cpp`](src/exchange_server.cpp) → target `martingale_server`:
    - Persistent NDJSON daemon (`--tick-ms`, `--wal-path`, `--seed`, `--depth`) running `ExchangeDaemon` with a POSIX `poll()` loop on `stdin`/`stdout` and clean `SIGINT`/`SIGTERM`/EOF shutdown.
- **GoogleTest Suite (`tests/CMakeLists.txt` → `89` discovered CTest cases across 14 files):**
  - `test_smoke.cpp`, `test_types.cpp`, `test_order_trade.cpp`, `test_price_level.cpp`, `test_order_book.cpp`, `test_matching_engine.cpp`, `test_gateway_multi_instrument.cpp`, `test_journal_and_market_data.cpp`, `test_latency_recorder.cpp`, `test_object_pool_and_flat_book.cpp`, `test_market_simulator.cpp`, `test_microstructure_metrics.cpp`, `test_end_to_end_stress.cpp`, `test_exchange_daemon.cpp`.
- **Benchmarks (`benchmarks/`):** `benchmarks/CMakeLists.txt`, `benchmarks/bench_matching_engine.cpp` → target `martingale_benchmarks` (Google Benchmark `v1.9.1`).
- **FastAPI WebSocket Gateway & Live Trading UI (`server/`, `web/`):**
  - `server/requirements.txt` (`fastapi`, `opentelemetry-api`, `uvicorn[standard]`)
  - `server/portfolio.py` (`PaperAccount`, `PortfolioManager` — `$100,000.00` initial paper cash, position/avg entry cost, realized & unrealized PnL, open orders, race-free `register_pending_order()` / `on_order_ack()`)
  - `server/engine_bridge.py` (`ExchangeBridge` managing `martingale_server` across Linux/Docker, `MARTINGALE_SERVER_BIN`, and Windows→WSL2; WebSocket fan-out; `crash_and_replay()` `SIGKILL` WAL parity check)
  - `server/main.py` (`create_app()`, `GET /api/health`, `GET /api/state`, `POST /api/order`, `POST /api/cancel`, `POST /api/regime`, `POST /api/crash-replay`, `POST /api/reset`, `WS /ws/market`, static mount for `web/`)
  - `server/test_server.py` (`15 / 15` `pytest` integration checks covering REST validation, order/fill/cancel lifecycle, regime switching, WebSocket stream, multi-session isolation, buying-power checks, and crash-replay parity)
  - `web/index.html`, `web/styles.css`, `web/app.js` (single-page dark trading terminal: L2 depth ladder with `YOU` markers, vendored TradingView `lightweight-charts` mid-price stream with `<canvas>` fallback, `BUY`/`SELL` + `LIMIT`/`MARKET` order ticket, Open Orders with 1-click Cancel, 1-click regimes, `Simulate Crash & Replay`, and Trade Tape)
- **Python Quantitative & Streamlit Layer (`python/`, `.streamlit/`):**
  - `python/requirements.txt` (`-r ../server/requirements.txt`, `polars`, `plotly`, `pytest`, `streamlit`, `httpx`)
  - `python/data_pipeline.py` (`MartingaleDataPipeline` loading simulation CSVs + `benchmarks.json`)
  - `python/dashboard.py` (`create_dashboard_figure`, `export_dashboard_html` generating `data/processed/martingale_dashboard.html`)
  - `python/app.py` (dark terminal Streamlit UI invoking compiled `martingale_experiments --single-run` in isolated temp dirs; handles `MARTINGALE_EXPERIMENTS_BIN`, native Linux binary, or Windows→WSL2 fallback automatically)
  - `python/test_dashboard.py` (`8 / 8` `pytest` checks covering Polars invariants, schema edge cases, Plotly exports, figure builders, and `--single-run` subprocess execution)
  - `.streamlit/config.toml` (dark theme: `#0b0f17` bg, `#111827` surface, `#22d3ee` cyan accent)
- **Containerization, Docs & CI:**
  - `Dockerfile` (slim multi-stage: `ubuntu:24.04` compiles `-O3` `martingale_server`; `python:3.12-slim` installs `server/requirements.txt` and runs `uvicorn server.main:app --host 0.0.0.0 --port ${PORT:-8501}`)
  - `.dockerignore`, `render.yaml` (`runtime: docker`, `plan: free`, `healthCheckPath: /api/health`, `autoDeploy: true`)
  - `Doxyfile` (`WARN_AS_ERROR = FAIL_ON_WARNINGS`, `HAVE_DOT = NO`, `INPUT = README.md docs include src`)
  - `docs/`: `README.md`, `ADR-001` through `ADR-006`, `benchmark_baseline.md`, `benchmark_comparison.md`, `microstructure_experiments.md`
  - `.github/workflows/ci.yml`: 5-job `ubuntu-latest` CI workflow (4 C++20 matrix jobs: `GCC Release`, `GCC Debug + ASan/UBSan`, `Clang Release`, `Clang Debug + ASan/UBSan`; plus `Python Pytest + Docker Build` with Doxygen zero-warning gate and Docker runtime smoke test) on `push`/`pull_request` to `main`.

---

## 3. Architectural Invariants & ADRs

1. **ADR-001 (Fixed-Point Arithmetic):** Never introduce `float`/`double` inside `core/`, `book/`, `engine/`, `gateway/`, or `journal/` matching decisions; prices are integer ticks (`Price`), quantities are `Quantity`.
2. **ADR-002 & ADR-005 (`OrderBook` Oracle vs. `FlatOrderBook`):** Keep `MatchingEngine` (STL) and `FastMatchingEngine` (`FlatOrderBook`) semantically bit-for-bit identical; `EndToEndStressTest` enforces 25,000-command multi-instrument parity.
3. **ADR-003 (Single-Threaded Determinism):** Same ordered commands or same `SimulationConfig` PRNG seed (`std::mt19937_64`) must produce bit-for-bit identical trades, sequences, and book depth.
4. **ADR-004 (`MTGLJRN1` Event Journal & Concepts):** `MarketDataPublisher` uses C++20 concept `OrderBookLike` for zero-overhead interoperability across book implementations.
5. **ADR-006 (Zero-Sum Conservation & Decoupled Analytics):** Across every `MarketSimulator` run, `sum(agent inventory) == 0`, `sum(agent cash_flow_ticks) == 0`, and `sum(agent traded_volume) == 2 * sum(trade.quantity)`. Analytics and web rendering stay outside the C++ hot path.

---

## 4. Verified Commands (Run from Repo Root)

### C++20 Builds, Tests, Benchmarks & Experiments (WSL2 / Linux)
```bash
# Release build (GCC, Tests + Benchmarks + CLI)
cmake -B build/gcc-release -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DMARTINGALE_BUILD_TESTS=ON \
  -DMARTINGALE_BUILD_BENCHMARKS=ON \
  -DMARTINGALE_WARNINGS_AS_ERRORS=ON
cmake --build build/gcc-release
ctest --test-dir build/gcc-release --output-on-failure

# Sanitizer build (Clang Debug + ASan + UBSan)
cmake -B build/clang-san -G Ninja \
  -DCMAKE_CXX_COMPILER=clang++ \
  -DCMAKE_BUILD_TYPE=Debug \
  -DMARTINGALE_BUILD_TESTS=ON \
  -DMARTINGALE_BUILD_BENCHMARKS=ON \
  -DMARTINGALE_ENABLE_ASAN=ON \
  -DMARTINGALE_ENABLE_UBSAN=ON \
  -DMARTINGALE_WARNINGS_AS_ERRORS=ON
cmake --build build/clang-san
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 \
UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 \
ctest --test-dir build/clang-san --output-on-failure

# Export benchmarks & simulation datasets
./build/gcc-release/benchmarks/martingale_benchmarks \
  --benchmark_min_time=0.2s \
  --benchmark_out=data/processed/benchmarks.json \
  --benchmark_out_format=json
./build/gcc-release/martingale_experiments --export-dir data/processed

# Zero-warning Doxygen docs (outputs to docs/html/index.html)
rm -rf docs/html && doxygen Doxyfile
```

### Python Suite, Live Trading Terminal & Streamlit App (Windows PowerShell `.venv`)
```powershell
.\.venv\Scripts\python -m pytest server\test_server.py python\test_dashboard.py -v
.\.venv\Scripts\python -m uvicorn server.main:app --host 127.0.0.1 --port 8501
.\.venv\Scripts\python python\dashboard.py --data-dir data\processed --output data\processed\martingale_dashboard.html
.\.venv\Scripts\python -m streamlit run python\app.py
```

---

## 5. Measured Baselines (Do Not Fabricate Unobserved Metrics)

- **C++20 Tests:** `89 / 89` passing under both GCC 15 (`Release`) and Clang 21 (`Debug + ASan/UBSan`).
- **Python Tests:** `23 / 23` passing (`15 / 15` in `server/test_server.py` and `8 / 8` in `python/test_dashboard.py`; note: `test_polars_verifies_experiment_sweeps_and_benchmark_speedups` gates strict `speedup > 1.25` assertions behind `MARTINGALE_ASSERT_PERF=1` to avoid shared-runner VM noise).
- **Doxygen:** `0` warnings with `WARN_AS_ERROR = FAIL_ON_WARNINGS` (`Doxygen 1.15.0`).
- **Benchmark Head-to-Head (`GCC 15.2.0 -O3`, `docs/benchmark_comparison.md`):**
  - `AddAndCancel`: STL `21.17 M/s` → `FlatOrderBook + ObjectPool` **`86.71 M/s`** (**`4.10x`**, P50 `57 ns → 29 ns`, P99 `81 ns → 40 ns`)
  - `RestingLimitOrders`: STL `10.56 M/s` → `FastMatchingEngine` **`20.26 M/s`** (**`1.92x`**)
  - `CrossingLimitOrders`: STL `13.02 M/s` → `FastMatchingEngine` **`24.26 M/s`** (**`1.86x`**)
  - `MixedWorkload_10k`: STL `7.80 M/s` → `FastMatchingEngine` **`11.90 M/s`** (**`1.53x`**, Callgrind `-27.0%` instructions, `-42.7%` branch mispredictions, `-85.8%` indirect branch mispredictions)
- **Microstructure Sweeps (`seed = 2026`, `500` steps, `docs/microstructure_experiments.md`):**
  - Institutional Buy size `100 → 1,500`: slippage rises monotonically **`15.93 → 27.65 bps`** (`+73.6%`).
  - Market Maker half-spread `1 → 4` ticks: realized spread **`2.56 → 4.27 bps`**, volume contracts `-9.2%`.
  - Momentum traders `0 → 5`: realized volatility surges **`7.0x`** (**`1.55 → 10.86 bps`**), volume `+148%`.

---

## 6. Rules & Gotchas for AI Agents

1. **Strict Compiler Flags:** `CMakeLists.txt` enables `-Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wcast-align -Wnon-virtual-dtor -Woverloaded-virtual -Wnull-dereference -Wformat=2 -Werror` on GCC/Clang. Always cast explicitly when mixing signed `Price` (`int64_t`), unsigned `Quantity`/`size_t`, and `double`.
2. **Doxygen Markdown Sensitivity:** `Doxyfile` sets `INPUT = README.md docs include src` with `WARN_AS_ERROR = FAIL_ON_WARNINGS`.
   - Do **not** use raw LaTeX `\commands` like `\in` or `\text` in Markdown files under `docs/` or `README.md` (Doxygen parses backslashes as doc commands).
   - Do **not** add relative Markdown links `[text](path)` in `README.md` pointing outside `INPUT` (e.g., to `python/` or `AGENTS.md`); wrap external repo paths in inline code backticks instead.
3. **Host OS vs. Build OS:** Workspace lives on Windows; C++ toolchains (`g++ 15`, `clang++ 21`, `doxygen`, `gh`) run in **WSL2**, while `.venv` runs **Windows Python 3.12**. Strip `\r` (`sed -i 's/\r$//'`) on `.sh` scripts created from Windows before executing in bash.
4. **Gitignore Coverage:** `build/`, `.venv/`, `data/processed/`, `docs/html/`, and `.pytest_cache/` are ignored by `.gitignore`. `Dockerfile` generates `data/processed/` fresh during Docker image builds, so Render does not require committed CSVs.
5. **Untracked Tooling:** `.agents/skills/` and `skills-lock.json` are local assistant customization files—check `git status` carefully before staging commits so agent config is not unintentionally bundled into product commits unless asked.

---

## 7. High-Value Future Extensions (If Requested)

- Support multi-seed Monte Carlo sweep aggregation in `run_experiments.cpp` with confidence bands in `python/app.py`.
- Add an OHLC candlestick aggregation mode alongside the BBO mid-price stream in `web/app.js`.
- Add a live terminal screenshot/GIF and Track C architecture diagram to `README.md`, and verify the live Render deployment (`https://martingale-exchange.onrender.com/`).
