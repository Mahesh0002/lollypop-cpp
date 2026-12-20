# APP-1/APP-2 streaming feasibility probe results

Baseline: `main` @ `c3a0a40` working tree (dirty). Tool: `tools/stream_probe`
(standalone GStreamer pipeline: `souphttpsrc ! decodebin ! audioconvert !
audioresample ! fakesink`). Server: `tests/tools/range_http_server.py`.

## Fixtures

| File | Duration | Sample rate | SEEKTABLE | Size |
|---|---|---|---|---|
| `small-seektable.flac` | 30 s | 48 kHz | yes (100 pts) | 533,162 B |
| `small-no-seektable.flac` | 30 s | 48 kHz | no | 533,140 B |
| `large-seektable.flac` | 180 s | 96 kHz | yes (500 pts) | 6,216,010 B |

Generated locally with `ffmpeg`/`flac`; not committed to the repository.

## Local HTTP Range results (2026-12-20, this machine)

| File | Preroll | Duration | Seek 10% | Seek 50% | Seek 90% | Verdict |
|---|---|---|---|---|---|---|
| small-seektable | ok, 31 ms | 30.000 s | err 0.000 s | err 0.000 s | err 0.051 s | PASS |
| small-no-seektable | ok, 31 ms | 30.000 s | err 0.000 s | err 0.000 s | err 0.000 s | PASS |
| large-seektable | ok, 27 ms | 180.000 s | err 0.005 s | err 0.000 s | err 0.000 s | PASS |

Negative control (server with `--no-range`, HTTP 200 to Range requests):
preroll and duration succeed, all seeks fail (`RESULT FAIL`). This confirms
the gate distinguishes Range-capable endpoints.

## Gate decision (spec 5.2)

`souphttpsrc` is retained for `MediaTransport::HttpStream`. Criteria met:
206 ranges honoured; seeking succeeded on 3/3 files including one without
SEEKTABLE; seek error within ±2 s; no hang over 10 s. The `appsrc` fallback
is not required by local evidence.

## APP-2 (private Hugging Face delivery) — superseded

Completed separately against the real HF Storage Bucket
(`Lord731095/lollypop-cloud`): see
`docs/engineering/remote-flac-streaming-feasibility.md`. Headline results:
206 ranges byte-identical, seeks converge on the 410 s no-SEEKTABLE FLAC,
first request 302-redirects to `us.aws.cdn.hf.co`, expired URLs → 403.
A production `S3BucketRepositoryClient` with SigV2 presigning now exists
behind `IRepositoryClient`; app search returns bucket tracks and playback
through the controller was verified end-to-end.
