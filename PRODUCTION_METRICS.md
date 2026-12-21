# Production metric coverage report

Generated: 2026-12-21 10:28:34 UTC  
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
| PASS | 22 |
| FAIL | 5 |
| REGRESSION | 4 |
| PARTIAL | 5 |
| NOT_MEASURED | 31 |
| INFO | 0 |
| **Total** | **67** |

## Registry

| ID | Source | Metric | Target | Observed | Status | Gate | Notes |
|---|---|---|---|---|---|---|---|
| DES-001 | docs/design-rules.yaml §acceptance_metrics | Duplicate font token families | 0 | 0 | PASS | static CSS token inventory |  |
| DES-002 | docs/design-rules.yaml §acceptance_metrics; APPLE_DESIGN_EXTRACTION_ACTION_PLAN.md §7 | Raw hex colours outside token definitions | 0 | 2 | FAIL | non-:root CSS lines |  |
| DES-003 | docs/design-rules.yaml §acceptance_metrics; APPLE_DESIGN_EXTRACTION_ACTION_PLAN.md §7 | Focusable custom widgets without accessible names | 0 | 0 | PASS | source accessibility helper scan |  |
| DES-004 | docs/design-rules.yaml §acceptance_metrics; APPLE_DESIGN_EXTRACTION_ACTION_PLAN.md §7 | Focusable custom widgets without focus-visible styling | 0 | 0 | PASS | CSS selector scan using --border-focus |  |
| DES-005 | docs/design-rules.yaml §acceptance_metrics; APPLE_DESIGN_EXTRACTION_ACTION_PLAN.md §7 | GTK criticals/assertions in smoke flow | 0 | C++ - / Python - (median/trial) | NOT_MEASURED | headless Broadway startup+scan logs | generic ERROR lines are tracked separately as RUN-032; SIGTERM is not a crash |
| DES-006 | docs/design-rules.yaml §acceptance_metrics; APPLE_DESIGN_EXTRACTION_ACTION_PLAN.md §7 | Components with documented state matrix | 100% | 100% | PASS | design-rules.yaml components vs component_state_matrix.md | missing: none |
| DES-007 | docs/design-rules.yaml §acceptance_metrics; APPLE_DESIGN_EXTRACTION_ACTION_PLAN.md §7 | Hover-only controls | 0 | 0 | PASS | CSS reveal-on-hover rules must have focus companion |  |
| DES-008 | APPLE_DESIGN_EXTRACTION_ACTION_PLAN.md §7; docs/copy_audit.md | User-visible strings with implementation jargon | 0 | 0 | PASS | UI string-literal scan, logs/action IDs excluded |  |
| THM-001 | THEME_AND_COLOR_PLAN.md §11 | Raw RGBA outside token definitions | 0 | 6 | FAIL | check_theme_contrast.py + CSS scan |  |
| THM-002 | THEME_AND_COLOR_PLAN.md §11 | Body-text contrast failures | 0 | 0 | FAIL | check_theme_contrast.py |  |
| THM-003 | THEME_AND_COLOR_PLAN.md §11 | Hardcoded accent in canvas widgets | 0 | 0 | PASS | waveform/progress source scan |  |
| THM-004 | THEME_AND_COLOR_PLAN.md §11 | Accent tokens emitted | 9 | 9 | PASS | design_tokens.hpp token table |  |
| THM-005 | THEME_AND_COLOR_PLAN.md §11 | Schemes verified | 2 | 0 | FAIL | dark_colors/light_colors tables |  |
| THM-006 | THEME_AND_COLOR_PLAN.md §11 | Undefined CSS variables | 0 | 0 | PASS | var(--*) vs declared token inventory |  |
| DSH-001 | docs/design_smoke_checklist.md §1 | Text scale 100/150/200% | headless tokens + runtime checklist | 3/3 token scales in test_layout_stress.cpp; runtime sign-off absent | PARTIAL | layout_stress_tests + manual checklist | Runtime clipping/overlap needs a desktop session |
| DSH-002 | docs/design_smoke_checklist.md §2 | RTL smoke pass | all listed surfaces verified | headless RTL greps PASS; runtime sign-off absent | FAIL | rtl_smoke_check.sh + manual checklist |  |
| DSH-003 | docs/design_smoke_checklist.md §2b | Colour schemes and accents | 2 schemes + 9 accents | 0 schemes / 9 accents in token layer; runtime sign-off absent | PARTIAL | check_theme_contrast.py + manual checklist |  |
| DSH-004 | docs/design_smoke_checklist.md §3 | Focus and keyboard pass | all focusable controls reachable and named | 0 unnamed widgets; runtime keyboard sign-off absent | PARTIAL | static focus/accessibility checks + manual checklist |  |
| DSH-005 | docs/design_smoke_checklist.md §4 | Reduced motion | transitions/animations collapse to 1ms | 1ms override present; runtime setting sign-off absent | PARTIAL | design consistency script + manual checklist |  |
| DSH-006 | docs/design_smoke_checklist.md §5 | Long names, missing art, large queue | 1000-track stress data + visual pass | 1000 generated tracks in layout stress harness; runtime visual pass absent | PARTIAL | test_layout_stress + manual checklist |  |
| S12-001 | Frontend_Backend_Analysis.md §12 | Crash probability (UI) | <0.5% per session | NOT MEASURED; 0/0 headless sessions completed without a crash | NOT_MEASURED | headless benchmark sessions | SIGTERM from the harness is not a crash; rule of three puts the 95% upper bound near 300% for 0 clean sessions, so roughly 600 clean sessions would be needed to bound 0.5% |
| S12-002 | Frontend_Backend_Analysis.md §12 | TrackRow menu ownership | no ambiguous ownership | single menu factory + destructor/destroy-notify registry cleanup | PASS | TrackRow.cpp static lifecycle check |  |
| S12-003 | Frontend_Backend_Analysis.md §12 | Queue scalability | 5000+ tracks | 5000-track QueueManager test present; suite not measured | NOT_MEASURED | test_queue_manager.cpp ScalesTo5000Tracks |  |
| S12-004 | Frontend_Backend_Analysis.md §12 | CSS correctness | 95% | 38% (3/8 gates) | REGRESSION | static CSS/design gate aggregate | design consistency, theme contrast, RTL, raw hex/rgba, single focus ring |
| S12-005 | Frontend_Backend_Analysis.md §12 | Typography token families | 1 | 1 | PASS | canonical --font-* family vs deprecated aliases |  |
| S12-006 | Frontend_Backend_Analysis.md §12 | Typography fidelity | 95% | 67% | REGRESSION | 15 scaled tokens, no literal sizes, bundled font, runtime font registration | font file is bundled but no FcConfigAppFontAddFile call was found |
| S12-007 | Frontend_Backend_Analysis.md §12 | Focus-ring treatments | 1 | 4 | REGRESSION | focus-visible declarations using --border-focus |  |
| S12-008 | Frontend_Backend_Analysis.md §12 | Custom widgets with accessible names | 100% | 100% (6 audited widgets) | PASS | accessibility helper scan |  |
| S12-009 | Frontend_Backend_Analysis.md §12 | Hover-only controls | 0 | 0 | PASS | CSS hover/focus companion scan |  |
| S12-010 | Frontend_Backend_Analysis.md §12 | Callback safety | 80% | 28% (5/18 backend service callbacks lifetime-guarded) | REGRESSION | static backend callback capture scan | widget-scoped callbacks are not counted; service callbacks are |
| S12-011 | Frontend_Backend_Analysis.md §12 | Backend batching reliability/throughput | reliable batching with visible errors | 500/query chunking below bind limit; prepare/bind/step errors logged; 1050-ID test | PASS | storage/src/manager.cpp + StorageBatchTest.LargeLookupAndUnboundedPagination |  |
| PIP-001 | PIP_IMPLEMENTATION_PLAN_2026.md §5 | PiP opens with current track, artwork, lyrics and queue | accepted | check_pip_contract.sh PASS | PASS | scripts/check_pip_contract.sh | headless contract only; desktop smoke remains manual |
| PIP-002 | PIP_IMPLEMENTATION_PLAN_2026.md §5 | Every visible control and shortcut is bound | accepted | check_pip_contract.sh PASS | PASS | scripts/check_pip_contract.sh | headless contract only; desktop smoke remains manual |
| PIP-003 | PIP_IMPLEMENTATION_PLAN_2026.md §5 | Bottom-bar toggle reflects real PiP visibility | accepted | check_pip_contract.sh PASS | PASS | scripts/check_pip_contract.sh | headless contract only; desktop smoke remains manual |
| PIP-004 | PIP_IMPLEMENTATION_PLAN_2026.md §5 | Fullscreen and PiP share factories/close control/queue rows | accepted | check_pip_contract.sh PASS | PASS | scripts/check_pip_contract.sh | headless contract only; desktop smoke remains manual |
| PIP-005 | PIP_IMPLEMENTATION_PLAN_2026.md §5 | PiP drag via compositor-driven move | accepted | check_pip_contract.sh PASS | PASS | scripts/check_pip_contract.sh | headless contract only; desktop smoke remains manual |
| PIP-006 | PIP_IMPLEMENTATION_PLAN_2026.md §5 | Light/dark/accent applies automatically | accepted | check_pip_contract.sh PASS | PASS | scripts/check_pip_contract.sh | headless contract only; desktop smoke remains manual |
| PIP-007 | PIP_IMPLEMENTATION_PLAN_2026.md §5 | Build and headless checks pass | accepted | check_pip_contract.sh PASS | PASS | scripts/check_pip_contract.sh | headless contract only; desktop smoke remains manual |
| PIP-008 | PIP_IMPLEMENTATION_PLAN_2026.md §5 | Album scrim play buttons dispatch correct callback | accepted | check_pip_contract.sh PASS | PASS | scripts/check_pip_contract.sh | headless contract only; desktop smoke remains manual |
| RUN-000 | tools/compare_lollypop.py / METRICS_COMPARISON.md | Runtime benchmark metrics | all measured | results.json missing | NOT_MEASURED | --results path | Run tools/compare_lollypop.py all first |
| TST-000 | tools/compare_lollypop.py correctness gates | C++ tests and check scripts | all pass | results.json missing | NOT_MEASURED | --results path |  |
| COD-source_files | METRICS_COMPARISON.md code/maintenance and build/static analysis | source files | informational proxy, not a gate | C++ None / Python None | NOT_MEASURED | source regex inventory | proxy values only; excluded from quality gates |
| COD-source_loc | METRICS_COMPARISON.md code/maintenance and build/static analysis | source loc | informational proxy, not a gate | C++ None / Python None | NOT_MEASURED | source regex inventory | proxy values only; excluded from quality gates |
| COD-source_bytes | METRICS_COMPARISON.md code/maintenance and build/static analysis | source bytes | informational proxy, not a gate | C++ None / Python None | NOT_MEASURED | source regex inventory | proxy values only; excluded from quality gates |
| COD-complexity_score | METRICS_COMPARISON.md code/maintenance and build/static analysis | complexity score | informational proxy, not a gate | C++ None / Python None | NOT_MEASURED | source regex inventory | proxy values only; excluded from quality gates |
| COD-complexity_per_kloc | METRICS_COMPARISON.md code/maintenance and build/static analysis | complexity per kloc | informational proxy, not a gate | C++ None / Python None | NOT_MEASURED | source regex inventory | proxy values only; excluded from quality gates |
| COD-edges | METRICS_COMPARISON.md code/maintenance and build/static analysis | edges | informational proxy, not a gate | C++ None / Python None | NOT_MEASURED | source regex inventory | proxy values only; excluded from quality gates |
| COD-external_edges | METRICS_COMPARISON.md code/maintenance and build/static analysis | external edges | informational proxy, not a gate | C++ None / Python None | NOT_MEASURED | source regex inventory | proxy values only; excluded from quality gates |
| COD-unique_dependencies | METRICS_COMPARISON.md code/maintenance and build/static analysis | unique dependencies | informational proxy, not a gate | C++ None / Python None | NOT_MEASURED | source regex inventory | proxy values only; excluded from quality gates |
| COD-classes | METRICS_COMPARISON.md code/maintenance and build/static analysis | classes | informational proxy, not a gate | C++ None / Python None | NOT_MEASURED | source regex inventory | proxy values only; excluded from quality gates |
| COD-functions | METRICS_COMPARISON.md code/maintenance and build/static analysis | functions | informational proxy, not a gate | C++ None / Python None | NOT_MEASURED | source regex inventory | proxy values only; excluded from quality gates |
| COD-public_symbols | METRICS_COMPARISON.md code/maintenance and build/static analysis | public symbols | informational proxy, not a gate | C++ None / Python None | NOT_MEASURED | source regex inventory | proxy values only; excluded from quality gates |
| COD-registered_tests | METRICS_COMPARISON.md code/maintenance and build/static analysis | registered tests | informational proxy, not a gate | C++ None / Python None | NOT_MEASURED | source regex inventory | proxy values only; excluded from quality gates |
| BUI-001 | METRICS_COMPARISON.md code/maintenance and build/static analysis | Clean configure | PASS | not measured | NOT_MEASURED | clean CMake configure |  |
| BUI-002 | METRICS_COMPARISON.md code/maintenance and build/static analysis | Clean build | PASS | not measured | NOT_MEASURED | clean CMake build |  |
| STA-001 | METRICS_COMPARISON.md code/maintenance and build/static analysis | clang-tidy file coverage | 0 | not available | NOT_MEASURED | clang-tidy |  |
| STA-002 | METRICS_COMPARISON.md code/maintenance and build/static analysis | clang-tidy errors | 0 | not available | NOT_MEASURED | clang-tidy |  |
| STA-003 | METRICS_COMPARISON.md code/maintenance and build/static analysis | clang-tidy warnings | 0 | not available | NOT_MEASURED | clang-tidy |  |
| COV-001 | METRICS_COMPARISON.md code/maintenance and build/static analysis | gcov line coverage | >=80% | not measured | NOT_MEASURED | gcov | build-release is not instrumented |
| COV-002 | METRICS_COMPARISON.md code/maintenance and build/static analysis | gcov branch coverage | >=70% | - | NOT_MEASURED | gcov -b |  |
| SEC-001 | METRICS_COMPARISON.md code/maintenance and build/static analysis | Dependency CVE scan | 0 known vulnerabilities | not measured | NOT_MEASURED | pip-audit / osv-scanner / trivy | no scanner installed in this environment |
| NB-001 | METRICS_COMPARISON.md caveats | First paint / frame time | measured | needs compositor automation and screen capture | NOT_MEASURED | requires a dedicated harness | explicitly out of scope for the headless benchmark |
| NB-002 | METRICS_COMPARISON.md caveats | Audio playback quality / glitches | measured | no audio device or playback harness | NOT_MEASURED | requires a dedicated harness | explicitly out of scope for the headless benchmark |
| NB-003 | METRICS_COMPARISON.md caveats | Real network artwork/lyrics | measured | private bus and no network calls exercised | NOT_MEASURED | requires a dedicated harness | explicitly out of scope for the headless benchmark |
| NB-004 | METRICS_COMPARISON.md caveats | MPRIS control from external clients | measured | only readiness and Peer.Ping measured | NOT_MEASURED | requires a dedicated harness | explicitly out of scope for the headless benchmark |
| NB-005 | METRICS_COMPARISON.md caveats | Energy / power consumption | measured | no instrumented power meter | NOT_MEASURED | requires a dedicated harness | explicitly out of scope for the headless benchmark |
| NB-006 | METRICS_COMPARISON.md caveats | Library schema migrations | measured | fresh isolated DBs only | NOT_MEASURED | requires a dedicated harness | explicitly out of scope for the headless benchmark |

