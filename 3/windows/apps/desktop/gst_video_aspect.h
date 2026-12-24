#pragma once

#include "video_aspect_mode.h"

#include <gst/gst.h>

namespace vtrpon {

// Let our sink see the original dimensions. Otherwise playsink can insert
// videoscale upstream and bake letterboxing into the picture before we crop.
// GST_PLAY_FLAG_NATIVE_VIDEO also disables automatic deinterlacing, so the
// ON AIR chain provides that stage explicitly. EDIT already omits it.
constexpr guint kPlayNativeVideo = 1u << 6;

bool applyVideoFraming(GstElement *player, const VideoFraming &framing,
                       int width, int height);

} // namespace vtrpon
