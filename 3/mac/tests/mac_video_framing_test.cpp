#include "gst_video_aspect.h"
#include <gst/app/gstappsink.h>
#include <gst/video/video.h>
#include <iostream>

namespace {
bool run(const char *format, const char *par) {
  const auto description = std::string(
      "videotestsrc is-live=true pattern=solid-color foreground-color=0xff00ff00 ! "
      "video/x-raw,width=128,height=72,framerate=30/1,pixel-aspect-ratio=") + par +
      ",format=" + format + " ! aspectratiocrop name=aspect-crop aspect-ratio=0/1 ! "
      "videoscale name=aspect-scale ! video/x-raw,width=128,height=72,pixel-aspect-ratio=1/1,format=" +
      format + " ! videoconvert ! video/x-raw,format=BGRA ! "
      "appsink name=output sync=false max-buffers=1 leaky-type=downstream";
  GError *error = nullptr;
  auto *pipeline = gst_parse_launch(description.c_str(), &error);
  if (!pipeline || error) { g_clear_error(&error); gst_clear_object(&pipeline); return false; }
  auto *sink = gst_bin_get_by_name(GST_BIN(pipeline), "output");
  GstClockTime previous = GST_CLOCK_TIME_NONE;
  const auto allGreen = [](auto green) { return green(50, 50) && green(1, 50) && green(50, 1); };
  const auto allBlank = [](auto green) { return !green(50, 50) && !green(1, 50) && !green(99, 99); };
  const auto check = [&](VideoFraming f, auto matches, const char *name) {
    if (!vtrpon::configureVideoFraming(pipeline, f, 128, 72)) return false;
    bool matched = false;
    for (int i = 0; i < 30 && !matched; ++i) {
      auto *sample = gst_app_sink_try_pull_sample(GST_APP_SINK(sink), GST_SECOND);
      if (!sample) break;
      GstVideoInfo info{};
      GstVideoFrame frame{};
      auto *buffer = gst_sample_get_buffer(sample);
      if (gst_video_info_from_caps(&info, gst_sample_get_caps(sample)) &&
          gst_video_frame_map(&frame, &info, buffer, GST_MAP_READ)) {
        const auto green = [&](int x, int y) {
          auto *row = static_cast<const guint8 *>(frame.data[0]) +
                      (info.height * y / 100) * frame.info.stride[0];
          const auto *pixel = row + (info.width * x / 100) * 4;
          return pixel[1] > 180 && pixel[2] < 70;
        };
        const auto pts = GST_BUFFER_PTS(buffer);
        matched = (!GST_CLOCK_TIME_IS_VALID(previous) || pts > previous) && matches(green);
        previous = pts;
        gst_video_frame_unmap(&frame);
      }
      gst_sample_unref(sample);
    }
    if (!matched) std::cerr << "FAIL: " << format << " PAR " << par << ' ' << name << '\n';
    return matched;
  };
  VideoFraming stretch{VideoAspectMode::Stretch};
  bool ok = vtrpon::configureVideoFraming(pipeline, stretch, 128, 72) &&
            gst_element_set_state(pipeline, GST_STATE_PLAYING) != GST_STATE_CHANGE_FAILURE;
  ok &= check(stretch, allGreen, "same-size source is rendered");
  VideoFraming adjusted{VideoAspectMode::Stretch, 50, 1000, -1000, true, {50, 200, 200, 100}};
  ok &= check(adjusted, [](auto green) {
    return green(48, 30) && green(77, 50) && !green(42, 30) && !green(83, 30) &&
           !green(55, 14) && !green(55, 58);
  }, "position/size/crop change without caps changes");
  adjusted.cropPermille = {0, 0, 400, 600};
  ok &= check(adjusted, allBlank, "100 percent crop supplies timed black frames");
  adjusted.cropEnabled = false;
  ok &= check(adjusted, [](auto green) { return green(37, 50) && green(83, 50); },
              "disabling crop preserves the values and restores the picture");
  adjusted = {VideoAspectMode::Stretch, 10, 10000, 10000};
  ok &= check(adjusted, allBlank, "off-canvas picture supplies timed black frames");
  adjusted = {VideoAspectMode::Stretch, 400};
  ok &= check(adjusted, allGreen, "maximum zoom clips to the canvas");
  adjusted = {VideoAspectMode::Stretch, 10};
  ok &= check(adjusted, [](auto green) { return green(50, 50) && !green(40, 50); },
              "minimum zoom restores the background");
  ok &= check({}, [par](auto green) {
    return green(50, 50) && green(1, 50) && (green(50, 1) == (std::string(par) == "1/1"));
  }, "reset and source pixel aspect ratio");
  auto *scale = gst_bin_get_by_name(GST_BIN(pipeline), "aspect-scale");
  auto *pad = gst_element_get_static_pad(scale, "src");
  auto *caps = gst_pad_get_current_caps(pad);
  GstVideoInfo info{};
  ok &= caps && gst_video_info_from_caps(&info, caps) &&
        GST_VIDEO_INFO_FORMAT(&info) == gst_video_format_from_string(format);
  gst_clear_caps(&caps);
  gst_object_unref(pad);
  gst_object_unref(scale);
  gst_element_set_state(pipeline, GST_STATE_NULL);
  gst_object_unref(sink);
  gst_object_unref(pipeline);
  return ok;
}
} // namespace

int main(int argc, char **argv) {
  gst_init(&argc, &argv);
  bool ok = true;
  for (const auto *format : {"BGRA", "NV12"})
    for (const auto *par : {"1/1", "4/3"}) ok &= run(format, par);
  if (ok) std::cout << "PASS: BGRA/NV12 framing, crop/zoom boundaries, PAR and timestamps\n";
  return ok ? 0 : 1;
}
