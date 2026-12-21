# Remote FLAC Streaming — Production Integration Specification

Status note: the generic remote backend described in
`/home/mahesh/.opencode/plan/cloud-library-backend-spec.md` has already
been implemented in this repository (AudioEngine source abstraction, cache,
catalogue, resolver, controller integration). This document maps the HF
**Storage Bucket** spike evidence onto that implementation and lists the
remaining deltas. Line numbers refer to the current working tree.

## Existing architecture (verified)

- One custom GStreamer pipeline, no playbin:
  `backend/src/audio_engine.cpp:389` (`build_pipeline`), source element is
  `filesrc` or `souphttpsrc`
  (`backend/src/audio_engine.cpp:389-430` region).
- Async source loading: `AudioEngine::load_source`
  (`backend/src/audio_engine.cpp:934`), legacy blocking `load_track`
  retained (`backend/src/audio_engine.cpp:798`).
- Source descriptor: `backend/include/media_source.hpp`
  (`MediaSource{transport, uri, origin_label}`, engine never sees tokens,
  hashes, or catalogue IDs).
- Controller remote entry point: `BackendController::start_remote_queue_entry`
  (`backend/src/controller.cpp:1032`), queue v2 persistence
  (`backend/src/controller.cpp:3373`), settings load
  (`backend/src/controller.cpp:935`).
- Repository abstraction: `backend/include/remote/repository_client.hpp`
  (`IRepositoryClient`); current implementation:
  `HuggingFaceRepositoryClient`
  (`backend/include/remote/huggingface_repository_client.hpp:12`) targets
  **Dataset** repositories (`/datasets/<repo>/resolve/main/<path>`) with a
  bearer token.
- Transport: `RemoteMediaTransport`
  (`backend/src/remote/remote_media_transport.cpp:230`) — manual redirects,
  host allowlist, token dropped after redirect, Range validation.
- Cache: `RemoteMediaCache` (SHA-256 keyed, complete-file admission).
- Local schema v8: `storage/src/manager.cpp:96` (associations table).

## Spike findings that change the design

1. **Bucket ≠ Dataset.** The verified hosting setup is an S3-compatible
   Storage Bucket (`https://Lord731095.s3.hf.co`, bucket
   `lollypop-cloud`) accessed with **presigned URLs generated from an S3
   keypair** (region `us-east-1`), not bearer-token dataset resolves.
   The existing `HuggingFaceRepositoryClient` therefore does not, as-is,
   talk to the bucket. [NEW] Implement `S3BucketRepositoryClient`
   behind the existing `IRepositoryClient` interface:
   - `resolve_file()` → locally presign a GET URL (SigV4 query signing,
     expiry e.g. 900 s), validate the endpoint host, return it with
     `has_expiry=true` and `expires_at` set (the dataset client leaves
     expiry unset).
   - `download_*()` → presign then use existing `RemoteMediaTransport`
     (no Authorization header is ever sent; the signature is in the URL).
   - Media path convention: `test/range-test.flac` style keys map from
     catalogue `files.sha256` via the resolver's repository path rule —
     publisher contract still to freeze (see plan spec O1/O8).
2. **Presigning is SigV2, not SigV4 (implemented).** The HF S3 frontend
   rejected SigV4 presigned URLs with 403 and accepts the SigV2 form
   AWS CLI v1 generates (`AWSAccessKeyId`/`Expires`/`Signature`,
   HMAC-SHA1 over `GET\n\n\n<expires>\n/<bucket>/<key>`). Implemented
   in `backend/src/remote/s3_presigner.cpp` over GLib `GChecksum`
   (SHA-1/SHA-256 + HMAC), verified live: presign + Range probe returns
   206 for the real 82 MB object. A related trap: HEAD on a
   GET-presigned URL returns 403, so `RemoteMediaTransport` probes with
   GET + discarding sink, never HEAD. Credential shape for shipping
   remains [UNRESOLVED]: a read-only keypair scoped to this bucket —
   anyone holding it can presign any readable object.
