#pragma once

#include "controller_settings.h"
#include "platform_capabilities.h"

#include <functional>
#include <map>

namespace vtrpon {

// How the 16:9 ON AIR canvas is placed on a fullscreen display whose aspect
// ratio differs. Stretch fills the display (previous behavior); Fit keeps
// 16:9 and leaves black bars (letterbox / pillarbox).
enum class ProgramFullscreenScaling { Stretch, Fit };

inline ProgramFullscreenScaling loadProgramFullscreenScaling(const QSettings &settings) {
  return settings.value(QStringLiteral("video/programFullscreenScaling"),
                        QStringLiteral("stretch")).toString() == QLatin1String("fit")
      ? ProgramFullscreenScaling::Fit : ProgramFullscreenScaling::Stretch;
}

namespace detail {
struct ProgramFullscreenScalingListeners {
  int nextId = 1;
  std::map<int, std::function<void(ProgramFullscreenScaling)>> callbacks;
};
inline ProgramFullscreenScalingListeners &programFullscreenScalingListeners() {
  static ProgramFullscreenScalingListeners listeners;
  return listeners;
}
} // namespace detail

// GUI thread only. Publish only committed settings, including import and reset.
inline int addProgramFullscreenScalingListener(
    std::function<void(ProgramFullscreenScaling)> callback) {
  auto &listeners = detail::programFullscreenScalingListeners();
  const int id = listeners.nextId++;
  listeners.callbacks.emplace(id, std::move(callback));
  return id;
}

inline void removeProgramFullscreenScalingListener(int id) {
  detail::programFullscreenScalingListeners().callbacks.erase(id);
}

inline void notifyProgramFullscreenScaling(ProgramFullscreenScaling mode) {
  const auto &listeners = detail::programFullscreenScalingListeners().callbacks;
  // A resize can synchronously remove another listener.
  const auto snapshot = listeners;
  for (const auto &[id, callback] : snapshot) {
    if (callback && listeners.contains(id)) callback(mode);
  }
}

inline bool saveProgramFullscreenScaling(QSettings &settings, ProgramFullscreenScaling mode) {
  const auto value = [](ProgramFullscreenScaling scaling) {
    return scaling == ProgramFullscreenScaling::Fit ? QStringLiteral("fit")
                                                    : QStringLiteral("stretch");
  };
  settings.sync();
  if (settings.status() != QSettings::NoError || !settings.isWritable()) return false;
  const auto previous = loadProgramFullscreenScaling(settings);
  settings.setValue(QStringLiteral("video/programFullscreenScaling"), value(mode));
  settings.sync();
  if (settings.status() != QSettings::NoError) {
    settings.setValue(QStringLiteral("video/programFullscreenScaling"), value(previous));
    settings.sync();
    return false;
  }
  notifyProgramFullscreenScaling(mode);
  return true;
}

inline ProgramFullscreenScaling currentProgramFullscreenScaling() {
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
  const auto settings = makeControllerSettings();
  return loadProgramFullscreenScaling(settings);
#else
  return ProgramFullscreenScaling::Stretch;
#endif
}

inline bool load4kProgramOutput(const QSettings &settings) {
  return settings.value(QStringLiteral("video/programOutput4k"), false).toBool();
}

inline bool save4kProgramOutput(QSettings &settings, bool enabled) {
  if (!platformFeatureImplemented(PlatformFeature::Output4k)) return false;
  settings.sync();
  if (settings.status() != QSettings::NoError || !settings.isWritable()) return false;
  const bool previous = load4kProgramOutput(settings);
  settings.setValue(QStringLiteral("video/programOutput4k"), enabled);
  settings.sync();
  if (settings.status() == QSettings::NoError) return true;
  settings.setValue(QStringLiteral("video/programOutput4k"), previous);
  settings.sync();
  return false;
}

// Freeze before creating playback/output resources. Saving a preference later
// must not renegotiate live textures or interrupt Program playback.
inline bool initializeProgramOutputResolution(bool commandLine4k = false) {
  auto *app = QCoreApplication::instance();
  if (!app) return false;
  const auto active = app->property("video.startupProgramOutput4k");
  if (active.isValid()) return active.toBool();
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
  const auto settings = makeControllerSettings();
  const bool enabled = commandLine4k || load4kProgramOutput(settings);
#else
  Q_UNUSED(commandLine4k);
  const bool enabled = false;
#endif
  app->setProperty("video.startupProgramOutput4k", enabled);
  return enabled;
}

} // namespace vtrpon
