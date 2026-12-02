# Production metric coverage report

Generated: 2026-11-30 09:00:01 UTC  
Benchmark data: `/tmp/opencode/lollypop-bench/results.json`  
Generator: `scripts/check_production_metrics.py`

Every explicit production/acceptance metric found in the source documents is listed
below. No metric is silently omitted: metrics that cannot be measured headlessly are
reported as `NOT_MEASURED` or `PARTIAL` with the missing evidence named.

## Gate policy

- `PASS`: explicit target met.
- `FAIL`: explicit acceptance target violated; default checker exit code is non-zero.
- `REGRESSION`: comparison/quality gap versus Python or a stated desired value; reported, not fatal by default.
- `PARTIAL`: automated proxy passes; desktop/manual sign-off is absent.
- `NOT_MEASURED`: no valid measurement exists; a dedicated harness is named in the note.
- `INFO`: measured but non-gating context, including source/keyword proxies and
  C++/Python comparisons within the 5% noise band.

All comparison ratios are C++/Python. Differences within 5% are `INFO`, not a win
or a regression. Use `--strict` to make every non-PASS status fatal.

## Summary

| Status | Count |
|---|---:|
| PASS | 65 |
| FAIL | 0 |
| REGRESSION | 9 |
| PARTIAL | 6 |
| NOT_MEASURED | 10 |
| INFO | 41 |
| **Total** | **131** |

## Registry

