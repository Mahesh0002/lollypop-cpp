#!/usr/bin/env python3
"""Reusable souphttpsrc FLAC seek/playback probe (regression tooling).

Reads its URL from --url-file or generates an HF presigned URL with
--hf-presign (bucket/key/endpoint/profile configurable). Never prints URLs.

Generates its own short-lived presigned URL (or reads one from --url-file),
never prints it. Exit 0 = all checks passed, 1 = a check failed, 2 = setup error.
"""
import argparse, json, os, subprocess, sys, time
os.environ.setdefault("GST_DEBUG", "souphttpsrc:4")
import gi
gi.require_version("Gst", "1.0")
from gi.repository import Gst, GLib

Gst.init(None)
ENDPOINT = "https://Lord731095.s3.hf.co"
LOCAL = "/home/mahesh/Music/RADWIMPS/Human Bloom/12 - Sparkle.flac"
DURATION_S = 410.213

def presign(expires=900):
    out = subprocess.run(
        ["aws", "--profile", "hf-readonly", "--endpoint-url", ENDPOINT,
         "s3", "presign", "s3://lollypop-cloud/test/range-test.flac",
         "--expires-in", str(expires)],
        capture_output=True, text=True, timeout=60, check=True)
    return out.stdout.strip()

class Bus:
    def __init__(self):
        self.errors = []
        self.eos = False
        self.buffering = []
    def on_message(self, _bus, msg):
        t = msg.type
        if t == Gst.MessageType.ERROR:
            err, dbg = msg.parse_error()
            self.errors.append(str(err) if err else "unknown")
        elif t == Gst.MessageType.EOS:
            self.eos = True
        elif t == Gst.MessageType.BUFFERING:
            self.buffering.append(msg.parse_buffering()[0])
        return True

def position_s(pipeline):
    ok, pos = pipeline.query_position(Gst.Format.TIME)
    return pos / 1e9 if ok and pos >= 0 else None

def wait_position(pipeline, target, tolerance=2.5, timeout_s=12):
    deadline = time.monotonic() + timeout_s
    last = None
    ctx = GLib.MainContext.default()
    while time.monotonic() < deadline:
        while ctx.pending():
            ctx.iteration(False)
        last = position_s(pipeline)
        if last is not None and abs(last - target) <= tolerance:
            return last, True
        time.sleep(0.1)
    return last, False

def build_pipeline(url, sink_name, sync):
    sink = ("fakesink sync=%s" % ("true" if sync else "false")) if sink_name == "fakesink" \
        else "autoaudiosink"
    desc = (f'souphttpsrc location="{url}" automatic-redirect=true '
            f'location-trusted=false timeout=30 http-log-level=2 ! flacparse ! flacdec ! '
            f'audioconvert ! audioresample ! {sink}')
    pipeline = Gst.parse_launch(desc)
    return pipeline

def run_seek_mode(url):
    results = {"mode": "seek", "checks": []}
    pipeline = build_pipeline(url, "fakesink", sync=False)
    bus = Bus()
    pipeline.get_bus().add_watch(GLib.PRIORITY_DEFAULT, bus.on_message)
    t0 = time.monotonic()
    ret = pipeline.set_state(Gst.State.PAUSED)
    results["play_request"] = str(ret)
    # Preroll in PAUSED (sync=false races ahead once PLAYING).
    deadline = time.monotonic() + 30
    ok = False
    while time.monotonic() < deadline:
        _r, cur, _p = pipeline.get_state(0)
        if cur == Gst.State.PAUSED:
            ok = True
            break
        time.sleep(0.05)
    pipeline.set_state(Gst.State.PLAYING)
    pos = position_s(pipeline)
    results["startup_s"] = round(time.monotonic() - t0, 3)
    results["initial_position_s"] = pos
    results["checks"].append({"name": "startup_position", "ok": ok})
    ok_dur, dur = pipeline.query_duration(Gst.Format.TIME)
    results["duration_s"] = dur / 1e9 if ok_dur else None
    results["checks"].append({"name": "duration", "ok": bool(ok_dur and dur > 0)})
    q = Gst.Query.new_seeking(Gst.Format.TIME)
    qok = pipeline.query(q)
    seekable = q.parse_seeking()[0] if qok else False
    results["seekable"] = bool(seekable) if qok else None
    results["checks"].append({"name": "seekable_query", "ok": bool(qok)})
    results["bus_errors"] = list(bus.errors)
    for target in (60, 180, 350, 120, 400.2):
        t_seek = time.monotonic()
        sent = pipeline.seek_simple(Gst.Format.TIME,
            Gst.SeekFlags.FLUSH | Gst.SeekFlags.KEY_UNIT | Gst.SeekFlags.ACCURATE,
            int(target * Gst.SECOND))
        pos, converged = wait_position(pipeline, target)
        rec = {"target_s": target, "sent": bool(sent), "converged": converged,
               "position_s": pos, "seek_s": round(time.monotonic() - t_seek, 3)}
        results["checks"].append({"name": f"seek_{target}", "ok": bool(sent and converged)})
        results.setdefault("seeks", []).append(rec)
        print(json.dumps(rec), flush=True)
    results["bus_errors"] = list(bus.errors)
    results["eos"] = bus.eos
    pipeline.set_state(Gst.State.NULL)
    passed = all(c["ok"] for c in results["checks"]) and not bus.errors
    results["verdict"] = "PASS" if passed else "FAIL"
    print(json.dumps({"verdict": results["verdict"], "duration_s": results["duration_s"],
                      "seekable": results["seekable"], "bus_errors": bus.errors}))
    return 0 if passed else 1

