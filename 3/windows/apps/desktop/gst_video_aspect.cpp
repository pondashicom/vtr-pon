#include "gst_video_aspect.h"

#include <gst/video/video.h>
#ifdef _WIN32
#include <gst/d3d11/gstd3d11.h>
#endif

#include <QImage>
#include <QPainter>
#include <algorithm>
#include <mutex>

namespace vtrpon {
namespace {

struct FramingRects {
  QRect source;
  QRect destination;
};

// The scale element supplies a full, unletterboxed texture when transformed.
// Map the original picture into the output first. Intersecting after that
// mapping keeps unmasked pixels stationary, even with asymmetric crops.
FramingRects rectangles(const VideoFraming &f, double aspect, int w, int h) {
  double width = w, height = h;
  if (f.aspectMode != VideoAspectMode::Stretch) {
    const bool fit = f.aspectMode == VideoAspectMode::Fit;
    if ((aspect > width / height) == fit)
      height = width / aspect;
    else
      width = height * aspect;
  }
  width *= f.zoomPercent / 100.0;
  height *= f.zoomPercent / 100.0;
  const double x = (w - width) / 2 + w * (f.xBasisPoints / 10000.0);
  const double y = (h - height) / 2 + h * (f.yBasisPoints / 10000.0);
  const auto crop = [&](int edge) {
    return f.cropEnabled ? f.cropPermille[edge] / 1000.0 : 0.0;
  };
  const double left = std::max(0.0, x + width * crop(VideoFraming::Left));
  const double right = std::min(double(w), x + width * (1 - crop(VideoFraming::Right)));
  const double top = std::max(0.0, y + height * crop(VideoFraming::Top));
  const double bottom = std::min(double(h), y + height * (1 - crop(VideoFraming::Bottom)));
  if (left >= right || top >= bottom) return {};
  const auto rect = [](double l, double t, double r, double b) {
    return QRect(qRound(l), qRound(t), qRound(r) - qRound(l), qRound(b) - qRound(t));
  };
  return {rect((left - x) / width * w, (top - y) / height * h,
               (right - x) / width * w, (bottom - y) / height * h),
          rect(left, top, right, bottom)};
}

// A sink bin can outlive the player during asynchronous teardown. Keep the
// rendering resources on its streaming pad, never on the UI or deck object.
struct DisplayTransform {
  gulong probeId = 0;
  std::mutex mutex;
  VideoFraming requested;

  // The rest of this state belongs to the streaming thread. Recalculate only
  // when input geometry or the operator's settings change.
  GstCaps *originalCaps = nullptr;
  GstCaps *outputCaps = nullptr;
  GstVideoInfo source{};
  GstVideoInfo info{};
  VideoFraming applied;
  FramingRects rects;

  ~DisplayTransform() {
    gst_clear_caps(&originalCaps);
    gst_clear_caps(&outputCaps);
#ifdef _WIN32
    clear();
#endif
  }

  bool updateGeometry(GstPad *pad, const VideoFraming &framing) {
    auto *scale = gst_pad_get_parent_element(pad);
    auto *sink = scale ? gst_element_get_static_pad(scale, "sink") : nullptr;
    auto *original = sink ? gst_pad_get_current_caps(sink) : nullptr;
    auto *caps = gst_pad_get_current_caps(pad);
    gst_clear_object(&sink);
    gst_clear_object(&scale);
    const bool changed = original != originalCaps || caps != outputCaps;
    if (changed) {
      gst_clear_caps(&originalCaps);
      gst_clear_caps(&outputCaps);
      originalCaps = original;
      outputCaps = caps;
      if (!original || !caps || !gst_video_info_from_caps(&source, original) ||
          !gst_video_info_from_caps(&info, caps) || source.par_n <= 0 || source.par_d <= 0) {
        gst_clear_caps(&originalCaps);
        gst_clear_caps(&outputCaps);
        return false;
      }
    } else {
      gst_clear_caps(&original);
      gst_clear_caps(&caps);
      if (!originalCaps || !outputCaps) return false;
    }
    if (changed || framing != applied) {
      const double aspect = double(source.width) * source.par_n / source.height / source.par_d;
      rects = rectangles(framing, aspect, info.width, info.height);
      applied = framing;
    }
    return true;
  }

#ifdef _WIN32
  GstBufferPool *pool = nullptr;
  GstD3D11Converter *converter = nullptr;
  GstVideoInfo format{};
  QRect lastSource;
  QRect lastDestination;