3. **Redirects are real.** First GET to the presigned S3 URL 302s to
   `us.aws.cdn.hf.co`. Both the transport allowlist (already contains
   `*.hf.co`) and `souphttpsrc` (`automatic-redirect=true`,
   `location-trusted=false`) handle this; the signed URL's signature
   survives the CDN redirect (verified end-to-end). Do not log the URL.
4. **Expiry handling.** Expired URLs surface in GStreamer as
   `Forbidden (15)` bus errors. Production flow: engine load failure with
   a remote source → controller re-resolves via the repository client →
   `load_source()` with a fresh generation (existing generation gating in
   `controller.cpp:1032` region). No retry on the same pipeline.

## Pipeline changes required

None beyond what is implemented, with these settings for HTTP sources
(verify property names with `gst-inspect-1.0 souphttpsrc` at build time
where unsure):

- `location` = presigned URL only; never `extra-headers` Authorization.
- `automatic-redirect=true`, `location-trusted=false`, `timeout=30`.
- Downstream chain unchanged: `decodebin → audioconvert → audioresample →
  tee` (visualizer + pulsesink branches in `build_pipeline`).

Seek evidence: no SEEKTABLE FLAC seeks correctly (forward/backward/
near-end) via `flacparse` scanning; first seeks pay ~1 s. No `appsrc`
required (feasibility report).

## Threading, ownership, shutdown

Unchanged from the implemented design: URL resolution and downloads on
worker threads (`spawn_background_worker`), pipeline state on the main
context, generation-gated completions, cancellation token propagated to
libcurl and to `AudioEngine::cancel_load`, cache pins released before
`RemoteMediaCache::shutdown()` in `BackendController::shutdown`.
Presigning is pure CPU work — do it on the resolver worker, never cache
a signed URL in SQLite, preferences, `Track::file_path`, MPRIS, or logs;
it lives only in `MediaSource` for the active load.

## Error handling mapping

| Spike observation | Production mapping |
|---|---|
| 403 (expired/tampered) | `RemoteErrorCode::AuthExpired`/`UrlExpired` → re-resolve once, then fail with reauth prompt |
| 404 | `NotFound` → mark queue entry unavailable (existing v2 rules) |
| 416 | `RangeUnsupported` → surface error; seek restricted |
| 5xx / dead redirect | `RepositoryUnavailable` → bounded retry per existing policy |
| Slow drip | plays through; buffering state already exposed to UI |

## Cache interaction

Unchanged: stream directly by default; complete-file download into
`RemoteMediaCache` only by explicit policy, SHA-256 verified before
admission. Bucket objects are keyed in the catalogue by SHA-256
(publisher contract), independent of presigned URLs.

## Migration impact

- No local schema change for the bucket client (schema stays v8).
- `remote.repository` setting gains bucket form (endpoint + bucket +
  key prefix); dataset form remains selectable. [UNRESOLVED] exact
  settings keys.
- Existing dataset client retained; selection is configuration, not code.

## Test requirements

Implemented:
- `tests/test_remote.cpp` — offline: transport Range probe vs local
  server, cache, catalogue, auth, resolver, async engine load.
- `tests/tools/gst_range_seek_probe.py` — network probe (seek/play
  modes), registered in CTest as `remote_stream_network_tests` with
  `SKIP_RETURN_CODE 77` (skips without `--url-file`/`--hf-presign`).
- `tests/tools/fault_http_server.py` + `fault_probe.py` — failure matrix.
- `tests/tools/logging_proxy.py` — request-observing proxy for seek tests.

Remaining:
- Unit tests for SigV4 presigning (AWS known-answer vectors) once the
  bucket client lands.
- One opt-in CTest run against the real bucket using
  `--hf-presign` (never in the default offline suite).

## Rollback

Disable `remote.enabled`: local playback, queue v1, and MPRIS are
unaffected (verified by existing regression suites). The dataset client
and bucket client are interchangeable behind `IRepositoryClient`; rolling
back the bucket client is a configuration change.