## Remaining work

- **FAIL** `DES-002` Raw hex colours outside token definitions
- **NOT_MEASURED** `DES-005` GTK criticals/assertions in smoke flow — generic ERROR lines are tracked separately as RUN-032; SIGTERM is not a crash
- **FAIL** `THM-001` Raw RGBA outside token definitions
- **FAIL** `THM-002` Body-text contrast failures
- **FAIL** `THM-005` Schemes verified
- **PARTIAL** `DSH-001` Text scale 100/150/200% — Runtime clipping/overlap needs a desktop session
- **FAIL** `DSH-002` RTL smoke pass
- **PARTIAL** `DSH-003` Colour schemes and accents
- **PARTIAL** `DSH-004` Focus and keyboard pass
- **PARTIAL** `DSH-005` Reduced motion
- **PARTIAL** `DSH-006` Long names, missing art, large queue
- **NOT_MEASURED** `S12-001` Crash probability (UI) — SIGTERM from the harness is not a crash; rule of three puts the 95% upper bound near 300% for 0 clean sessions, so roughly 600 clean sessions would be needed to bound 0.5%
- **NOT_MEASURED** `S12-003` Queue scalability
- **REGRESSION** `S12-004` CSS correctness — design consistency, theme contrast, RTL, raw hex/rgba, single focus ring
- **REGRESSION** `S12-006` Typography fidelity — font file is bundled but no FcConfigAppFontAddFile call was found
- **REGRESSION** `S12-007` Focus-ring treatments
- **REGRESSION** `S12-010` Callback safety — widget-scoped callbacks are not counted; service callbacks are
- **NOT_MEASURED** `RUN-000` Runtime benchmark metrics — Run tools/compare_lollypop.py all first
- **NOT_MEASURED** `TST-000` C++ tests and check scripts
- **NOT_MEASURED** `COD-source_files` source files — proxy values only; excluded from quality gates
- **NOT_MEASURED** `COD-source_loc` source loc — proxy values only; excluded from quality gates
- **NOT_MEASURED** `COD-source_bytes` source bytes — proxy values only; excluded from quality gates
- **NOT_MEASURED** `COD-complexity_score` complexity score — proxy values only; excluded from quality gates
- **NOT_MEASURED** `COD-complexity_per_kloc` complexity per kloc — proxy values only; excluded from quality gates
- **NOT_MEASURED** `COD-edges` edges — proxy values only; excluded from quality gates
- **NOT_MEASURED** `COD-external_edges` external edges — proxy values only; excluded from quality gates
- **NOT_MEASURED** `COD-unique_dependencies` unique dependencies — proxy values only; excluded from quality gates
- **NOT_MEASURED** `COD-classes` classes — proxy values only; excluded from quality gates
- **NOT_MEASURED** `COD-functions` functions — proxy values only; excluded from quality gates
- **NOT_MEASURED** `COD-public_symbols` public symbols — proxy values only; excluded from quality gates
- **NOT_MEASURED** `COD-registered_tests` registered tests — proxy values only; excluded from quality gates
- **NOT_MEASURED** `BUI-001` Clean configure
- **NOT_MEASURED** `BUI-002` Clean build
- **NOT_MEASURED** `STA-001` clang-tidy file coverage
- **NOT_MEASURED** `STA-002` clang-tidy errors
- **NOT_MEASURED** `STA-003` clang-tidy warnings
- **NOT_MEASURED** `COV-001` gcov line coverage — build-release is not instrumented
- **NOT_MEASURED** `COV-002` gcov branch coverage
- **NOT_MEASURED** `SEC-001` Dependency CVE scan — no scanner installed in this environment
- **NOT_MEASURED** `NB-001` First paint / frame time — explicitly out of scope for the headless benchmark
- **NOT_MEASURED** `NB-002` Audio playback quality / glitches — explicitly out of scope for the headless benchmark
- **NOT_MEASURED** `NB-003` Real network artwork/lyrics — explicitly out of scope for the headless benchmark
- **NOT_MEASURED** `NB-004` MPRIS control from external clients — explicitly out of scope for the headless benchmark
- **NOT_MEASURED** `NB-005` Energy / power consumption — explicitly out of scope for the headless benchmark
- **NOT_MEASURED** `NB-006` Library schema migrations — explicitly out of scope for the headless benchmark
