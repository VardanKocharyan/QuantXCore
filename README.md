# QuantXCore

**QuantXCore** is a C++20 project focused on cryptocurrency market data processing, trading strategy development, risk management, and trade execution.

The project is being developed as a modular trading and quantitative analysis system. Its architecture separates market data, strategy logic, risk controls, execution, portfolio management, and performance analytics.

> **Development status:** Work in progress. APIs, features, and system behavior may change as development continues. The project is not presented as a production-ready trading system.

## Current Architecture

The repository is organized into the following modules:

| Module | Responsibility |
|---|---|
| `app` | Application bootstrap, runtime component wiring, and lifecycle ownership (`AppBootstrap`, `ApplicationRuntime`) |
| `config` | Pure CLI/environment configuration parsing (`AppConfig`), `TradingConfig`, and authoritative Binance endpoint registry |
| `data` | Market data interfaces, Binance connectivity, CSV tick parsing, order book handling, and Redis streaming |
| `alpha` | Trading signals, strategy interfaces, moving-average crossover, RSI, and additional strategy implementations |
| `risk` | Risk checks, position sizing, risk limits, and position risk tracking |
| `execution` | Live and backtest engines, order management, execution clients, and PnL tracking |
| `portfolio` | Portfolio state and position tracking |
| `analytics` | Trading performance analytics |
| `persistence` | Database management and persistence-related functionality |
| `utils` | Configuration loading and shared utilities |

The codebase also includes unit tests for selected components.

## Technology Stack

- **Language:** C++20
- **Build system:** CMake
- **Market data and connectivity:** Binance REST/streaming interfaces, CURL
- **Networking and security dependencies:** Boost, OpenSSL, Threads
- **Serialization:** `nlohmann/json`
- **Data storage and streaming dependencies:** SQLite, Redis/hiredis
- **Testing:** CTest and the project's configured unit-test framework

## Project Structure

```text
QuantXCore/
├── cmake/
├── config/
├── include/
│   └── QuantXCore/
│       ├── alpha/
│       ├── analytics/
│       ├── app/
│       ├── config/
│       ├── data/
│       ├── execution/
│       ├── persistence/
│       ├── portfolio/
│       ├── risk/
│       └── utils/
├── src/
│   ├── alpha/
│   ├── analytics/
│   ├── app/
│   ├── data/
│   ├── execution/
│   ├── portfolio/
│   └── risk/
└── tests/
    └── unit/
```

## Build

### Prerequisites

- A C++20-compatible compiler
- CMake 3.20 or newer (CMake 3.26 or newer for `ctest --no-tests=error`)
- Git
- System development libraries (Ubuntu/Debian): `build-essential`, `cmake`, `git`, `libboost-dev`, `libcurl4-openssl-dev`, `libgtest-dev`, `libsqlite3-dev`, `libssl-dev`
- Python test prerequisites: `python3` and `python3-requests` (optional when building with `-DQUANTXCORE_BUILD_TESTS=OFF` or when no Python 3 interpreter is installed; however, whenever `QUANTXCORE_BUILD_TESTS=ON` and CMake detects `python3`, `check_balance_unit_tests` is automatically registered with CTest and requires the `requests` module in that interpreter—e.g., `python3-requests` when bound to `/usr/bin/python3`)

Some dependencies (`nlohmann/json`, `hiredis`, `redis-plus-plus`) are fetched by CMake during configuration, so network access may be required.

### Configure and compile (Release)

```bash
git clone https://github.com/VardanKocharyan/QuantXCore.git
cd QuantXCore

cmake -S . -B cmake-build-release \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
  -DPython3_EXECUTABLE=/usr/bin/python3 \
  -DQUANTXCORE_BUILD_TESTS=ON \
  -DQUANTXCORE_ENABLE_LIVE_BINANCE_TESTS=OFF
cmake --build cmake-build-release --parallel "$(nproc)"
```

> `-DCMAKE_POLICY_VERSION_MINIMUM=3.5` is required on CMake 4.x because fetched `hiredis` (`v1.2.0`) and `redis-plus-plus` (`1.3.14`) declare `cmake_minimum_required` below 3.5.
>
> `-DPython3_EXECUTABLE=/usr/bin/python3` explicitly binds CMake's Python discovery to the system interpreter where `python3-requests` is installed (adjust this path if you use a different Python environment that provides `requests`).