| ID | Source | Metric | Target | Observed | Status | Gate | Notes |
|---|---|---|---|---|---|---|---|
| DES-001 | docs/design-rules.yaml §acceptance_metrics | Duplicate font token families | 0 | 0 | PASS | static CSS token inventory |  |
| DES-002 | docs/design-rules.yaml §acceptance_metrics; APPLE_DESIGN_EXTRACTION_ACTION_PLAN.md §7 | Raw hex colours outside token definitions | 0 | 0 | PASS | non-:root CSS lines |  |
| DES-003 | docs/design-rules.yaml §acceptance_metrics; APPLE_DESIGN_EXTRACTION_ACTION_PLAN.md §7 | Focusable custom widgets without accessible names | 0 | 0 | PASS | source accessibility helper scan |  |
| DES-004 | docs/design-rules.yaml §acceptance_metrics; APPLE_DESIGN_EXTRACTION_ACTION_PLAN.md §7 | Focusable custom widgets without focus-visible styling | 0 | 0 | PASS | CSS selector scan using --border-focus |  |
| DES-005 | docs/design-rules.yaml §acceptance_metrics; APPLE_DESIGN_EXTRACTION_ACTION_PLAN.md §7 | GTK criticals/assertions in smoke flow | 0 | C++ 0 / Python 0 (median/trial) | PASS | headless Broadway startup+scan logs | generic ERROR lines are tracked separately as RUN-032; SIGTERM is not a crash |
| DES-006 | docs/design-rules.yaml §acceptance_metrics; APPLE_DESIGN_EXTRACTION_ACTION_PLAN.md §7 | Components with documented state matrix | 100% | 100% | PASS | design-rules.yaml components vs component_state_matrix.md | missing: none |
| DES-007 | docs/design-rules.yaml §acceptance_metrics; APPLE_DESIGN_EXTRACTION_ACTION_PLAN.md §7 | Hover-only controls | 0 | 0 | PASS | CSS reveal-on-hover rules must have focus companion |  |
| DES-008 | APPLE_DESIGN_EXTRACTION_ACTION_PLAN.md §7; docs/copy_audit.md | User-visible strings with implementation jargon | 0 | 0 | PASS | UI string-literal scan, logs/action IDs excluded |  |
| THM-001 | THEME_AND_COLOR_PLAN.md §11 | Raw RGBA outside token definitions | 0 | 0 | PASS | check_theme_contrast.py + CSS scan |  |
| THM-002 | THEME_AND_COLOR_PLAN.md §11 | Body-text contrast failures | 0 | 0 | PASS | check_theme_contrast.py |  |
| THM-003 | THEME_AND_COLOR_PLAN.md §11 | Hardcoded accent in canvas widgets | 0 | 0 | PASS | waveform/progress source scan |  |
| THM-004 | THEME_AND_COLOR_PLAN.md §11 | Accent tokens emitted | 9 | 9 | PASS | design_tokens.hpp token table |  |
| THM-005 | THEME_AND_COLOR_PLAN.md §11 | Schemes verified | 2 | 2 | PASS | dark_colors/light_colors tables |  |
| THM-006 | THEME_AND_COLOR_PLAN.md §11 | Undefined CSS variables | 0 | 0 | PASS | var(--*) vs declared token inventory |  |
| DSH-001 | docs/design_smoke_checklist.md §1 | Text scale 100/150/200% | headless tokens + runtime checklist | 3/3 token scales in test_layout_stress.cpp; runtime sign-off absent | PARTIAL | layout_stress_tests + manual checklist | Runtime clipping/overlap needs a desktop session |
| DSH-002 | docs/design_smoke_checklist.md §2 | RTL smoke pass | all listed surfaces verified | headless RTL greps PASS; runtime sign-off absent | PARTIAL | rtl_smoke_check.sh + manual checklist |  |
| DSH-003 | docs/design_smoke_checklist.md §2b | Colour schemes and accents | 2 schemes + 9 accents | 2 schemes / 9 accents in token layer; runtime sign-off absent | PARTIAL | check_theme_contrast.py + manual checklist |  |
| DSH-004 | docs/design_smoke_checklist.md §3 | Focus and keyboard pass | all focusable controls reachable and named | 0 unnamed widgets; runtime keyboard sign-off absent | PARTIAL | static focus/accessibility checks + manual checklist |  |
| DSH-005 | docs/design_smoke_checklist.md §4 | Reduced motion | transitions/animations collapse to 1ms | 1ms override present; runtime setting sign-off absent | PARTIAL | design consistency script + manual checklist |  |
| DSH-006 | docs/design_smoke_checklist.md §5 | Long names, missing art, large queue | 1000-track stress data + visual pass | 1000 generated tracks in layout stress harness; runtime visual pass absent | PARTIAL | test_layout_stress + manual checklist |  |
| S12-001 | Frontend_Backend_Analysis.md §12 | Crash probability (UI) | <0.5% per session | NOT MEASURED; 20/20 headless sessions completed without a crash | NOT_MEASURED | headless benchmark sessions | SIGTERM from the harness is not a crash; rule of three puts the 95% upper bound near 15% for 20 clean sessions, so roughly 600 clean sessions would be needed to bound 0.5% |
| S12-002 | Frontend_Backend_Analysis.md §12 | TrackRow menu ownership | no ambiguous ownership | single menu factory + destructor/destroy-notify registry cleanup | PASS | TrackRow.cpp static lifecycle check |  |
| S12-003 | Frontend_Backend_Analysis.md §12 | Queue scalability | 5000+ tracks | 5000-track QueueManager test present; suite PASS | PASS | test_queue_manager.cpp ScalesTo5000Tracks |  |
| S12-004 | Frontend_Backend_Analysis.md §12 | CSS correctness | 95% | 88% (7/8 gates) | REGRESSION | static CSS/design gate aggregate | single focus ring |
| S12-005 | Frontend_Backend_Analysis.md §12 | Typography token families | 1 | 1 | PASS | canonical --font-* family vs deprecated aliases |  |
| S12-006 | Frontend_Backend_Analysis.md §12 | Typography fidelity | 95% | 83% | REGRESSION | 15 scaled tokens, no literal sizes, bundled font, runtime font registration | font file is bundled but no FcConfigAppFontAddFile call was found |
| S12-007 | Frontend_Backend_Analysis.md §12 | Focus-ring treatments | 1 | 4 | REGRESSION | focus-visible declarations using --border-focus |  |
| S12-008 | Frontend_Backend_Analysis.md §12 | Custom widgets with accessible names | 100% | 100% (6 audited widgets) | PASS | accessibility helper scan |  |
| S12-009 | Frontend_Backend_Analysis.md §12 | Hover-only controls | 0 | 0 | PASS | CSS hover/focus companion scan |  |
| S12-010 | Frontend_Backend_Analysis.md §12 | Callback safety | 80% | 31% (4/13 backend service callbacks lifetime-guarded) | REGRESSION | static backend callback capture scan | widget-scoped callbacks are not counted; service callbacks are |
| S12-011 | Frontend_Backend_Analysis.md §12 | Backend batching reliability/throughput | reliable batching with visible errors | 500/query chunking below bind limit; prepare/bind/step errors logged; 1050-ID test | PASS | storage/src/manager.cpp + StorageBatchTest.LargeLookupAndUnboundedPagination |  |
| PIP-001 | PIP_IMPLEMENTATION_PLAN_2026.md §5 | PiP opens with current track, artwork, lyrics and queue | accepted | check_pip_contract.sh PASS | PASS | scripts/check_pip_contract.sh | headless contract only; desktop smoke remains manual |
| PIP-002 | PIP_IMPLEMENTATION_PLAN_2026.md §5 | Every visible control and shortcut is bound | accepted | check_pip_contract.sh PASS | PASS | scripts/check_pip_contract.sh | headless contract only; desktop smoke remains manual |
| PIP-003 | PIP_IMPLEMENTATION_PLAN_2026.md §5 | Bottom-bar toggle reflects real PiP visibility | accepted | check_pip_contract.sh PASS | PASS | scripts/check_pip_contract.sh | headless contract only; desktop smoke remains manual |
| PIP-004 | PIP_IMPLEMENTATION_PLAN_2026.md §5 | Fullscreen and PiP share factories/close control/queue rows | accepted | check_pip_contract.sh PASS | PASS | scripts/check_pip_contract.sh | headless contract only; desktop smoke remains manual |
| PIP-005 | PIP_IMPLEMENTATION_PLAN_2026.md §5 | PiP drag via compositor-driven move | accepted | check_pip_contract.sh PASS | PASS | scripts/check_pip_contract.sh | headless contract only; desktop smoke remains manual |
| PIP-006 | PIP_IMPLEMENTATION_PLAN_2026.md §5 | Light/dark/accent applies automatically | accepted | check_pip_contract.sh PASS | PASS | scripts/check_pip_contract.sh | headless contract only; desktop smoke remains manual |
| PIP-007 | PIP_IMPLEMENTATION_PLAN_2026.md §5 | Build and headless checks pass | accepted | check_pip_contract.sh PASS | PASS | scripts/check_pip_contract.sh | headless contract only; desktop smoke remains manual |
| PIP-008 | PIP_IMPLEMENTATION_PLAN_2026.md §5 | Album scrim play buttons dispatch correct callback | accepted | check_pip_contract.sh PASS | PASS | scripts/check_pip_contract.sh | headless contract only; desktop smoke remains manual |
| RUN-001 | tools/compare_lollypop.py / METRICS_COMPARISON.md | 120-track scan (launch to final row) | <1.0 s | 0.725s median | PASS | scan trials, isolated HOME/DBus/Broadway | corpus=120 synthetic identical FLACs, 5 trials per variant; stops at final DB row, not UI/artwork readiness |
| RUN-002 | tools/compare_lollypop.py / METRICS_COMPARISON.md | D-Bus readiness (cold start) | lower than Python by >5% | C++ 0.261s / Python 0.533s [0.49x C++/Python (C++ lower)] | PASS | tools/compare_lollypop.py results.json median |  |
| RUN-003 | tools/compare_lollypop.py / METRICS_COMPARISON.md | Peer.Ping latency | lower than Python by >5% | C++ 2.4 ms / Python 2.4 ms [1.04x C++/Python (within 5% noise band)] | INFO | tools/compare_lollypop.py results.json median | near-tie is informational, not a gate |
| RUN-004 | tools/compare_lollypop.py / METRICS_COMPARISON.md | Idle RSS | lower than Python by >5% | C++ 96.9 MB / Python 122.3 MB [0.79x C++/Python (C++ lower)] | PASS | tools/compare_lollypop.py results.json median |  |
| RUN-005 | tools/compare_lollypop.py / METRICS_COMPARISON.md | Peak RSS (launch to sample) | lower than Python by >5% | C++ 201.3 MB / Python 211.1 MB [0.95x C++/Python (within 5% noise band)] | INFO | tools/compare_lollypop.py results.json median | near-tie is informational, not a gate |
| RUN-006 | tools/compare_lollypop.py / METRICS_COMPARISON.md | Avg RSS during scan | lower than Python by >5% | C++ 87.8 MB / Python 140.5 MB [0.63x C++/Python (C++ lower)] | PASS | tools/compare_lollypop.py results.json median |  |
| RUN-007 | tools/compare_lollypop.py / METRICS_COMPARISON.md | Idle PSS | lower than Python by >5% | C++ 53.4 MB / Python 67.3 MB [0.79x C++/Python (C++ lower)] | PASS | tools/compare_lollypop.py results.json median | post-readiness idle window; scan PSS is RUN-039 |
| RUN-008 | tools/compare_lollypop.py / METRICS_COMPARISON.md | Idle CPU | lower than Python by >5% | C++ 2.8% / Python 3.9% [0.72x C++/Python (C++ lower)] | PASS | tools/compare_lollypop.py results.json median |  |
| RUN-009 | tools/compare_lollypop.py / METRICS_COMPARISON.md | CPU time (idle window) | lower than Python by >5% | C++ 0.470s / Python 0.660s [0.71x C++/Python (C++ lower)] | PASS | tools/compare_lollypop.py results.json median |  |
| RUN-010 | tools/compare_lollypop.py / METRICS_COMPARISON.md | CPU time (launch to sample) | lower than Python by >5% | C++ 0.580s / Python 0.860s [0.67x C++/Python (C++ lower)] | PASS | tools/compare_lollypop.py results.json median |  |
| RUN-011 | tools/compare_lollypop.py / METRICS_COMPARISON.md | CPU time to final row | lower than Python by >5% | C++ 0.290s / Python 1.100s [0.26x C++/Python (C++ lower)] | PASS | tools/compare_lollypop.py results.json median |  |
| RUN-012 | tools/compare_lollypop.py / METRICS_COMPARISON.md | Threads | lower than Python by >5% | C++ 23.3 / Python 19.4 [1.20x C++/Python (C++ higher)] | REGRESSION | tools/compare_lollypop.py results.json median | C++ currently runs more threads than Python |
| RUN-013 | tools/compare_lollypop.py / METRICS_COMPARISON.md | Minor faults (run) | lower than Python by >5% | C++ 24,112 / Python 39,030 [0.62x C++/Python (C++ lower)] | PASS | tools/compare_lollypop.py results.json median |  |
| RUN-014 | tools/compare_lollypop.py / METRICS_COMPARISON.md | Major faults (run) | lower than Python by >5% | C++ 0 / Python 0 [ratio unavailable] | INFO | tools/compare_lollypop.py results.json median | near-tie is informational, not a gate |
| RUN-015 | tools/compare_lollypop.py / METRICS_COMPARISON.md | Voluntary context switches | lower than Python by >5% | C++ 552 / Python 1,022 [0.54x C++/Python (C++ lower)] | PASS | tools/compare_lollypop.py results.json median |  |
| RUN-016 | tools/compare_lollypop.py / METRICS_COMPARISON.md | Nonvoluntary context switches | lower than Python by >5% | C++ 16 / Python 43 [0.37x C++/Python (C++ lower)] | PASS | tools/compare_lollypop.py results.json median |  |
| RUN-017 | tools/compare_lollypop.py / METRICS_COMPARISON.md | IO rchar (run) | lower than Python by >5% | C++ 7.71 MiB / Python 15.59 MiB [0.49x C++/Python (C++ lower)] | PASS | tools/compare_lollypop.py results.json median |  |
| RUN-018 | tools/compare_lollypop.py / METRICS_COMPARISON.md | IO wchar (run) | lower than Python by >5% | C++ 3.22 MiB / Python 3.27 MiB [0.99x C++/Python (within 5% noise band)] | INFO | tools/compare_lollypop.py results.json median | near-tie is informational, not a gate |
| RUN-019 | tools/compare_lollypop.py / METRICS_COMPARISON.md | IO rchar to final row | lower than Python by >5% | C++ 10.70 MiB / Python 26.62 MiB [0.40x C++/Python (C++ lower)] | PASS | tools/compare_lollypop.py results.json median |  |
| RUN-020 | tools/compare_lollypop.py / METRICS_COMPARISON.md | Faults to final row | lower than Python by >5% | C++ 22,574 / Python 42,355 [0.53x C++/Python (C++ lower)] | PASS | tools/compare_lollypop.py results.json median |  |
| RUN-036 | tools/compare_lollypop.py / METRICS_COMPARISON.md | D-Bus readiness (scan mode) | lower than Python by >5% | C++ 0.263s / Python 0.532s [0.49x C++/Python (C++ lower)] | PASS | tools/compare_lollypop.py results.json median |  |
| RUN-037 | tools/compare_lollypop.py / METRICS_COMPARISON.md | Peer.Ping latency (scan mode) | lower than Python by >5% | C++ 2.3 ms / Python 2.2 ms [1.04x C++/Python (within 5% noise band)] | INFO | tools/compare_lollypop.py results.json median | near-tie is informational, not a gate |
| RUN-038 | tools/compare_lollypop.py / METRICS_COMPARISON.md | Peak RSS during scan | lower than Python by >5% | C++ 218.7 MB / Python 210.8 MB [1.04x C++/Python (within 5% noise band)] | INFO | tools/compare_lollypop.py results.json median | cold-cache gst-plugin-scan spike affects both variants; near-ties are INFO |
| RUN-039 | tools/compare_lollypop.py / METRICS_COMPARISON.md | Avg PSS during scan | lower than Python by >5% | C++ 47.9 MB / Python 78.4 MB [0.61x C++/Python (C++ lower)] | PASS | tools/compare_lollypop.py results.json median |  |
| RUN-021 | tools/compare_lollypop.py / METRICS_COMPARISON.md | Scan after D-Bus ready | lower than Python by >5% | C++ 0.452s / Python 0.974s [0.46x C++/Python (C++ lower)] | PASS | derived median of scan_ready_s - dbus_ready_s |  |
| RUN-022 | tools/compare_lollypop.py / METRICS_COMPARISON.md | C++ scan worker total | <1.0 s | 0.016s | PASS | LOLLYPOP_CPP_TIMING phase markers |  |
| RUN-023 | tools/compare_lollypop.py / METRICS_COMPARISON.md | C++ phase: Backend initialize | informational | 0.339s | INFO | LOLLYPOP_CPP_TIMING phase markers |  |
| RUN-024 | tools/compare_lollypop.py / METRICS_COMPARISON.md | C++ phase: Initial scan timer wait | informational | 0.100s | INFO | LOLLYPOP_CPP_TIMING phase markers |  |
| RUN-025 | tools/compare_lollypop.py / METRICS_COMPARISON.md | C++ phase: Scan request -> worker | informational | 0.000s | INFO | LOLLYPOP_CPP_TIMING phase markers |  |
| RUN-026 | tools/compare_lollypop.py / METRICS_COMPARISON.md | C++ phase: Traversal + TagLib | informational | 0.016s | INFO | LOLLYPOP_CPP_TIMING phase markers |  |
| RUN-027 | tools/compare_lollypop.py / METRICS_COMPARISON.md | C++ phase: SQLite commit | informational | 0.000s | INFO | LOLLYPOP_CPP_TIMING phase markers |  |
| RUN-028 | tools/compare_lollypop.py / METRICS_COMPARISON.md | C++ phase: Commit -> callback | informational | 0.000s | INFO | LOLLYPOP_CPP_TIMING phase markers |  |
| RUN-029 | tools/compare_lollypop.py / METRICS_COMPARISON.md | C++ phase: Post-scan work | informational | 0.004s | INFO | LOLLYPOP_CPP_TIMING phase markers |  |
| RUN-030 | tools/compare_lollypop.py / METRICS_COMPARISON.md | DB + WAL footprint | lower than Python by >5% | C++ 539 KiB / Python 88 KiB [6.13x C++/Python (C++ higher)] | REGRESSION | final scan trial DB stats | C++ uses WAL mode, FTS tables and 9 indexes; deliberate search tradeoff |
| RUN-031 | tools/compare_lollypop.py / METRICS_COMPARISON.md | Database integrity | ok | C++ {'ok'} / Python ['ok'] | PASS | PRAGMA integrity_check |  |
| RUN-032 | tools/compare_lollypop.py / METRICS_COMPARISON.md | Generic log errors (median/trial) | 0 | C++ 0 / Python 1 | PASS | benchmark log scan, median per trial | one Broadway size/position ERROR per Python trial; summed raw lines are not used |
| RUN-040 | tools/compare_lollypop.py / METRICS_COMPARISON.md | GTK/GObject criticals (median/trial) | 0 | C++ 0 / Python 0 | PASS | benchmark log scan, median per trial | criticals are counted separately from generic ERROR/Traceback lines |
| RUN-033 | tools/compare_lollypop.py / METRICS_COMPARISON.md | Application exit code | informational | C++ [-15] / Python [0] | INFO | benchmark process exit | C++ -15 is the harness SIGTERM after sampling, not a crash |
| RUN-034 | tools/compare_lollypop.py / METRICS_COMPARISON.md | IO read_bytes (run) | informational | C++ 0.00 MiB / Python 0.00 MiB | INFO | Linux /proc/<pid>/io aggregated over process tree |  |
| RUN-035 | tools/compare_lollypop.py / METRICS_COMPARISON.md | IO write_bytes (run) | informational | C++ 0.00 MiB / Python 0.00 MiB | INFO | Linux /proc/<pid>/io aggregated over process tree |  |
| TST-000 | tools/compare_lollypop.py correctness gates | Registered vs executed CTest accounting | 12 registered CTest entries all executed | 7 test binaries + 5 check scripts = 12 executed | PASS | tests/CMakeLists.txt + tools/compare_lollypop.py CHECK_SCRIPTS | CTest entries include both test binaries and check scripts; failures stay visible below |
| TST-test_authority | tools/compare_lollypop.py correctness gates | C++ test: test_authority | PASS | rc=0 in 0.07s | PASS | build-release test binary |  |
| TST-test_backend | tools/compare_lollypop.py correctness gates | C++ test: test_backend | PASS | rc=0 in 0.11s | PASS | build-release test binary |  |
| TST-test_eventbus | tools/compare_lollypop.py correctness gates | C++ test: test_eventbus | PASS | rc=0 in 0.01s | PASS | build-release test binary |  |
| TST-test_layout_stress | tools/compare_lollypop.py correctness gates | C++ test: test_layout_stress | PASS | rc=0 in 0.00s | PASS | build-release test binary |  |
| TST-test_queue_manager | tools/compare_lollypop.py correctness gates | C++ test: test_queue_manager | PASS | rc=0 in 0.01s | PASS | build-release test binary |  |
| TST-test_scan_incremental | tools/compare_lollypop.py correctness gates | C++ test: test_scan_incremental | PASS | rc=0 in 0.11s | PASS | build-release test binary |  |
| TST-test_seek | tools/compare_lollypop.py correctness gates | C++ test: test_seek | PASS | rc=0 in 0.05s | PASS | build-release test binary |  |
| CHK-check_design_consistency.sh | tools/compare_lollypop.py correctness gates | Check script: check_design_consistency.sh | PASS | rc=0 in 0.04s | PASS | registered CTest script |  |
| CHK-check_theme_contrast.py | tools/compare_lollypop.py correctness gates | Check script: check_theme_contrast.py | PASS | rc=0 in 0.03s | PASS | registered CTest script |  |
| CHK-rtl_smoke_check.sh | tools/compare_lollypop.py correctness gates | Check script: rtl_smoke_check.sh | PASS | rc=0 in 0.02s | PASS | registered CTest script |  |
| CHK-check_pip_contract.sh | tools/compare_lollypop.py correctness gates | Check script: check_pip_contract.sh | PASS | rc=0 in 0.10s | PASS | registered CTest script |  |
| CHK-check_production_metrics.py | tools/compare_lollypop.py correctness gates | Check script: check_production_metrics.py | PASS | rc=0 in 0.10s | PASS | registered CTest script |  |
| COD-source_files | METRICS_COMPARISON.md code/maintenance and build/static analysis | source files | informational proxy, not a gate | C++ 161 / Python 219 | INFO | source regex inventory | proxy values only; excluded from quality gates |
| COD-source_loc | METRICS_COMPARISON.md code/maintenance and build/static analysis | source loc | informational proxy, not a gate | C++ 38306 / Python 46486 | INFO | source regex inventory | proxy values only; excluded from quality gates |
| COD-source_bytes | METRICS_COMPARISON.md code/maintenance and build/static analysis | source bytes | informational proxy, not a gate | C++ 1421468 / Python 1715718 | INFO | source regex inventory | proxy values only; excluded from quality gates |
| COD-complexity_score | METRICS_COMPARISON.md code/maintenance and build/static analysis | complexity score | informational proxy, not a gate | C++ 4706 / Python 6426 | INFO | source regex inventory | proxy values only; excluded from quality gates |
| COD-complexity_per_kloc | METRICS_COMPARISON.md code/maintenance and build/static analysis | complexity per kloc | informational proxy, not a gate | C++ 122.9 / Python 138.2 | INFO | source regex inventory | proxy values only; excluded from quality gates |
| COD-edges | METRICS_COMPARISON.md code/maintenance and build/static analysis | edges | informational proxy, not a gate | C++ 575 / Python 1423 | INFO | source regex inventory | proxy values only; excluded from quality gates |
| COD-external_edges | METRICS_COMPARISON.md code/maintenance and build/static analysis | external edges | informational proxy, not a gate | C++ 179 / Python 185 | INFO | source regex inventory | proxy values only; excluded from quality gates |
| COD-unique_dependencies | METRICS_COMPARISON.md code/maintenance and build/static analysis | unique dependencies | informational proxy, not a gate | C++ 25 / Python 9 | INFO | source regex inventory | proxy values only; excluded from quality gates |
| COD-classes | METRICS_COMPARISON.md code/maintenance and build/static analysis | classes | informational proxy, not a gate | C++ 322 / Python 292 | INFO | source regex inventory | proxy values only; excluded from quality gates |
| COD-functions | METRICS_COMPARISON.md code/maintenance and build/static analysis | functions | informational proxy, not a gate | C++ 1221 / Python 2524 | INFO | source regex inventory | proxy values only; excluded from quality gates |
| COD-public_symbols | METRICS_COMPARISON.md code/maintenance and build/static analysis | public symbols | informational proxy, not a gate | C++ 322 / Python 1255 | INFO | source regex inventory | proxy values only; excluded from quality gates |
| COD-registered_tests | METRICS_COMPARISON.md code/maintenance and build/static analysis | registered tests | informational proxy, not a gate | C++ 12 / Python 0 | INFO | source regex inventory | proxy values only; excluded from quality gates |
| FEA-MPRIS | METRICS_COMPARISON.md code/maintenance and build/static analysis | Feature signal: MPRIS | informational proxy, not a gate | C++ 392 hits / Python 48 hits | INFO | source-level keyword detection | keyword hits only; no behavioural verification or parity gate |
| FEA-Lyrics | METRICS_COMPARISON.md code/maintenance and build/static analysis | Feature signal: Lyrics | informational proxy, not a gate | C++ 1043 hits / Python 214 hits | INFO | source-level keyword detection | keyword hits only; no behavioural verification or parity gate |
| FEA-Artwork cache | METRICS_COMPARISON.md code/maintenance and build/static analysis | Feature signal: Artwork cache | informational proxy, not a gate | C++ 127 hits / Python 904 hits | INFO | source-level keyword detection | keyword hits only; no behavioural verification or parity gate |
| FEA-Queue | METRICS_COMPARISON.md code/maintenance and build/static analysis | Feature signal: Queue | informational proxy, not a gate | C++ 1056 hits / Python 213 hits | INFO | source-level keyword detection | keyword hits only; no behavioural verification or parity gate |
| FEA-Smart playlists | METRICS_COMPARISON.md code/maintenance and build/static analysis | Feature signal: Smart playlists | informational proxy, not a gate | C++ 28 hits / Python 26 hits | INFO | source-level keyword detection | keyword hits only; no behavioural verification or parity gate |
| FEA-Radio / podcasts | METRICS_COMPARISON.md code/maintenance and build/static analysis | Feature signal: Radio / podcasts | informational proxy, not a gate | C++ 0 hits / Python 109 hits | INFO | source-level keyword detection | keyword hits only; no behavioural verification or parity gate |
| FEA-Last.fm / scrobbling | METRICS_COMPARISON.md code/maintenance and build/static analysis | Feature signal: Last.fm / scrobbling | informational proxy, not a gate | C++ 0 hits / Python 224 hits | INFO | source-level keyword detection | keyword hits only; no behavioural verification or parity gate |
| FEA-MusicBrainz | METRICS_COMPARISON.md code/maintenance and build/static analysis | Feature signal: MusicBrainz | informational proxy, not a gate | C++ 23 hits / Python 57 hits | INFO | source-level keyword detection | keyword hits only; no behavioural verification or parity gate |
| FEA-Visualizer | METRICS_COMPARISON.md code/maintenance and build/static analysis | Feature signal: Visualizer | informational proxy, not a gate | C++ 235 hits / Python 74 hits | INFO | source-level keyword detection | keyword hits only; no behavioural verification or parity gate |
| FEA-PiP window | METRICS_COMPARISON.md code/maintenance and build/static analysis | Feature signal: PiP window | informational proxy, not a gate | C++ 84 hits / Python 23 hits | INFO | source-level keyword detection | keyword hits only; no behavioural verification or parity gate |
| FEA-Synced lyrics | METRICS_COMPARISON.md code/maintenance and build/static analysis | Feature signal: Synced lyrics | informational proxy, not a gate | C++ 189 hits / Python 6 hits | INFO | source-level keyword detection | keyword hits only; no behavioural verification or parity gate |
| FEA-File watcher | METRICS_COMPARISON.md code/maintenance and build/static analysis | Feature signal: File watcher | informational proxy, not a gate | C++ 86 hits / Python 18 hits | INFO | source-level keyword detection | keyword hits only; no behavioural verification or parity gate |
| FEA-Incremental scan cache | METRICS_COMPARISON.md code/maintenance and build/static analysis | Feature signal: Incremental scan cache | informational proxy, not a gate | C++ 29 hits / Python 172 hits | INFO | source-level keyword detection | keyword hits only; no behavioural verification or parity gate |
| BUI-001 | METRICS_COMPARISON.md code/maintenance and build/static analysis | Clean configure | PASS | 0.430s | PASS | clean CMake configure |  |
| BUI-002 | METRICS_COMPARISON.md code/maintenance and build/static analysis | Clean build | PASS | 51.970s | PASS | clean CMake build |  |
| STA-001 | METRICS_COMPARISON.md code/maintenance and build/static analysis | clang-tidy file coverage | 82/82 | 40/82 | REGRESSION | clang-tidy sample | sample only; full tree not analysed |
| STA-002 | METRICS_COMPARISON.md code/maintenance and build/static analysis | clang-tidy errors | 0 | 15 | REGRESSION | clang-tidy sample | pre-existing diagnostics remain |
| STA-003 | METRICS_COMPARISON.md code/maintenance and build/static analysis | clang-tidy warnings | 0 | 1367 | REGRESSION | clang-tidy sample | informational quality debt |
| COV-001 | METRICS_COMPARISON.md code/maintenance and build/static analysis | gcov line coverage | >=80% | build-release has no .gcda files; rebuild with --coverage to collect gcov data | NOT_MEASURED | gcov | build-release is not instrumented |
| COV-002 | METRICS_COMPARISON.md code/maintenance and build/static analysis | gcov branch coverage | >=70% | - | NOT_MEASURED | gcov -b |  |
| SEC-001 | METRICS_COMPARISON.md code/maintenance and build/static analysis | Dependency CVE scan | 0 known vulnerabilities | no CVE scanner installed; dependency CVE scan not run | NOT_MEASURED | pip-audit / osv-scanner / trivy | no scanner installed in this environment |
| NB-001 | METRICS_COMPARISON.md caveats | First paint / frame time | measured | needs compositor automation and screen capture | NOT_MEASURED | requires a dedicated harness | explicitly out of scope for the headless benchmark |
| NB-002 | METRICS_COMPARISON.md caveats | Audio playback quality / glitches | measured | no audio device or playback harness | NOT_MEASURED | requires a dedicated harness | explicitly out of scope for the headless benchmark |
| NB-003 | METRICS_COMPARISON.md caveats | Real network artwork/lyrics | measured | private bus and no network calls exercised | NOT_MEASURED | requires a dedicated harness | explicitly out of scope for the headless benchmark |
| NB-004 | METRICS_COMPARISON.md caveats | MPRIS control from external clients | measured | only readiness and Peer.Ping measured | NOT_MEASURED | requires a dedicated harness | explicitly out of scope for the headless benchmark |
| NB-005 | METRICS_COMPARISON.md caveats | Energy / power consumption | measured | no instrumented power meter | NOT_MEASURED | requires a dedicated harness | explicitly out of scope for the headless benchmark |
| NB-006 | METRICS_COMPARISON.md caveats | Library schema migrations | measured | fresh isolated DBs only | NOT_MEASURED | requires a dedicated harness | explicitly out of scope for the headless benchmark |

