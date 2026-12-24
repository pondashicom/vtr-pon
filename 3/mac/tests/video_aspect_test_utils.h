#pragma once

#include "video_aspect_mode.h"
#include <QImage>
#include <QPainter>
#include <gst/gst.h>

namespace aspectTest {

// In both 4:3 and portrait, Fill removes the red strip. Stretch keeps
// the strip and Fit also leaves background to the left and right.
inline QImage pattern(int width, int height) {
  QImage image(width, height, QImage::Format_RGB32);
  image.fill(Qt::green);
  QPainter painter(&image);
  painter.fillRect(0, 0, width, height / 10, Qt::red);
  painter.end();
  return image;
}

// Exercise a decoder and ordinary seekable frames as well as imagefreeze.
inline bool makeJpegMedia(const QString &image, const QString &clip,
                          bool video, const char *format = "I420") {
  GError *error = nullptr;
  const auto description = QStringLiteral(
      "filesrc name=input ! pngdec ! imagefreeze num-buffers=%1 ! "
      "video/x-raw,framerate=30/1 ! videoconvert ! video/x-raw,format=%2 ! "
      "jpegenc ! %3 filesink name=output")
      .arg(video ? 270 : 1).arg(QString::fromLatin1(format))
      .arg(video ? QStringLiteral("avimux !") : QString());
  auto *pipeline = gst_parse_launch(description.toUtf8().constData(), &error);
  if (!pipeline || error) {
    g_clear_error(&error);
    if (pipeline) gst_object_unref(pipeline);
    return false;
  }
  auto *input = gst_bin_get_by_name(GST_BIN(pipeline), "input");
  auto *output = gst_bin_get_by_name(GST_BIN(pipeline), "output");
  g_object_set(input, "location", image.toUtf8().constData(), nullptr);
  g_object_set(output, "location", clip.toUtf8().constData(), nullptr);
  gst_object_unref(input);
  gst_object_unref(output);
  auto *bus = gst_element_get_bus(pipeline);
  const auto started = gst_element_set_state(pipeline, GST_STATE_PLAYING);
  auto *end = started == GST_STATE_CHANGE_FAILURE ? nullptr : gst_bus_timed_pop_filtered(
      bus, 8 * GST_SECOND, static_cast<GstMessageType>(GST_MESSAGE_EOS | GST_MESSAGE_ERROR));
  const bool ok = end && GST_MESSAGE_TYPE(end) == GST_MESSAGE_EOS;
  if (end) gst_message_unref(end);
  gst_element_set_state(pipeline, GST_STATE_NULL);
  gst_object_unref(bus);
  gst_object_unref(pipeline);
  return ok;
}

inline bool makeClip(const QString &image, const QString &clip, const char *format = "I420") {
  return makeJpegMedia(image, clip, true, format);
}

inline bool matches(const QImage &image, VideoAspectMode mode) {
  if (image.isNull()) return false;
  const int x = image.width() / 2;
  const int y = image.height() / 2;
  const auto green = [](QColor c) { return c.green() > 200 && c.red() < 50; };
  const auto top = image.pixelColor(x, image.height() / 25);
  const bool fillsWidth = mode != VideoAspectMode::Fit;
  return green(image.pixelColor(x, y)) && green(image.pixelColor(0, y)) == fillsWidth &&
         green(image.pixelColor(image.width() - 1, y)) == fillsWidth &&
         (mode == VideoAspectMode::Fill ? green(top) : top.red() > 200 && top.green() < 50);
}

// The full picture covers x=35..85%, y=15..65%. Crop cuts the visible
// rectangle down to x=45..80%, y=17.5..55%, without recentering the stripe.
inline constexpr VideoFraming adjusted{
    VideoAspectMode::Stretch, 50, 1000, -1000, true, {50, 200, 200, 100}};

inline bool matchesAdjusted(const QImage &image) {
  if (image.isNull()) return false;
  const auto pixel = [&](int x, int y) {
    return image.pixelColor(image.width() * x / 100, image.height() * y / 100);
  };
  const auto green = [](QColor c) { return c.green() > 180 && c.red() < 70; };
  const auto blank = [](QColor c) { return c.green() < 70 && c.red() < 70; };
  return green(pixel(46, 30)) && green(pixel(79, 54)) && pixel(55, 19).red() > 180 &&
         blank(pixel(44, 30)) && blank(pixel(81, 30)) &&
         blank(pixel(55, 16)) && blank(pixel(55, 56));
}
} // namespace aspectTest