### Run tests

Run CTest **serially** (do not use `ctest -j`, as `DatabaseManagerTest` uses a shared relative SQLite file path):

```bash
ctest --test-dir cmake-build-release --output-on-failure --no-tests=error
```

> `--no-tests=error` requires CMake 3.26 or newer. On CMake 3.20–3.25, omit `--no-tests=error`.

Live Binance integration tests are disabled/skipped by default (`QUANTXCORE_ENABLE_LIVE_BINANCE_TESTS=OFF` and `QUANTXCORE_RUN_LIVE_NET_TESTS` unset) and require no API credentials.

#### ASan / UBSan build and test

```bash
cmake -S . -B cmake-build-asan \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
  -DPython3_EXECUTABLE=/usr/bin/python3 \
  -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined" \
  -DCMAKE_SHARED_LINKER_FLAGS="-fsanitize=address,undefined" \
  -DQUANTXCORE_BUILD_TESTS=ON \
  -DQUANTXCORE_ENABLE_LIVE_BINANCE_TESTS=OFF
cmake --build cmake-build-asan --parallel "$(nproc)"

ASAN_OPTIONS="detect_leaks=1:halt_on_error=1" \
UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1" \
ctest --test-dir cmake-build-asan --output-on-failure --no-tests=error
```

#### Auxiliary Python tests

```bash
/usr/bin/python3 -B -m unittest discover -s tests/unit -p test_check_balance.py -v
```

## Configuration and Credentials

### CLI Options and Environment Variables

The `quantxcore` executable is configured non-interactively with strict precedence:
**CLI arguments > process environment > defaults**.

| CLI Flag | Process Env Variable | Default | Notes |
|---|---|---|---|
| `--market <spot\|futures\|usdm-futures>` | `QUANTXCORE_MARKET` | `spot` | Binance market type |
| `--env <spot-testnet\|futures-testnet\|production>` | `QUANTXCORE_ENVIRONMENT` | Matching market Testnet | Must be compatible with `--market` |
| `--mode <paper\|live>` | `QUANTXCORE_MODE` | `paper` | `paper` never instantiates an OMS client |
| `--capital <positive-number>` | `QUANTXCORE_CAPITAL` | `1000.0` | Finite positive allocation in USDT |
| `--db-path <path>` | `QUANTXCORE_DB_PATH` | `quantxcore_trading.db` | SQLite database path |
| `--allow-live-trading` | *(CLI-only; no env var)* | `false` | Required explicitly whenever `--mode live` is selected |
| `--help` | — | — | Prints usage and exits with status `0` |

### `.env` Isolation Policy

- `AppConfig` parsing reads **only** CLI arguments and the pre-existing process environment (`QUANTXCORE_*`); `.env` files never influence `AppConfig` fields or defaults.
- `.env` files are never read in `paper` mode or for unsupported `live` targets, and bootstrap never mutates the global process environment.
- For eligible Binance Spot Testnet `live` runs (with `--allow-live-trading`), bootstrap reads only `BINANCE_TESTNET_API_KEY` and `BINANCE_TESTNET_API_SECRET` from the resolved `.env` file (or `QUANTXCORE_ENV_FILE`), with pre-existing process environment variables taking strict precedence over `.env` entries.
- Use `.env.example` as a reference for local credential setup. Keep local `.env` files, API credentials, and other secrets out of version control.

Do not commit live exchange credentials or use real funds without independently reviewing the system's behavior and risk controls.

## Scope and Roadmap

Development is ongoing. Areas of continued work include:

- Improving market data handling and synchronization
- Developing and evaluating trading strategies
- Refining risk controls and execution behavior
- Improving backtesting and performance analysis
- Expanding automated testing and documentation

This list describes development areas, not a guarantee that every item is complete or production-ready.

## Disclaimer

QuantXCore is a software development and quantitative analysis project. It is not financial advice and does not guarantee trading performance or profitability. Cryptocurrency trading involves substantial risk.
