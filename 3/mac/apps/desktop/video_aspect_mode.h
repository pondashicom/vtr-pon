#pragma once

#include <array>

// Framing a file on the ON AIR and EDIT canvases is independent of the
// fullscreen display setting. Fit is also the default for older playlists.
enum class VideoAspectMode { Fit, Stretch, Fill };

constexpr bool validVideoAspectMode(VideoAspectMode mode) {
  return mode == VideoAspectMode::Fit || mode == VideoAspectMode::Stretch ||
         mode == VideoAspectMode::Fill;
}

// Crop distances are thousandths of the original picture, before zoom.
// Keeping all values integral makes the standby key and JSON round trips exact.
struct VideoFraming {
  VideoAspectMode aspectMode = VideoAspectMode::Fit;
  static constexpr int minimumZoom = 10;
  static constexpr int maximumZoom = 400;
  int zoomPercent = 100;
  // Offsets in hundredths of a percent of the 16:9 output, positive right and down.
  int xBasisPoints = 0;
  int yBasisPoints = 0;
  bool cropEnabled = true;
  enum Edge { Top, Bottom, Left, Right };
  std::array<int, 4> cropPermille{};

  constexpr bool operator==(const VideoFraming &) const = default;

  constexpr bool transformed() const {
    return zoomPercent != 100 || xBasisPoints != 0 || yBasisPoints != 0 ||
           (cropEnabled && cropPermille != std::array<int, 4>{});
  }

  constexpr bool valid() const {
    if (!validVideoAspectMode(aspectMode) ||
        zoomPercent < minimumZoom || zoomPercent > maximumZoom) return false;
    if (xBasisPoints < -10000 || xBasisPoints > 10000 ||
        yBasisPoints < -10000 || yBasisPoints > 10000) return false;
    for (int crop : cropPermille)
      if (crop < 0 || crop > 1000) return false;
    return cropPermille[Top] + cropPermille[Bottom] <= 1000 &&
           cropPermille[Left] + cropPermille[Right] <= 1000;
  }
};