## Remaining work

- **PARTIAL** `DSH-001` Text scale 100/150/200% — Runtime clipping/overlap needs a desktop session
- **PARTIAL** `DSH-002` RTL smoke pass
- **PARTIAL** `DSH-003` Colour schemes and accents
- **PARTIAL** `DSH-004` Focus and keyboard pass
- **PARTIAL** `DSH-005` Reduced motion
- **PARTIAL** `DSH-006` Long names, missing art, large queue
- **NOT_MEASURED** `S12-001` Crash probability (UI) — SIGTERM from the harness is not a crash; rule of three puts the 95% upper bound near 15% for 20 clean sessions, so roughly 600 clean sessions would be needed to bound 0.5%
- **REGRESSION** `S12-004` CSS correctness — single focus ring
- **REGRESSION** `S12-006` Typography fidelity — font file is bundled but no FcConfigAppFontAddFile call was found
- **REGRESSION** `S12-007` Focus-ring treatments
- **REGRESSION** `S12-010` Callback safety — widget-scoped callbacks are not counted; service callbacks are
- **REGRESSION** `RUN-012` Threads — C++ currently runs more threads than Python
- **REGRESSION** `RUN-030` DB + WAL footprint — C++ uses WAL mode, FTS tables and 9 indexes; deliberate search tradeoff
- **REGRESSION** `STA-001` clang-tidy file coverage — sample only; full tree not analysed
- **REGRESSION** `STA-002` clang-tidy errors — pre-existing diagnostics remain
- **REGRESSION** `STA-003` clang-tidy warnings — informational quality debt
- **NOT_MEASURED** `COV-001` gcov line coverage — build-release is not instrumented
- **NOT_MEASURED** `COV-002` gcov branch coverage
- **NOT_MEASURED** `SEC-001` Dependency CVE scan — no scanner installed in this environment
- **NOT_MEASURED** `NB-001` First paint / frame time — explicitly out of scope for the headless benchmark
- **NOT_MEASURED** `NB-002` Audio playback quality / glitches — explicitly out of scope for the headless benchmark
- **NOT_MEASURED** `NB-003` Real network artwork/lyrics — explicitly out of scope for the headless benchmark
- **NOT_MEASURED** `NB-004` MPRIS control from external clients — explicitly out of scope for the headless benchmark
- **NOT_MEASURED** `NB-005` Energy / power consumption — explicitly out of scope for the headless benchmark
- **NOT_MEASURED** `NB-006` Library schema migrations — explicitly out of scope for the headless benchmark
