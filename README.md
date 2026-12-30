# Federated SQL query optimizer

A C++23 coordinator that ranks trading venues by exact fee rate over two read-only PostgreSQL sources and a local Parquet catalog. It chooses, per source and per time interval, where to filter and aggregate, and measures whether changing plan during a query pays off.

```
 fixtures/generate ──► CSV + catalog.parquet + manifest ──► infra/pg.sh ──► PostgreSQL 0, PostgreSQL 1
 fixtures/reference ─► exact answer, no shared code                             │ libpq, reader role
                                                                                ▼
 planner (frozen cost model) ──► plan pair per interval ──► coordinator ──► stage ──► DuckDB ──► merge once ──► rank
```

| Plan | Source does | Coordinator does |
|---|---|---|
| A local join | date range | join to catalog, aggregate |
| B pushed filter | date range, `instrument_id = ANY($3)` | aggregate |
| C pushed aggregate | filter and per-venue totals | add totals |

Rates are never averaged. `fee/value` is compared by a 256-bit cross product of 128-bit sums, ties sort by venue, and only the printed figure is rounded.

## Run

Needs g++-14, CMake 3.28, PostgreSQL 16 binaries, libpq and libduckdb 2.0.1. `. ~/.local/seven-tools/env.sh` sets the paths.

```
make test                  # builds, starts two PostgreSQL clusters, 28 tests
make demo                  # wrong mean vs exact rate, then a mid-query switch explained (full-size data)
make bench                 # full grid: 13 workloads, 5 policies, 2 warmups + 10 repeats
make bench BENCH_SCALE=10  # one tenth of the data, 1 + 3 repeats, about 1.5 minutes
build/release/fedsql_bench report results/<run>   # rebuild report.md from runs.csv
```

`BENCH_REPS` and `BENCH_WARMUPS` override the repeats. The CMake presets are `release` and `asan`. Databases and generated data stay in `build/` and are reused; `make` never deletes them. Delete `build/` by hand to reclaim about 4 GB.

## Decisions

- **Languages.** The spec's Python generator, reference and runner are C++ binaries, as the owner asked.
- **Interval schedule.** Eight equal UTC intervals. Both sources run an interval in parallel, then the coordinator aggregates and merges. Every policy uses this schedule, so predicted time is the slower source path plus shared local work.
- **Switching rule.** Between intervals only. Saving over the unread intervals must exceed the measured switch cost plus a margin of max(2 ms, 10% of the remaining cost). The margin is a constant in `planner.hpp`, set before any held-out run.
- **Switch cost.** Measured by forcing A to C mid-query on each calibration dataset. The model keeps the slowest median.
- **Byte counts.** The executable defines `send` and `recv`, so every libpq socket call passes through a counter. The result is all PostgreSQL protocol bytes both ways, without kernel framing. A test checks it against libpq's own protocol trace, byte for byte.
- **Delay is simulated.** After the real transfer the client sleeps: `low` is 0.5 ms + 5 ms/MiB, `high` is 20 ms + 100 ms/MiB, over request plus response bytes.
- **Memory.** Spill is off. The planner rejects a plan whose expected peak exceeds the budget. DuckDB also gets a hard limit of the budget minus the client's ID buffers, so a wrong estimate ends in a resource-limit error.
- **Failure.** Each attempt has a deadline. A failed attempt is cancelled on the server and its connection dropped, and only that source is retried. The merger accepts each (source, interval) once and gives no ranking until all are in.
- **Credentials.** Unix sockets, scram, random passwords per cluster. The coordinator is given only the reader password file. Tests turn off the read-only default and confirm that privileges alone block 12 kinds of write.
- **Prepared statements are cached.** Parsing even `SELECT 1` took 2 to 5 ms in this DuckDB build. Charging that to every interval would have biased the comparison against A and B.
- **Order of evidence.** All static decisions are written and fsynced before the first held-out run. Adaptive decisions can only be logged as they are made. The policy never sees another run's timing.

`fixtures/frozen/` holds the manifests and reference totals; the full-size bench refuses data that differs. A mismatched schema, DuckDB version, PostgreSQL major version, catalog checksum or loaded dataset is refused too.

## Acceptance

