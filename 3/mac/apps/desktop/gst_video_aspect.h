#pragma once

#include "video_aspect_mode.h"

#include <gst/gst.h>

namespace vtrpon {

// Let our sink see the original dimensions. Otherwise playsink can insert
// videoscale upstream and bake letterboxing into the picture before we crop.
// GST_PLAY_FLAG_NATIVE_VIDEO also disables automatic deinterlacing, so the
// ON AIR chain provides that stage explicitly. EDIT already omits it.
constexpr guint kPlayNativeVideo = 1u << 6;

// NV12 has no alpha plane. Carry the visible rectangle with the owned frame
// so Metal can reveal the background outside the picture just like Windows.
struct VideoFramingBounds { float left = 0, top = 0, right = 1, bottom = 1; };
inline GQuark videoFramingBoundsKey() {
  return g_quark_from_static_string("vtrpon-video-framing-bounds");
}
inline VideoFramingBounds videoFramingBounds(GstBuffer *buffer) {
  const auto *bounds = buffer ? static_cast<const VideoFramingBounds *>(
      gst_mini_object_get_qdata(GST_MINI_OBJECT(buffer), videoFramingBoundsKey())) : nullptr;
  return bounds ? *bounds : VideoFramingBounds{};
}

bool applyVideoFraming(GstElement *player, const VideoFraming &framing,
                       int width, int height);
bool configureVideoFraming(GstElement *sink, const VideoFraming &framing,
                          int width, int height);

} // namespace vtrpon
