#include "controller_settings_dialog.h"
#include "controller_settings_io.h"
#include "program_fullscreen_layout.h"
#include "view_menu_controller.h"

#include <QApplication>
#include <QComboBox>
#include <QDir>
#include <QMenuBar>
#include <QTemporaryDir>
#include <cstdio>
#include <memory>

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "Parity settings line %d: %s\n", __LINE__, #x); return 1; } } while (false)

int runMacParitySettingsRegression() {
  using namespace vtrpon;
  using Scaling = ProgramFullscreenScaling;
  auto settings = makeControllerSettings();
  CHECK(replaceControllerSettings(settings, {}));
  QWidget output, controller, page;
  QMenuBar menu;
  output.resize(1920, 1200);
  auto *background = new QWidget(&output);
  auto *picture = new QWidget(&output);
  auto *layout = new ProgramFullscreenLayout(&output, QSize(1920, 1080), background, picture);
  layout->setGeometry(output.rect());
  ViewMenuController view(&menu, &output, &controller);
  std::unique_ptr<QWidget> controls(view.createSettingsWidget(&page));
  auto *scaling = controls->findChild<QComboBox *>("videoOutputFullscreenScalingComboBox");
  CHECK(scaling && scaling->isEnabled() && scaling->count() == 2);
  scaling->setCurrentIndex(1);
  CHECK(currentProgramFullscreenScaling() == Scaling::Fit);
  CHECK(picture->geometry() == QRect(0, 60, 1920, 1080));
  CHECK(background->geometry() == output.rect());
  CHECK(ProgramFullscreenLayout::contentRect(QRect(0, 0, 3440, 1440), QSize(3840, 2160), Scaling::Fit)
        == QRect(440, 0, 2560, 1440));
  CHECK(ProgramFullscreenLayout::contentRect(QRect(10, 5, 1024, 768), QSize(1920, 1080), Scaling::Fit)
        == QRect(10, 101, 1024, 576));
  QTemporaryDir directory;
  CHECK(directory.isValid());
  const auto path = directory.filePath("settings.json");
  CHECK(exportControllerSettings(settings, path));
  CHECK(replaceControllerSettings(settings, {}));
  CHECK(layout->scaling() == Scaling::Stretch && picture->geometry() == output.rect());
  CHECK(importControllerSettings(settings, path));
  CHECK(layout->scaling() == Scaling::Fit && picture->geometry() == QRect(0, 60, 1920, 1080));
  auto invalid = controllerSettingsSnapshot(settings);
  invalid.insert("video/programFullscreenScaling", "invalid");
  CHECK(!replaceControllerSettings(settings, invalid));
  CHECK(layout->scaling() == Scaling::Fit);

  ControllerSettingsDialog dialog(nullptr, nullptr, nullptr, nullptr, nullptr);
  auto *device = dialog.findChild<QComboBox *>("programOutputDeviceComboBox");
  CHECK(device && device->currentIndex() >= 0);
  const auto selected = device->currentData().toString();
  QStringList requests;
  bool retry = false;
  QObject observer;
  QObject::connect(&dialog, &ControllerSettingsDialog::programOutputDeviceChanged,
      &observer, [&](const QString &id, bool isRetry) { requests.append(id); retry = isRetry; });
  dialog.setProgramOutputState(selected, "settings.output.applied");
  device->activated(device->currentIndex());
  CHECK(requests.isEmpty());
  dialog.setProgramOutputState(selected, "settings.output.failed");
  device->activated(device->currentIndex());
  device->activated(device->currentIndex());
  CHECK(retry && requests == QStringList{selected});
  const auto captures = qEnvironmentVariable("VTRPON_TEST_CAPTURE_DIR");
  if (!captures.isEmpty()) {
    CHECK(QDir().mkpath(captures));
    controls->resize(540, controls->sizeHint().height());
    const auto suffix = QCoreApplication::arguments().contains("--japanese") ? "ja" : "en";
    CHECK(controls->grab().save(QDir(captures).filePath(QString("fullscreen-settings-%1.png").arg(suffix))));
  }
  view.requestShutdown();
  CHECK(view.shutdownComplete());
  std::puts("PASS: Mac fullscreen controls, persistence/import/reset, and deliberate audio retry");
  return 0;
}
