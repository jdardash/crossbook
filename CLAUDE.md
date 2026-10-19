# crossbook

Header-only C++20 order-book library with continuous exchange-checksum verification (Kraken, Binance), plus capture and verify tools, benchmarks and fuzzers. `include/crossbook/` is the whole library.

## Build and test on this machine
- MSVC comes from VS 18 Insiders; cmake, ctest and cl are not on PATH. Run every build through a .bat that first calls `"C:/Program Files/Microsoft Visual Studio/18/Insiders/VC/Auxiliary/Build/vcvars64.bat"`, invoked as `cmd //c "<full path>.bat"`. Inline `cmd //c '...'` quoting silently runs nothing and exits 0.
- `cmake --preset release`, `cmake --build build/release`, `ctest --preset release --parallel 8`
- Presets (CMakePresets.json): configure base, debug, release, release-native, bench, asan, tsan, fuzz; test presets debug, release, asan. `bench` fetches Google Benchmark on first configure.
- Format with `clang-format` (`.clang-format`).

## Layout
- `include/crossbook/` (library), `src/net/`, `tools/` (`crossbook_capture.cpp`, `crossbook_verify.cpp`), `examples/`, `bench/bench_book.cpp`
- `tests/`: one `test_*.cpp` per area plus `fixtures/`. `fuzz/`: one target per parser plus `seeds/`
- `captures/` (recorded feeds), `LATENCY-ROADMAP.md`, `CHANGELOG.md`

## Gotchas
- Benchmarks: one family per process (`--benchmark_filter=`), median of 7 reps, never while anything else builds. `[timing]` replay tests self-skip or fail under load.
- README performance and verification numbers are backed by captures. Change one only with a new measurement.
- The portable agent core reaches Claude through `.claude/rules/agent-core.md`, which `~/.claude/scripts/sync_agent_context.py` keeps current even though `.claude/` is gitignored. Do not paste the core into this file.
