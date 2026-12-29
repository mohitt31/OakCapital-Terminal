# OakCapital: HFT Trading Engine & Quant Terminal

**2nd Prize — OpenSoft General Championship, IIT Kharagpur.**

<div align="center">
  <img src="./assets/demo_terminal.png" alt="Live Trading Terminal — Order Book + TradingView Chart" width="100%">
  <p><em>Live terminal: real-time limit order book, TradingView chart, order execution controls.</em></p>
</div>

<br/>

<div align="center">
  <img src="./assets/demo_bot.png" alt="Alpha Bot Strategy Editor" width="49%">
  &nbsp;
  <img src="./assets/demo_portfolio.png" alt="Portfolio Manager" width="49%">
</div>

<br/>

<div align="center">
  <img src="./assets/demo_markets.png" alt="Markets Dashboard" width="100%">
</div>

<br/>

An algorithmic trading platform built for the IIT Kharagpur OpenSoft General Championship: a C++ matching engine, a Go API layer, and a React trading terminal.

**Live demo:** [oakcapital.tech/terminal](https://oakcapital.tech/terminal)

## Matching engine

My primary contribution: the Limit Order Book (LOB) and matching engine, in `backend/Matching-Engine/`.

- AVL-tree price levels: `O(log M)` insert for a new price level, `O(1)` best-bid/ask lookup (M = number of distinct price levels).
- Each price level holds a doubly-linked list of resting orders — `O(1)` execution and cancellation, strict price-time (FIFO) priority.
- Served to the Go backend through a CGO bridge (C ABI, no IPC) — see `backend/Matching-Engine/include/engine_c_api.h`.

### Benchmark

`backend/Matching-Engine/bench/bench_engine.cpp` replays a seeded stream of one million operations
(limit adds, cancels, market orders) through the C++ core. Each round gets a fresh book, and the median
of 7 rounds is reported. Before any timing, one untimed pass checks after every operation that the book
is never crossed, and every timed round has to reproduce that pass's trade digest.

Intel Xeon Gold 6148 @ 2.40 GHz, one whole exclusive node of IIT Kharagpur's PARAM Shakti cluster,
pinned with `taskset -c 10`, Linux 3.10, GCC 13.4, `-DCMAKE_BUILD_TYPE=Release`. Two separate process
runs agree within 1%:

| aggressive flow | operations/s | ns/op | fills | cancels that hit |
|---|---|---|---|---|
| 0% (all passive) | 7.8 M | 128 | 0 | 70% |
| 5% | 6.6 M | 152 | 63,749 | 65% |
| 25% | 4.1 M | 241 | 232,663 | 49% |
| 60% | 2.9 M | 339 | 483,938 | 24% |

Operations/s counts every operation in the stream, cancels included, which is not the same thing as
orders matched. The fill column shows how much matching each row actually did. The C++ core is measured
on its own here: the Go/CGO layer, the network and latency under load are not.

```bash
cd backend/Matching-Engine
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build
taskset -c 3 build/matching_engine_bench        # Linux; on macOS run it without taskset
```

The stream comes from splitmix64 rather than `<random>`, so the same seed gives the same stream, and
the same digests, on every platform and standard library. The bench prints one digest per row, and an M4
run prints the same four, byte for byte.

## Go / API layer

Concurrent REST + WebSocket API, PostgreSQL persistence, real-time order-book state delivery. See `backend/docs/` for the API spec, architecture notes, and CGO integration details.

## Alpha Bot strategy editor

Node-based visual editor for composing trading strategies without writing code: price-feed sources, indicator nodes (SMA/EMA/RSI/MACD/Bollinger), condition nodes (crossover/threshold/logic gates), action nodes (market buy/sell, stop loss). Compiles to a strategy JSON executed against the live matching engine.

## Markets & portfolio

Live streaming prices across 10+ symbols with a gainers/losers board; portfolio manager with real-time PnL, positions, cash, and equity.

## Stack

| Layer | Technologies |
|---|---|
| Matching engine | C++17, STL, CMake |
| Backend / API | Go, CGO, WebSockets, PostgreSQL |
| Frontend | React, TypeScript, Vite, Tailwind CSS, TradingView Lightweight Charts |

## Build

```bash
cd backend/Matching-Engine
mkdir -p build && cd build
cmake .. && make
```

Produces `libmatching_engine_core.a` (static lib, linked by CGO), `libmatching_engine_c_api.dylib`, and the `matching_engine_smoke` test binary.

For the Go backend and frontend, see `backend/README.md` and `frontend/README.md`.

## Open items

- The engine's tests are a smoke test plus the benchmark's own checks: the book never crosses, and every
  round reproduces the same trades. A differential test against a naive reference book is the next step.
- The Go/CGO path and the API latency are not benchmarked.

---

*For quant/HFT/systems reviewers: the primary C++ source is under `backend/Matching-Engine/`.*
