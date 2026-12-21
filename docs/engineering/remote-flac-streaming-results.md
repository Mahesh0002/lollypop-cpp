# Remote FLAC Streaming — Results Manifest

| Experiment | Result | Evidence |
|---|---|---|
| Arbitrary HTTP ranges | VERIFIED | Phase B: 206 + byte-identical for begin/middle/end/last-byte; 416 beyond end; 400 malformed |
| Remote FLAC decode | VERIFIED | Seek-mode pipeline decodes after every seek; control fault run decodes to EOS |
| Duration discovery | VERIFIED | 410.213 s queried over HTTP |
| Forward seek | VERIFIED | 60/180/350 s converged exactly, 0.7–1.3 s each |
| Backward seek | VERIFIED | 350 → 120 s converged exactly |
| Near-end seek | VERIFIED | 400.2 s (~10 s before end) converged exactly |
| Actual HTTP Range after seek | VERIFIED | DEBUG `do_seek(<offset>-open-end)` per seek + new response per seek; proxy: 206 open-ended ranges, ~1.9 MB total for 5 seeks |
| Audible playback | PARTIALLY VERIFIED | Real `autoaudiosink`: startup 1.21 s, 20 s window advanced 12.17 s, back-seek then 5.95 s/6 s; no errors. Audibility itself not machine-assertable |
| Network interruption | PARTIALLY VERIFIED | Classified: 403/404/416/500 immediate distinct bus errors; reset → seeking error; slow drip plays through; dead redirect → generic stream error. Transparent mid-stream recovery NOT demonstrated |
| URL expiry | VERIFIED | Expired/tampered presigned URL → 403 at HTTP layer and `Forbidden (15)` bus error in GStreamer |
| Redirect security | VERIFIED | HF 302 → `us.aws.cdn.hf.co`; souphttpsrc with `location-trusted=false` forwards no Authorization; curl strips cross-host; signed URLs never logged |
| Repeated playback sessions | VERIFIED | Seek harness run ≥6 times (direct ×4 incl. timed run, proxy ×2) plus play mode; all PASS, no bus errors |

Companion docs: `remote-flac-streaming-feasibility.md` (detail),
`remote-flac-streaming-integration-spec.md` (production mapping).
Reusable tools: `tests/tools/gst_range_seek_probe.py`,
`tests/tools/logging_proxy.py`, `tests/tools/fault_http_server.py`,
`tests/tools/fault_probe.py`, `tests/tools/range_http_server.py`.
