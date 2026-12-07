# Metrics comparison: lollypop-cpp vs. upstream Python Lollypop 1.4.48

This document explains where the numbers in the README come from, how the
harness runs, and which parts of the comparison are not trustworthy. The
per-metric acceptance table lives in [`PRODUCTION_METRICS.md`](PRODUCTION_METRICS.md).

## Method

- Harness: `tools/compare_lollypop.py`.
- Both players run with a throwaway `HOME`, a private D-Bus session, and the
  GTK Broadway backend, so neither can read the other's database or settings.
- A trivial 120-track FLAC corpus is generated from a single template file.
- Each player is launched, allowed to reach D-Bus name ownership, scanned, and
  sampled over a fixed post-readiness idle window.
- Reported values are medians across trials. Ratios within 5% are treated as
  ties and reported as `INFO`, not as wins.
- Raw results: `results.json` produced by the harness; the generated acceptance
  report is `PRODUCTION_METRICS.md`.

## Observed medians

| Metric | Python 1.4.48 | lollypop-cpp | Direction |
| :--- | ---: | ---: | :--- |
| Cold start (D-Bus ready) | 0.533 s | 0.261 s | faster |
| 120-track FLAC scan | 1.508 s | 0.725 s | faster |
| Idle memory (RSS / PSS) | 122.3 / 67.3 MB | 96.9 / 53.4 MB | lower |
| Peak memory (launch to sample) | 211.1 MB | 201.3 MB | roughly tied |
| Scan CPU time (to final row) | 1.100 s | 0.290 s | lower |
| Database + WAL footprint | 88 KiB | 539 KiB | larger |
| Thread count (idle window) | 19.4 | 23.3 | higher |

The database footprint is deliberately larger: the C++ build enables WAL, FTS5
tables, and nine indexes that the Python build does not create in this scenario.

## Threats to validity

- **Synthetic corpus.** All 120 files are copies of one short FLAC template.
  This measures directory traversal and insert throughput, not metadata
  diversity, artwork extraction, or incremental rescans on a real library.
- **Headless rendering.** Broadway avoids GPU compositing, shader compilation,
  and real first-paint timing. Startup numbers exclude what a desktop user
  actually waits for on screen.
- **No audio hardware.** GStreamer runs without a real sink, so playback-path
  CPU and latency are not represented.
- **Single machine.** One development host; no variance study across kernels,
  filesystems, or CPU governors.
- **Feature gap.** Upstream supports Last.fm scrobbling, radio, and podcasts.
  The C++ build does not, so it is doing less work.

## Reproducing

```bash
python3 tools/compare_lollypop.py --tracks 120 --out results.json
python3 scripts/check_production_metrics.py --results results.json
```

`PRODUCTION_METRICS.md` currently reports 26 passing gates, 0 failing, 4
regressions (quality gaps versus Python or stated targets), 6 partial gates
that need a desktop session for sign-off, and 31 metrics with no valid
headless measurement. Nothing is silently omitted: unmeasured metrics are
listed with the harness that would be required to measure them.
