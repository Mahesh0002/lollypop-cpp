#!/usr/bin/env python3
"""Start a souphttpsrc FLAC pipeline against a fault URL; classify outcome."""
import json, sys, time
import gi
gi.require_version("Gst", "1.0")
from gi.repository import Gst, GLib
Gst.init(None)

url = sys.argv[1]
window = float(sys.argv[2]) if len(sys.argv) > 2 else 15.0
pipeline = Gst.parse_launch(
    f'souphttpsrc location="{url}" automatic-redirect=true location-trusted=false timeout=10 ! '
    'flacparse ! flacdec ! audioconvert ! audioresample ! fakesink sync=false')
errors, eos = [], []
def on_bus(_b, msg):
    if msg.type == Gst.MessageType.ERROR:
        err, _dbg = msg.parse_error()
        errors.append(str(err)[:160] if err else "unknown")
    elif msg.type == Gst.MessageType.EOS:
        eos.append(True)
    return True
pipeline.get_bus().add_watch(GLib.PRIORITY_DEFAULT, on_bus)
t0 = time.monotonic()
pipeline.set_state(Gst.State.PLAYING)
deadline = t0 + window
last_pos = None
ctx = GLib.MainContext.default()
while time.monotonic() < deadline:
    while ctx.pending():
        ctx.iteration(False)
    ok, pos = pipeline.query_position(Gst.Format.TIME)
    if ok and pos >= 0:
        last_pos = pos / 1e9
    if errors or eos:
        break
    time.sleep(0.2)
elapsed = round(time.monotonic() - t0, 2)
t_teardown = time.monotonic()
pipeline.set_state(Gst.State.NULL)
teardown_s = round(time.monotonic() - t_teardown, 2)
fault = errors[0] if errors else None
# Distinguish HTTP-level errors by message keywords (no URLs in messages here).
kind = "none"
if fault:
    f = fault.lower()
    if "403" in f or "forbidden" in f: kind = "http_403"
    elif "404" in f or "not found" in f: kind = "http_404"
    elif "416" in f or "range" in f: kind = "range_error"
    elif "500" in f or "internal server" in f: kind = "http_5xx"
    elif "redirect" in f: kind = "redirect_error"
    elif "timeout" in f or "timed out" in f: kind = "timeout"
    else: kind = "bus_error"
print(json.dumps({"elapsed_s": elapsed, "error_kind": kind, "error": fault,
                  "eos": bool(eos), "last_position_s": last_pos,
                  "teardown_s": teardown_s}))
sys.exit(0)
