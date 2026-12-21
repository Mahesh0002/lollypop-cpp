// APP-1 prototype: standalone GStreamer HTTP streaming + seek probe.
// Deliberately independent of the production AudioEngine; answers whether
// souphttpsrc can preroll and seek representative FLAC files over HTTP.
#include <gst/gst.h>
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

static bool wait_state(GstElement* pipeline, GstState target, int timeout_sec) {
    GstState state = GST_STATE_NULL, pending = GST_STATE_NULL;
    GstStateChangeReturn ret = gst_element_get_state(
        pipeline, &state, &pending, timeout_sec * GST_SECOND);
    return ret != GST_STATE_CHANGE_FAILURE && state == target;
}

static gboolean bus_cb(GstBus*, GstMessage* msg, gpointer data) {
    auto* errors = static_cast<std::vector<std::string>*>(data);
    if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_ERROR) {
        GError* err = nullptr;
        gchar* dbg = nullptr;
        gst_message_parse_error(msg, &err, &dbg);
        errors->push_back(err ? err->message : "unknown");
        if (err) g_error_free(err);
        if (dbg) g_free(dbg);
    }
    return TRUE;
}

int main(int argc, char** argv) {
    gst_init(&argc, &argv);
    if (argc < 2) {
        std::fprintf(stderr, "usage: stream_probe <url> [seek-fractions...]\n");
        return 2;
    }
    std::string url = argv[1];
    std::vector<double> fractions{0.1, 0.5, 0.9};
    if (argc > 2) {
        fractions.clear();
        for (int i = 2; i < argc; ++i) fractions.push_back(std::atof(argv[i]));
    }

    GstElement* pipeline = gst_parse_launch(
        ("souphttpsrc location=\"" + url +
         "\" automatic-redirect=true ! decodebin ! "
         "audioconvert ! audioresample ! fakesink name=sink sync=false")
            .c_str(),
        nullptr);
    if (!pipeline) {
        std::printf("RESULT pipeline=parse-failed\n");
        return 1;
    }
    std::vector<std::string> errors;
    GstBus* bus = gst_element_get_bus(pipeline);
    gst_bus_add_watch(bus, bus_cb, &errors);

    int failures = 0;
    GstClockTime start = gst_clock_get_time(gst_system_clock_obtain());
    gst_element_set_state(pipeline, GST_STATE_PAUSED);
    bool prerolled = wait_state(pipeline, GST_STATE_PAUSED, 15);
    double preroll_ms =
        (gst_clock_get_time(gst_system_clock_obtain()) - start) / 1000000.0;
    std::printf("preroll_ok=%d preroll_ms=%.0f\n", prerolled ? 1 : 0, preroll_ms);
    if (!prerolled) ++failures;

    gint64 duration_ns = 0;
    bool have_duration = gst_element_query_duration(pipeline, GST_FORMAT_TIME, &duration_ns) &&
                         duration_ns > 0;
    std::printf("duration_ok=%d duration_s=%.3f\n", have_duration ? 1 : 0,
                have_duration ? duration_ns / 1e9 : 0.0);
    if (!have_duration) ++failures;

    if (prerolled && have_duration) {
        gst_element_set_state(pipeline, GST_STATE_PLAYING);
        for (double frac : fractions) {
            gint64 target = static_cast<gint64>(frac * duration_ns);
            gboolean ok = gst_element_seek_simple(
                pipeline, GST_FORMAT_TIME,
                static_cast<GstSeekFlags>(GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_KEY_UNIT |
                                          GST_SEEK_FLAG_ACCURATE),
                target);
            // Allow async seek completion.
            GstState state = GST_STATE_NULL, pending = GST_STATE_NULL;
            gst_element_get_state(pipeline, &state, &pending, 10 * GST_SECOND);
            gint64 pos = -1;
            if (ok) gst_element_query_position(pipeline, GST_FORMAT_TIME, &pos);
            double err_s = pos >= 0 ? (pos - target) / 1e9 : -1.0;
            std::printf("seek fraction=%.2f ok=%d position_s=%.3f error_s=%.3f\n", frac,
                        ok ? 1 : 0, pos >= 0 ? pos / 1e9 : -1.0, err_s);
            if (!ok || std::abs(err_s) > 2.0) ++failures;
        }
    }

    for (auto& e : errors) std::printf("pipeline_error=%s\n", e.c_str());
    gst_element_set_state(pipeline, GST_STATE_NULL);
    gst_object_unref(bus);
    gst_object_unref(pipeline);
    std::printf("RESULT %s failures=%d\n", failures == 0 ? "PASS" : "FAIL", failures);
    return failures == 0 ? 0 : 1;
}