def run_play_mode(url):
    results = {"mode": "play", "checks": []}
    pipeline = build_pipeline(url, "autoaudiosink", sync=True)
    bus = Bus()
    pipeline.get_bus().add_watch(GLib.PRIORITY_DEFAULT, bus.on_message)
    t0 = time.monotonic()
    pipeline.set_state(Gst.State.PLAYING)
    pos, ok = wait_position(pipeline, 0.0, tolerance=2.0, timeout_s=40)
    results["startup_s"] = round(time.monotonic() - t0, 3)
    results["checks"].append({"name": "audible_startup", "ok": ok})
    print(json.dumps({"phase": "startup", "pos": pos, "s": results["startup_s"]}), flush=True)
    time.sleep(3)
    p1 = position_s(pipeline)
    sent = pipeline.seek_simple(Gst.Format.TIME,
        Gst.SeekFlags.FLUSH | Gst.SeekFlags.KEY_UNIT | Gst.SeekFlags.ACCURATE, 180 * Gst.SECOND)
    pos180, conv = wait_position(pipeline, 180, timeout_s=30)
    results["checks"].append({"name": "seek_180_during_play", "ok": bool(sent and conv)})
    print(json.dumps({"phase": "seek180", "sent": bool(sent), "pos": pos180}), flush=True)
    time.sleep(1)
    start_pos = position_s(pipeline)
    time.sleep(20)
    end_pos = position_s(pipeline)
    advanced = (end_pos - start_pos) if (start_pos is not None and end_pos is not None) else None
    results["observation_20s"] = {"from": start_pos, "to": end_pos, "advanced_s": advanced}
    results["checks"].append({"name": "realtime_advance_20s", "ok": bool(advanced and advanced >= 10)})
    print(json.dumps({"phase": "observe20", "from": start_pos, "to": end_pos, "advanced": advanced}), flush=True)
    sent = pipeline.seek_simple(Gst.Format.TIME,
        Gst.SeekFlags.FLUSH | Gst.SeekFlags.KEY_UNIT | Gst.SeekFlags.ACCURATE, 120 * Gst.SECOND)
    pos120, conv = wait_position(pipeline, 120, timeout_s=30)
    results["checks"].append({"name": "seek_back_120", "ok": bool(sent and conv)})
    time.sleep(1)
    b1 = position_s(pipeline)
    time.sleep(6)
    b2 = position_s(pipeline)
    back_adv = (b2 - b1) if (b1 is not None and b2 is not None) else None
    results["checks"].append({"name": "advance_after_back_seek", "ok": bool(back_adv and back_adv >= 3)})
    print(json.dumps({"phase": "back120", "pos": pos120, "advanced_after": back_adv}), flush=True)
    results["buffering_events"] = len(bus.buffering)
    results["bus_errors"] = list(bus.errors)
    results["eos"] = bus.eos
    teardown_start = time.monotonic()
    pipeline.set_state(Gst.State.NULL)
    results["teardown_s"] = round(time.monotonic() - teardown_start, 3)
    passed = all(c["ok"] for c in results["checks"]) and not bus.errors and not bus.eos
    results["verdict"] = "PASS" if passed else "FAIL"
    print(json.dumps({"verdict": results["verdict"], "bus_errors": bus.errors, "eos": bus.eos}))
    return 0 if passed else 1

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--mode", choices=["seek", "play"], default="seek")
    ap.add_argument("--url-file", help="file containing a URL (never printed)")
    ap.add_argument("--expires", type=int, default=900)
    ap.add_argument("--hf-presign", action="store_true", help="presign via aws cli")
    ap.add_argument("--bucket", default="lollypop-cloud")
    ap.add_argument("--key", default="test/range-test.flac")
    ap.add_argument("--endpoint", default=ENDPOINT)
    ap.add_argument("--profile", default="hf-readonly")
    args = ap.parse_args()
    try:
        if args.url_file:
            url = open(args.url_file).read().strip()
        elif args.hf_presign:
            out = subprocess.run(
                ["aws", "--profile", args.profile, "--endpoint-url", args.endpoint,
                 "s3", "presign", f"s3://{args.bucket}/{args.key}",
                 "--expires-in", str(args.expires)],
                capture_output=True, text=True, timeout=60, check=True)
            url = out.stdout.strip()
        else:
            print('{"verdict": "SKIP", "reason": "no --url-file or --hf-presign given"}')
            return 77
    except Exception as e:
        print(json.dumps({"verdict": "SETUP_FAILED", "error": type(e).__name__}))
        return 2
    code = run_seek_mode(url) if args.mode == "seek" else run_play_mode(url)
    return code

if __name__ == "__main__":
    sys.exit(main())
