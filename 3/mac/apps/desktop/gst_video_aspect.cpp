#include "gst_video_aspect.h"

#include <gst/base/gstbasetransform.h>
#include <gst/video/video.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <mutex>

namespace vtrpon {
namespace {

// Apply framing in the existing scaler, preserving NV12/BGRA for Metal without
// a second conversion. Probes own the state without retaining their element,
// so asynchronous teardown releases it after the last streaming callback.
struct DisplayTransform {
  std::mutex mutex;
  VideoFraming requested;
  int width = 1280, height = 720;
  unsigned revision = 1, appliedRevision = 0;
  GstVideoInfo source{};
  bool haveSource = false, blank = false;
  VideoFramingBounds bounds;

  void configure(GstPad *pad) {
    if (!haveSource) return;
    VideoFraming f;
    int w, h;
    unsigned nextRevision;
    {
      std::scoped_lock lock(mutex);
      if (revision == appliedRevision) return;
      f = requested; w = width; h = height; nextRevision = revision;
    }
    const double aspect = double(source.width) * std::max(1, source.par_n) /
                          (double(source.height) * std::max(1, source.par_d));
    double pw = w, ph = h;
    if (f.aspectMode != VideoAspectMode::Stretch) {
      const bool fit = f.aspectMode == VideoAspectMode::Fit;
      if ((aspect > pw / ph) == fit) ph = pw / aspect;
      else pw = ph * aspect;
    }
    pw *= f.zoomPercent / 100.0;
    ph *= f.zoomPercent / 100.0;
    const double x = (w - pw) / 2 + w * (f.xBasisPoints / 10000.0);
    const double y = (h - ph) / 2 + h * (f.yBasisPoints / 10000.0);
    const auto crop = [&](int edge) { return f.cropEnabled ? f.cropPermille[edge] / 1000.0 : 0.0; };
    const double left = std::max(0.0, x + pw * crop(VideoFraming::Left));
    const double right = std::min(double(w), x + pw * (1 - crop(VideoFraming::Right)));
    const double top = std::max(0.0, y + ph * crop(VideoFraming::Top));
    const double bottom = std::min(double(h), y + ph * (1 - crop(VideoFraming::Bottom)));
    const auto round = [](double value) { return int(std::lround(value)); };
    const int dx = round(left), dy = round(top);
    const int dw = round(right) - dx, dh = round(bottom) - dy;
    const int sx = std::clamp(round((left - x) / pw * source.width), 0, source.width);
    const int sy = std::clamp(round((top - y) / ph * source.height), 0, source.height);
    const int sw = std::clamp(round((right - x) / pw * source.width), 0, source.width) - sx;
    const int sh = std::clamp(round((bottom - y) / ph * source.height), 0, source.height) - sy;
    blank = left >= right || top >= bottom || dw <= 0 || dh <= 0 || sw <= 0 || sh <= 0;
    bounds = blank ? VideoFramingBounds{0, 0, 0, 0} : VideoFramingBounds{
        float(dx) / w, float(dy) / h, float(dx + dw) / w, float(dy + dh) / h};
    // A zero-size converter rectangle is invalid. Fully masked/off-canvas
    // frames are cleared by the output probe, preserving their timestamps.
    auto *config = gst_structure_new("GstVideoConverter",
        GST_VIDEO_CONVERTER_OPT_SRC_X, G_TYPE_INT, blank ? 0 : sx,
        GST_VIDEO_CONVERTER_OPT_SRC_Y, G_TYPE_INT, blank ? 0 : sy,
        GST_VIDEO_CONVERTER_OPT_SRC_WIDTH, G_TYPE_INT, blank ? source.width : sw,
        GST_VIDEO_CONVERTER_OPT_SRC_HEIGHT, G_TYPE_INT, blank ? source.height : sh,
        GST_VIDEO_CONVERTER_OPT_DEST_X, G_TYPE_INT, blank ? 0 : dx,
        GST_VIDEO_CONVERTER_OPT_DEST_Y, G_TYPE_INT, blank ? 0 : dy,
        GST_VIDEO_CONVERTER_OPT_DEST_WIDTH, G_TYPE_INT, blank ? w : dw,
        GST_VIDEO_CONVERTER_OPT_DEST_HEIGHT, G_TYPE_INT, blank ? h : dh,
        GST_VIDEO_CONVERTER_OPT_FILL_BORDER, G_TYPE_BOOLEAN, TRUE,
        GST_VIDEO_CONVERTER_OPT_BORDER_ARGB, G_TYPE_UINT, 0xff000000u, nullptr);
    if (auto *scale = gst_pad_get_parent_element(pad)) {
      g_object_set(scale, "converter-config", config, nullptr);
      gst_base_transform_set_passthrough(GST_BASE_TRANSFORM(scale), FALSE);
      gst_object_unref(scale);
    }
    gst_structure_free(config);
    appliedRevision = nextRevision;
  }

  static GstPadProbeReturn input(GstPad *pad, GstPadProbeInfo *probe, gpointer data) {
    auto &self = **static_cast<std::shared_ptr<DisplayTransform> *>(data);
    if (GST_PAD_PROBE_INFO_TYPE(probe) & GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM) {
      auto *event = GST_PAD_PROBE_INFO_EVENT(probe);
      if (GST_EVENT_TYPE(event) == GST_EVENT_CAPS) {
        GstCaps *caps = nullptr;
        gst_event_parse_caps(event, &caps);
        self.haveSource = gst_video_info_from_caps(&self.source, caps);
        self.appliedRevision = 0;
      }
    }
    self.configure(pad);
    return GST_PAD_PROBE_OK;
  }