  void clear() {
    if (pool) gst_buffer_pool_set_active(pool, FALSE);
    gst_clear_object(&pool);
    gst_clear_object(&converter);
    lastSource = {};
    lastDestination = {};
  }

  bool prepare(GstD3D11Device *device, GstCaps *caps, const GstVideoInfo &info) {
    if (pool && converter && GST_D3D11_BUFFER_POOL(pool)->device == device &&
        gst_video_info_is_equal(&info, &format)) return true;
    clear();
    auto *params = gst_d3d11_allocation_params_new(device, &info,
        GST_D3D11_ALLOCATION_FLAG_DEFAULT,
        D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, 0);
    if (!params) return false;
    pool = gst_d3d11_buffer_pool_new(device);
    auto *config = gst_buffer_pool_get_config(pool);
    gst_buffer_pool_config_set_params(config, caps, static_cast<guint>(info.size), 0, 0);
    gst_buffer_pool_config_set_d3d11_allocation_params(config, params);
    gst_d3d11_allocation_params_free(params);
    if (!gst_buffer_pool_set_config(pool, config) || !gst_buffer_pool_set_active(pool, TRUE))
      return false;
    format = info;
    auto *options = gst_structure_new("config", GST_D3D11_CONVERTER_OPT_BACKEND,
        GST_TYPE_D3D11_CONVERTER_BACKEND, GST_D3D11_CONVERTER_BACKEND_SHADER, nullptr);
    converter = gst_d3d11_converter_new(device, &info, &info, options);
    return converter != nullptr;
  }

  GstBuffer *renderGpu(GstD3D11Device *device, GstBuffer *input) {
    if (!prepare(device, outputCaps, info)) return nullptr;
    GstBuffer *output = nullptr;
    if (gst_buffer_pool_acquire_buffer(pool, &output, nullptr) != GST_FLOW_OK) return nullptr;
    const auto &s = rects.source;
    const auto &d = rects.destination;
    if (s.isEmpty() || d.isEmpty()) {
      auto *mem = GST_D3D11_MEMORY_CAST(gst_buffer_peek_memory(output, 0));
      auto *view = gst_d3d11_memory_get_render_target_view(mem, 0);
      if (view) {
        const float empty[4]{};
        gst_d3d11_device_lock(device);
        gst_d3d11_device_get_device_context_handle(device)->ClearRenderTargetView(view, empty);
        gst_d3d11_device_unlock(device);
        return output;
      }
    } else {
      if (lastSource != s || lastDestination != d) {
        g_object_set(converter, "src-x", s.x(), "src-y", s.y(),
            "src-width", s.width(), "src-height", s.height(),
            "dest-x", d.x(), "dest-y", d.y(),
            "dest-width", d.width(), "dest-height", d.height(),
            "fill-border", TRUE, "border-color", guint64{0}, nullptr);
        lastSource = s;
        lastDestination = d;
      }
      if (gst_d3d11_converter_convert_buffer(converter, input, output)) return output;
    }
    gst_buffer_unref(output);
    return nullptr;
  }
#endif

  // Only the non-D3D EDIT fallback uses system memory (BGRA).
  static GstBuffer *renderCpu(GstBuffer *input, const GstVideoInfo &info,
                              const FramingRects &rects) {
    GstVideoFrame in{}, out{};
    if (!gst_video_frame_map(&in, &info, input, GST_MAP_READ)) return nullptr;
    auto *output = gst_buffer_new_allocate(nullptr, info.size, nullptr);
    if (output && gst_video_frame_map(&out, &info, output, GST_MAP_WRITE)) {
      const QImage src(static_cast<const uchar *>(in.data[0]), info.width, info.height,
                       in.info.stride[0], QImage::Format_ARGB32);
      QImage dst(static_cast<uchar *>(out.data[0]), info.width, info.height,
                 out.info.stride[0], QImage::Format_ARGB32);
      dst.fill(Qt::black);
      if (!rects.source.isEmpty() && !rects.destination.isEmpty()) {
        QPainter painter(&dst);
        painter.setRenderHint(QPainter::SmoothPixmapTransform);
        painter.drawImage(rects.destination, src, rects.source);
      }
      gst_video_frame_unmap(&out);
    } else {
      gst_clear_buffer(&output);
    }
    gst_video_frame_unmap(&in);
    return output;
  }