| Task | Tests | Status |
|---|---|---|
| P2-01 | `P2_01_starter_*` (the five starter tests), `P2_01_reader_cannot_write`, `P2_01_generation_reproduces_frozen_manifest_and_totals`, `P2_01_source_rejects_invalid_trades` | pass |
| P2-02 | `P2_02_all_nine_plan_combinations_match_reference`, `P2_02_sums_beyond_64_bits_stay_exact`, `P2_02_rates_compare_exactly`, `P2_02_refuses_mismatched_inputs`, `P2_02_intervals_*` | pass |
| P2-03 | `P2_03_byte_meter_matches_protocol_trace`, `P2_03_planner_rejects_infeasible_plan_with_reason`, `P2_03_memory_cap_is_enforced_at_run_time`, `P2_03_P2_05_bench_*`, `P2_03_fit_*`, `P2_03_model_*`, `P2_03_trace_*` | pass |
| P2-04 | `P2_04_scripted_cost_reversal_switches_once`, `P2_04_stationary_control_*`, `P2_04_reversal_switches_on_real_sources_and_control_does_not`, `P2_04_repeated_interval_never_changes_totals`, `P2_04_delayed_second_source_*`, `P2_04_lost_connection_*`, `P2_04_cancellation_*`, `P2_04_plan_that_stops_fitting_*` | pass |
| P2-05 | `P2_03_P2_05_bench_logs_decisions_first_and_report_regenerates` | pass |

Extensions P2-06 to P2-09 are not built.

## Measurements

`results/20261229T075453Z-bench-scale1`: 2 warmups and 10 repeats per cell, i7-1370P under WSL2, 15 GB, synthetic data, simulated delay. Medians in ms. All 13 workloads, p95 and the loss breakdown are in its `report.md`.

| Workload | A | B | C | static | adaptive | Switches |
|---|---:|---:|---:|---:|---:|---:|
| base (100k, 20%, low delay) | 128 | 188 | 143 | 142 (C) | 143 | 0 |
| 90% eligible | 177 | 718 | 711 | 183 (A) | 180 | 0 |
| 90%, high delay, reversal | 517 | 973 | 755 | 522 (A) | 495 | 1 |
| selectivity reversal | 147 | 223 | 168 | 171 (C) | 173 | 0 |
| 1M, 90%, skew, high delay, density reversal | 2943 | 2701 | 882 | 1051 (C) | 1067 | 0 |
| same, with stale statistics | 2880 | 2528 | 763 | 2865 (A) | 788 | 1 |

All 780 runs equalled the reference.

- **Adaptivity matters when the starting statistics are wrong.** With stale statistics the static plan was 3.75× the best fixed plan, the adaptive one 1.03×. That workload was added after a smoke run in which nothing switched, so it shows what the mechanism can do, not how often it is needed.
- **With good statistics it changes little.** It switched in 2 of 13 workloads. The other switch gained about 5%, inside the run-to-run variation.
- **The planner picked a slower plan on 3 of the other 12 workloads** (base, skew, selectivity reversal), costing 11–18%. It underestimates the execution cost of C on small data.
- **On the 1M skewed workloads, static and adaptive ran 10–21% slower than fixed C with the same plan.** The report calls this variation and overhead. The cause is not known.

## Limitations

- B and C return no count of skipped trades, so the policy reads a selectivity change as a density change.
- The policy reacts one interval late and cannot recover the interval in which the change happened.
- Delay is a sleep after the transfer. Real links overlap transfer with source work, so absolute times under `high` are not predictions.
- Source time includes writing rows to the staging table, so A and B carry some coordinator work in the source path.
- Tracked peak memory is sampled when staging is fullest. Hash tables are covered by a fixed 8 MiB reserve and the engine limit, not by that sample. Process peak is reported beside it.
- Caches are warm. Both servers and the coordinator share one CPU. p95 from ten runs is provisional.
- PostgreSQL parallel query and JIT are off to reduce noise.
- A static `DuckDb` closed during process exit intermittently corrupted the heap (19 of 60 runs). Scoping it stopped the crashes (0 of 120). The cause inside the library was not found.

## Prior work

Mid-query re-optimization goes back to Kabra and DeWitt (1998), who re-plan at materialization points when statistics prove wrong. Progressive optimization by Markl and others (2004) adds validity ranges that trigger it, and eddies (Avnur and Hellerstein, 2000) reroute tuple by tuple. This project is closest to the first: the interval boundary is the materialization point, and finished intervals are never redone. The smoke result fits that work's premise that the gain comes from correcting bad estimates.

## License

The original code and documentation are licensed under [Apache 2.0](LICENSE).
DuckDB and PostgreSQL's libpq are installed separately and retain their own licenses.