  static GstPadProbeReturn output(GstPad *pad, GstPadProbeInfo *probe, gpointer data) {
    auto &self = **static_cast<std::shared_ptr<DisplayTransform> *>(data);
    auto *buffer = gst_buffer_make_writable(GST_PAD_PROBE_INFO_BUFFER(probe));
    GST_PAD_PROBE_INFO_DATA(probe) = buffer;
    if (!buffer) return GST_PAD_PROBE_DROP;
    auto *bounds = static_cast<VideoFramingBounds *>(
        gst_mini_object_get_qdata(GST_MINI_OBJECT(buffer), videoFramingBoundsKey()));
    if (!bounds) {
      bounds = new VideoFramingBounds;
      gst_mini_object_set_qdata(GST_MINI_OBJECT(buffer), videoFramingBoundsKey(), bounds,
          [](gpointer value) { delete static_cast<VideoFramingBounds *>(value); });
    }
    *bounds = self.bounds;
    if (!self.blank) return GST_PAD_PROBE_OK;
    GstVideoInfo info{};
    auto *caps = gst_pad_get_current_caps(pad);
    const bool valid = caps && gst_video_info_from_caps(&info, caps);
    gst_clear_caps(&caps);
    if (!valid) return GST_PAD_PROBE_DROP;
    GstVideoFrame frame{};
    if (!buffer || !gst_video_frame_map(&frame, &info, buffer, GST_MAP_WRITE))
      return GST_PAD_PROBE_DROP;
    const auto format = GST_VIDEO_INFO_FORMAT(&info);
    if (format == GST_VIDEO_FORMAT_BGRA) {
      for (int y = 0; y < info.height; ++y) {
        auto *row = static_cast<guint8 *>(frame.data[0]) + y * frame.info.stride[0];
        std::fill_n(reinterpret_cast<guint32 *>(row), info.width, 0xff000000u);
      }
    } else if (format == GST_VIDEO_FORMAT_NV12) {
      for (int plane = 0; plane < 2; ++plane) {
        const int rows = plane ? (info.height + 1) / 2 : info.height;
        const int value = plane ? 128 : info.colorimetry.range == GST_VIDEO_COLOR_RANGE_0_255 ? 0 : 16;
        for (int y = 0; y < rows; ++y)
          std::memset(static_cast<guint8 *>(frame.data[plane]) + y * frame.info.stride[plane],
                      value, plane ? ((info.width + 1) / 2) * 2 : info.width);
      }
    }
    gst_video_frame_unmap(&frame);
    return format == GST_VIDEO_FORMAT_BGRA || format == GST_VIDEO_FORMAT_NV12
               ? GST_PAD_PROBE_OK : GST_PAD_PROBE_DROP;
  }
};

} // namespace

bool configureVideoFraming(GstElement *sink, const VideoFraming &framing, int width, int height) {
  if (!sink || !GST_IS_BIN(sink) || width <= 0 || height <= 0 || !framing.valid()) return false;
  auto *crop = gst_bin_get_by_name(GST_BIN(sink), "aspect-crop");
  auto *scale = gst_bin_get_by_name(GST_BIN(sink), "aspect-scale");
  const bool ready = crop && scale &&
      g_object_class_find_property(G_OBJECT_GET_CLASS(scale), "converter-config");
  if (ready) {
    constexpr auto key = "vtrpon-display-transform";
    using State = std::shared_ptr<DisplayTransform>;
    auto *stored = static_cast<State *>(g_object_get_data(G_OBJECT(scale), key));
    if (!stored) {
      auto state = std::make_shared<DisplayTransform>();
      stored = new State(state);
      g_object_set_data_full(G_OBJECT(scale), key, stored,
          [](gpointer value) { delete static_cast<State *>(value); });
      auto *input = gst_element_get_static_pad(scale, "sink");
      auto *output = gst_element_get_static_pad(scale, "src");
      gst_pad_add_probe(input, GstPadProbeType(GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM | GST_PAD_PROBE_TYPE_BUFFER),
          DisplayTransform::input, new State(state),
          [](gpointer value) { delete static_cast<State *>(value); });
      gst_pad_add_probe(output, GST_PAD_PROBE_TYPE_BUFFER, DisplayTransform::output, new State(state),
          [](gpointer value) { delete static_cast<State *>(value); });
      gst_object_unref(input);
      gst_object_unref(output);
      g_object_set(crop, "aspect-ratio", 0, 1, nullptr);
      g_object_set(scale, "add-borders", FALSE, nullptr);
    }
    std::scoped_lock lock((*stored)->mutex);
    (*stored)->requested = framing;
    (*stored)->width = width;
    (*stored)->height = height;
    ++(*stored)->revision;
  }
  gst_clear_object(&scale);
  gst_clear_object(&crop);
  return ready;
}

bool applyVideoFraming(GstElement *player, const VideoFraming &framing, int width, int height) {
  if (!player) return false;
  GstElement *sink = nullptr;
  g_object_get(player, "video-sink", &sink, nullptr);
  const bool ready = configureVideoFraming(sink, framing, width, height);
  gst_clear_object(&sink);
  return ready;
}

} // namespace vtrpon