  static GstPadProbeReturn process(GstPad *pad, GstPadProbeInfo *probe, gpointer data) {
    auto &self = *static_cast<DisplayTransform *>(data);
    VideoFraming framing;
    {
      std::scoped_lock lock(self.mutex);
      framing = self.requested;
    }
    GstBuffer *output = nullptr;
    auto *input = GST_PAD_PROBE_INFO_BUFFER(probe);
    if (self.updateGeometry(pad, framing)) {
#ifdef _WIN32
      auto *memory = gst_buffer_peek_memory(input, 0);
      if (gst_is_d3d11_memory(memory))
        output = self.renderGpu(GST_D3D11_MEMORY_CAST(memory)->device, input);
      else
#endif
        output = renderCpu(input, self.info, self.rects);
    }
    if (!output) {
      if (auto *element = gst_pad_get_parent_element(pad)) {
        gst_element_message_full(element, GST_MESSAGE_ERROR, GST_STREAM_ERROR,
            GST_STREAM_ERROR_FAILED, g_strdup("Could not render video framing"),
            nullptr, __FILE__, G_STRFUNC, __LINE__);
        gst_object_unref(element);
      }
      return GST_PAD_PROBE_DROP;
    }
    gst_buffer_copy_into(output, input,
        GstBufferCopyFlags(GST_BUFFER_COPY_FLAGS | GST_BUFFER_COPY_TIMESTAMPS), 0, -1);
    GST_PAD_PROBE_INFO_DATA(probe) = output;
    gst_buffer_unref(input);
    return GST_PAD_PROBE_OK;
  }
};

} // namespace

bool applyVideoFraming(GstElement *player, const VideoFraming &framing, int width, int height) {
  if (!player || width <= 0 || height <= 0 || !framing.valid()) return false;
  GstElement *sink = nullptr;
  g_object_get(player, "video-sink", &sink, nullptr);
  if (!sink) return false;
  auto *crop = gst_bin_get_by_name(GST_BIN(sink), "aspect-crop");
  auto *scale = gst_bin_get_by_name(GST_BIN(sink), "aspect-scale");
  auto *pad = scale ? gst_element_get_static_pad(scale, "src") : nullptr;
  bool ready = crop && pad;
  if (ready) {
    constexpr auto key = "vtrpon-display-transform";
    auto *state = static_cast<DisplayTransform *>(g_object_get_data(G_OBJECT(pad), key));
    const bool transform = framing.transformed();
    if (state && !transform) {
      // The probe's destroy notify releases the pool after in-flight work.
      g_object_set_data(G_OBJECT(pad), key, nullptr);
      gst_pad_remove_probe(pad, state->probeId);
      state = nullptr;
    }
    if (!state || !transform) {
      // Do not renegotiate caps for every step of a zoom or position edit.
      const bool fit = !transform && framing.aspectMode == VideoAspectMode::Fit;
      const bool fill = !transform && framing.aspectMode == VideoAspectMode::Fill;
      g_object_set(scale, "add-borders", fit ? TRUE : FALSE, nullptr);
      g_object_set(crop, "aspect-ratio", fill ? width : 0, fill ? height : 1, nullptr);
    }
    if (transform) {
      if (!state) {
        state = new DisplayTransform;
        state->requested = framing;
        state->probeId = gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BUFFER,
            DisplayTransform::process, state,
            [](gpointer data) { delete static_cast<DisplayTransform *>(data); });
        ready = state->probeId != 0;
        if (ready) g_object_set_data(G_OBJECT(pad), key, state);
        else delete state;
      } else {
        std::scoped_lock lock(state->mutex);
        state->requested = framing;
      }
    }
  }
  gst_clear_object(&pad);
  gst_clear_object(&scale);
  gst_clear_object(&crop);
  gst_object_unref(sink);
  return ready;
}

} // namespace vtrpon
