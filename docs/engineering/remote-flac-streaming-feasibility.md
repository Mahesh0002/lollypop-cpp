# Remote FLAC Streaming Feasibility Report

Labels: VERIFIED (executed here), FAILED, PARTIALLY VERIFIED, NOT TESTED, PROPOSED.

## Environment

- GStreamer 1.28.10; `souphttpsrc`, `flacparse`, `flacdec`, `audioconvert`,
  `audioresample`, `autoaudiosink`, `pulsesink`, `fakesink`, `appsrc` present.
- Python GI/GStreamer available. AWS CLI v1 1.46.1, curl 8.24.
- Audio: PipeWire via PulseAudio server; default sink present. VERIFIED.
- HF bucket `Lord731095/lollypop-cloud`, endpoint
  `https://Lord731095.s3.hf.co`, object `test/range-test.flac`,
  82,038,305 bytes, `Content-Type: audio/x-flac`, region `us-east-1`.
  VERIFIED via `head-object` with profile `hf-readonly`.
- Test file: 24-bit/48 kHz stereo FLAC, 410.213 s, **no SEEKTABLE block**
  (blocks: STREAMINFO, VORBIS_COMMENT, PICTURE, PADDING). VERIFIED with
  `metaflac --list`; STREAMINFO MD5 matches the task statement.

## HTTP transport (Phase B)

Script: presign (900 s) + `urllib` range requests; no URL printed.

| Test | Result | Label |
|---|---|---|
| `bytes=0-65535` | 206, correct Content-Range/Length, bytes == local | VERIFIED |
| `bytes=41000000-41065535` | 206, correct, bytes == local | VERIFIED |
| `bytes=81900000-81965535` | 206, correct, bytes == local | VERIFIED |
| last byte | 206, correct | VERIFIED |
| beyond end | 416 | VERIFIED |
| malformed range | 400 | VERIFIED |
| HEAD on GET-presigned URL | 403 (signature is method-bound) | VERIFIED |
| GET full, first 64 KiB only | 200, `Content-Length: 82038305`, prefix matches | VERIFIED |
| tampered signature | 403 | VERIFIED |
| expired (1 s) URL | 403, distinguishable from network errors | VERIFIED |

Note: the first GET to the presigned S3 URL answers **302 to
`us.aws.cdn.hf.co`** (observed in souphttpsrc DEBUG output). Redirect
handling and an allowlist covering `*.hf.co` are therefore mandatory.

## GStreamer seeking (Phase C)

Pipeline: `souphttpsrc (automatic-redirect=true, location-trusted=false,
timeout=30, http-log-level=2) ! flacparse ! flacdec ! audioconvert !
audioresample ! fakesink sync=false`. Harness:
`tests/tools/gst_range_seek_probe.py --mode seek`. The GLib main context is
pumped during polling so bus messages are genuinely delivered (an early
harness version did not pump and could not observe bus errors; that flaw
was diagnosed and fixed before these results were recorded).

| Check | Result | Label |
|---|---|---|
| Preroll to PAUSED | completes, ~1.2 s wall incl. redirect | VERIFIED |
| Duration query | 410.213 s | VERIFIED |
| Seekable query | true | VERIFIED |
| Seek 60 s | converged exactly, 0.70 s | VERIFIED |
| Seek 180 s | converged exactly, 0.90–1.30 s | VERIFIED |
| Seek 350 s | converged exactly, 0.90–1.30 s | VERIFIED |
| Seek back 120 s | converged exactly, 1.20–1.30 s | VERIFIED |
| Seek ~400.2 s (10 s before end) | converged exactly, ~1.1 s | VERIFIED |
| Bus errors | none | VERIFIED |
| Actual HTTP behaviour | DEBUG log: initial request + one new response per seek (6 header responses); per-seek `souphttpsrc do_seek(<nonzero offset>-<open-end>)` lines; first request 302 → `us.aws.cdn.hf.co` | VERIFIED |
| Through logging proxy | subsequent requests are HTTP 206 open-ended ranges with object-size Content-Range; total transferred for startup + 5 seeks ≈ 1.9 MB (not a full download); proxy run seeks converged in 6.5–9.6 s (Python proxy + index scan overhead) | VERIFIED |

No-SEEKTABLE behaviour: seeking works forward and backward, including
near-end. Without a SEEKTABLE, `flacparse` scans/incrementally indexes;
observed `do_seek` offsets advance in small increments rather than jumping
directly to a proportional byte offset. First seeks after startup pay scan
time; later seeks reuse the index. VERIFIED (observed), internal mechanism
PARTIALLY VERIFIED.

## Real-time playback (Phase D)

Pipeline: `... ! audioconvert ! audioresample ! autoaudiosink` (system
default sink). VERIFIED sequence:

- Startup to first position: 1.21 s.
- Seek to 180 s during playback: accepted, position converged.
- 20 s observation window: position advanced 12.17 s (≥10 s criterion met;
  pacing below 1.0× in this window, consistent with post-seek buffering /
  index scan consuming part of the window).
- Seek back to 120 s: accepted; following 6 s window advanced 5.95 s
  (≈ realtime).
- No bus errors, no unexpected EOS, clean teardown.

Audible output itself cannot be asserted by a headless harness; what is
verified is sustained real-time position advancement through the real
audio sink with no errors. Label: PARTIALLY VERIFIED for "audible",
VERIFIED for real-time pipeline behaviour.

## Network failure classification (Phase E)

Tools: `tests/tools/fault_http_server.py` + `fault_probe.py` (local server,
30 s fixture unless noted).

| Scenario | Observed behaviour | Label |
|---|---|---|
| Control (ok) | decodes to EOS, no error | VERIFIED |
| Redirect (same host) | followed, decodes | VERIFIED |
| HTTP 403 | immediate bus error `Forbidden (15)` | VERIFIED |
| HTTP 404 | immediate bus error `Not Found (3)` | VERIFIED |
| HTTP 416 | immediate bus error `Range Not Satisfiable (5)` | VERIFIED |
| HTTP 500 | immediate bus error `Internal Server Error (5)` | VERIFIED |
| Redirect to dead port | generic stream error `Internal data stream error` (less distinguishable) | VERIFIED |
| Abrupt reset (fixture without Accept-Ranges) | bus error `Server does not support seeking (11)` | VERIFIED |
| Slow drip (~64 KiB/s) | plays to EOS in 8.2 s, no stall error | VERIFIED |
| Expired HF presigned URL | immediate `Forbidden (15)`; requires fresh URL + pipeline rebuild | VERIFIED |
| Interruption mid-playback with auto-recovery | not demonstrated; souphttpsrc does not transparently resume a broken stream in these tests | NOT TESTED (recovery), VERIFIED (no transparent recovery observed for reset/5xx class) |

Classification for production: 403/404/416/5xx are distinguishable bus
errors at startup; expiry presents as 403 and must trigger re-resolution
and pipeline rebuild (the engine's existing recovery pattern), not a
retry on the same pipeline.

## Authentication and redirect security (Phase F)

- The application-facing flow uses a presigned URL; no Authorization
  header is ever given to `souphttpsrc`. VERIFIED by design of the tests.
- `location-trusted=false` is the `souphttpsrc` default and is set
  explicitly; with `extra-headers` Authorization set as a test, a
  cross-origin (different port) collector did **not** receive the header
  under either trusted=false or trusted=true in this environment.
  VERIFIED for trusted=false; trusted=true semantics PARTIALLY VERIFIED.
- curl/libcurl strips `Authorization` on cross-host redirect
  (two-server test: collector saw no header). Python `urllib` forwards it
  — do not use naive redirect-following HTTP clients for token-bearing
  requests. VERIFIED.
- HF presigned URLs redirect (302) to `us.aws.cdn.hf.co` before serving
  media; signed query parameters must be treated as secrets and never
  logged. The harness and proxy logs contain no URLs. VERIFIED.
- Bucket credentials shape: standard S3 keypair (`aws_access_key_id` +
  `aws_secret_access_key`), region `us-east-1` — **not** a single bearer
  token. Distributing a read-only keypair makes every client capable of
  presigning any readable object; scope it to read-only on this bucket.
  VERIFIED (credential file keys inspected without printing values).

## Performance and resources (Phase G)

- Direct HF seek latency: 0.7–1.3 s per seek (5 seeks, repeated runs).
- Startup (preroll to first position): ~1.2 s direct.
- Bytes transferred (proxy-observed): ~1.9 MB for startup + 5 seeks —
  streaming, not delayed full download. VERIFIED via proxy; direct-run
  byte counts only partially observable (soup session logger does not
  emit request lines in this build).
- Peak RSS of the Python harness process: ~67 MB (includes Python/GI
  overhead). CPU for the seek run: <1 s total user+sys. VERIFIED.
- Loopback comparison (APP-1, earlier): preroll ~30 ms on loopback HTTP.

## Recommendation

**`souphttpsrc` is suitable for v1** for this bucket: correct 206 range
behaviour, time seeking (including backward and near-end) on a
no-SEEKTABLE 82 MB FLAC, real-time sink playback, distinguishable errors,
and no credential forwarding when fed only presigned URLs. `appsrc` is
not required by this evidence. Remaining engineering is URL lifecycle
(presign, expiry → re-resolve + pipeline rebuild) and the bucket client
behind `IRepositoryClient` (see integration spec).
