#pragma once

#include <gst/gst.h>
#include <atomic>
#include <QThread>
#include <thread>

// Registered only inside the regression process; no physical device is opened.
namespace UvcFaultTest {
inline std::atomic_bool holdOpen{false};
inline std::atomic_bool openEntered{false};
inline std::atomic_bool dropFrames{false};
inline std::atomic_bool holdStop{false};
inline std::atomic_bool stopEntered{false};
inline std::atomic_int liveSources{0};
inline std::atomic_int createdSources{0};
inline std::atomic_int expectedCaptureWidth{0};
inline std::atomic_int observedCaptureWidth{0};
inline std::atomic_bool unexpectedCaptureMode{false};
inline std::atomic_bool injectOpenFailure{false};
inline std::atomic_int resourceOpens{0};
inline std::atomic_int deniedOpens{0};
inline std::atomic_int unrelatedOpens{0};
inline std::atomic_int requestedReaders{0};
inline GstDebugCategory *readerCategory = nullptr;
struct Source { GstBin parent; gchar *path; };
struct SourceClass { GstBinClass parent; };
G_DEFINE_TYPE(Source, fault_uvc_source, GST_TYPE_BIN)

inline GstStateChangeReturn changeState(GstElement *element, GstStateChange change) {
    if (change == GST_STATE_CHANGE_NULL_TO_READY) {
        openEntered.store(true);
        while (holdOpen.load()) QThread::msleep(5);
    }
    if (change == GST_STATE_CHANGE_READY_TO_NULL) {
        stopEntered.store(true);
        while (holdStop.load()) QThread::msleep(5);
    }
    const auto *path = reinterpret_cast<Source *>(element)->path;
    if (change == GST_STATE_CHANGE_READY_TO_PAUSED && injectOpenFailure.load() && path &&
        (g_strrstr(path, "resource-fault") || g_strrstr(path, "denied-fault") || g_strrstr(path, "unrelated-fault"))) {
        const bool resource = g_strrstr(path, "resource-fault") != nullptr;
        const bool denied = g_strrstr(path, "denied-fault") != nullptr;
        if (resource) ++resourceOpens;
        else if (denied) ++deniedOpens;
        else ++unrelatedOpens;
        // MF emits its open HRESULT on a private thread, while GstBaseSrc's
        // generic startup error is posted by the caller. Exercise that split.
        const char *code = denied ? "0x80070005" :
            (g_strrstr(path, "memory-resource-fault") ? "0x8007000e" : "0x800705aa");
        std::thread([element, resource, denied, code] {
            if (resource || denied) {
                gst_debug_log(readerCategory, GST_LEVEL_DEBUG, __FILE__, "gst_mf_source_reader_thread_func",
                    __LINE__, G_OBJECT(element), "Requested device index: -1, fixture path");
                ++requestedReaders;
                for (int wait = 0; requestedReaders.load() < 2 && wait < 200; ++wait) QThread::msleep(5);
            }
            gst_debug_log(readerCategory, GST_LEVEL_WARNING, __FILE__, "gst_mf_source_reader_open",
                __LINE__, nullptr, "MediaFoundation call failed: %s, injected open failure",
                code);
            gst_debug_log(readerCategory, GST_LEVEL_DEBUG, __FILE__, "gst_mf_source_reader_thread_func",
                __LINE__, G_OBJECT(element), "Starting main loop");
        }).join();
        GST_ELEMENT_ERROR(element, CORE, STATE_CHANGE, ("Injected generic source startup failure"), (nullptr));
        return GST_STATE_CHANGE_FAILURE;
    }
    return GST_ELEMENT_CLASS(fault_uvc_source_parent_class)->change_state(element, change);
}
inline void fault_uvc_source_class_init(SourceClass *klass) {
    auto *object = G_OBJECT_CLASS(klass);
    object->finalize = [](GObject *instance) {
        --liveSources;
        g_free(reinterpret_cast<Source *>(instance)->path);
        G_OBJECT_CLASS(fault_uvc_source_parent_class)->finalize(instance);
    };
    object->set_property = [](GObject *instance, guint id, const GValue *value, GParamSpec *) {
        if (id == 2) {
            auto *self = reinterpret_cast<Source *>(instance);
            g_free(self->path);
            self->path = g_value_dup_string(value);
        }
    };
    object->get_property = [](GObject *instance, guint id, GValue *value, GParamSpec *) {
        if (id == 1) g_value_set_boolean(value, TRUE);
        else g_value_set_string(value, reinterpret_cast<Source *>(instance)->path);
    };
    g_object_class_install_property(object, 1, g_param_spec_boolean(
        "do-timestamp", "Timestamp", "Timestamp", TRUE, G_PARAM_READWRITE));
    g_object_class_install_property(object, 2, g_param_spec_string(
        "device-path", "Device", "Device", "", G_PARAM_READWRITE));
    gst_element_class_set_static_metadata(GST_ELEMENT_CLASS(klass),
        "Fault test camera", "Source/Video", "UVC failure regression", "VTR-PON tests");
    GST_ELEMENT_CLASS(klass)->change_state = changeState;
}
inline void fault_uvc_source_init(Source *self) {
    ++liveSources;
    ++createdSources;
    auto *source = gst_element_factory_make("videotestsrc", nullptr);
    g_object_set(source, "is-live", TRUE, "do-timestamp", TRUE, nullptr);
    gst_bin_add(GST_BIN(self), source);
    auto *pad = gst_element_get_static_pad(source, "src");
    if (expectedCaptureWidth.load()) {
        auto *filter = gst_element_factory_make("capsfilter", nullptr);
        auto *modes = gst_caps_from_string("video/x-raw,format=NV12,width=1920,height=1080,framerate=30/1;"
                                           "video/x-raw,format=NV12,width=160,height=120,framerate=10/1");
        g_object_set(filter, "caps", modes, nullptr);
        gst_caps_unref(modes);
        gst_bin_add(GST_BIN(self), filter);
        gst_element_link(source, filter);
        gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM, [](GstPad *, GstPadProbeInfo *info, gpointer) {
            auto *event = GST_PAD_PROBE_INFO_EVENT(info);
            if (GST_EVENT_TYPE(event) == GST_EVENT_CAPS) {
                GstCaps *caps = nullptr;
                gst_event_parse_caps(event, &caps);
                int width = 0;
                gst_structure_get_int(gst_caps_get_structure(caps, 0), "width", &width);
                if (width != expectedCaptureWidth.load()) unexpectedCaptureMode.store(true);
                observedCaptureWidth.store(width);
            }
            return GST_PAD_PROBE_OK;
        }, nullptr, nullptr);
        gst_object_unref(pad);
        pad = gst_element_get_static_pad(filter, "src");
    }
    gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BUFFER,
        [](GstPad *, GstPadProbeInfo *, gpointer) {
            return dropFrames.load() ? GST_PAD_PROBE_DROP : GST_PAD_PROBE_OK;
        }, nullptr, nullptr);
    gst_element_add_pad(GST_ELEMENT(self), gst_ghost_pad_new("src", pad));
    gst_object_unref(pad);
}
inline bool install() {
    if (!readerCategory) GST_DEBUG_CATEGORY_INIT(readerCategory, "mfsourceobject", 0, "Test MF source reader");
    auto *registry = gst_registry_get();
    if (auto *feature = gst_registry_find_feature(registry, "mfvideosrc", GST_TYPE_ELEMENT_FACTORY)) {
        gst_registry_remove_feature(registry, feature);
        gst_object_unref(feature);
    }
    return gst_element_register(nullptr, "mfvideosrc", GST_RANK_NONE, fault_uvc_source_get_type());
}
}
