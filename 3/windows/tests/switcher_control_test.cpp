#include "atem_addon_switcher.h"
#include <QFile>
#include "switcher_control.h"
#include "controller_operations.h"

#include <QCoreApplication>
#include <QEvent>
#include <QTemporaryDir>
#include <QElapsedTimer>
#include <QThread>
#include <QSettings>
#include <atomic>
#include <iostream>
#include <thread>

bool runRolandVr50HdLanRegression();
bool runRolandSwitcherTrialRegression();

namespace vtrpon {
namespace {
std::atomic_bool adapterOnGui{false};
std::atomic_int liveAdapters{0};
std::atomic_bool overlappingAdapters{false};
std::atomic_int commandSequence{0};
std::atomic_bool commandOrderFailed{false};
class FakeSwitcher final : public SwitcherDevice {
public:
  using SwitcherDevice::SwitcherDevice;
  bool open(QString *) override {
    adapterOnGui.store(QThread::currentThread() == QCoreApplication::instance()->thread());
    if (liveAdapters.fetch_add(1) != 0) overlappingAdapters.store(true);
    opened_ = true;
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    return true;
  }
  void close() override {
    if (opened_) { --liveAdapters; opened_ = false; }
    emit programInputChanged(1);
    emit errorOccurred(QStringLiteral("retired device"));
  }
  bool setProgramInput(int, QString *) override {
    if (QThread::currentThread() == QCoreApplication::instance()->thread()) adapterOnGui.store(true);
    if (commandSequence.fetch_add(1) != 0) commandOrderFailed.store(true);
    return true;
  }
  bool setFadeToBlack(bool, QString *) override {
    if (QThread::currentThread() == QCoreApplication::instance()->thread()) adapterOnGui.store(true);
    if (commandSequence.fetch_add(1) != 1) commandOrderFailed.store(true);
    return true;
  }
  void notify(int source = 1) { emit programInputChanged(source); }
  void queueNotifications() {
    // AutoConnection queues the signal to the Controller thread. Joining
    // leaves the delivery pending while applySettings replaces the device.
    std::thread worker([this] {
      emit programInputChanged(1);
      emit errorOccurred(QStringLiteral("queued retired device"));
    });
    worker.join();
  }
private:
  bool opened_ = false;
};
}

class SwitcherControlTest {
public:
  static std::function<void(int)> attach(SwitcherController &controller, RolandSwitcherModel device,
                                         bool usbMidi, int source) {
    controller.deviceFactory_ = [](bool, bool, QObject *parent) { return new FakeSwitcher(parent); };
    SwitcherControlSettings settings;
    settings.rolandV8HdEnabled = true;
    settings.rolandModel = device;
    RolandModelSettings model;
    model.sourceNumber = source;
    model.takeOnAirWhenProgramSelected = model.takeProgramWhenOnAir = true;
    model.useUsbMidi = usbMidi;
    setActiveRolandSettings(settings, model);
    settings.timingProfiles[settings.timingKey()] = {1, true, true, 3, 2, 30000};
    controller.applySettings(settings);
    return [&controller](int source) { controller.device_->programInputChanged(source); };
  }

  static bool run(ProgramPlayoutController *program) {
    QTemporaryDir directory;
    if (!directory.isValid()) return false;
    const auto previousFile = qgetenv("VTRPON_SWITCHER_SETTINGS_FILE");
    qputenv("VTRPON_SWITCHER_SETTINGS_FILE",
            directory.filePath(QStringLiteral("switcher.ini")).toUtf8());
    // Existing users keep their V-8HD settings without any migration.
    {
      QSettings legacy(directory.filePath(QStringLiteral("switcher.ini")), QSettings::IniFormat);
      legacy.setValue("switcher/rolandV8Hd/sourceNumber", 8);
      legacy.setValue("switcher/rolandV8Hd/takeProgramWhenOnAir", true);
      legacy.sync();
    }
    auto persisted = loadSwitcherControlSettings();
    if (persisted.atemConnection != AtemConnection{}) return false;
    for (const char *bad : {"", "0.0.0.0", "255.255.255.255", "224.0.0.1", "127.0.0.1",
                            "10.1", "10.0.0.256", "010.0.0.1", "atem.local", "::1",
                            "192.168.1.1:9910", "http://10.0.0.1", "1.2.3.4\n"}) {
      persisted.atemConnection = {"lan", bad};
      if (saveSwitcherControlSettings(persisted) || loadSwitcherControlSettings().atemConnection != AtemConnection{})
        return false;
    }
    persisted.atemConnection = {"lan", "192.168.10.240"};
    if (persisted.rolandModel != RolandSwitcherModel::V8Hd ||
        persisted.rolandV8HdSourceNumber != 8 || !persisted.takeProgramWhenOnAir)
      return false;
    persisted.rolandModel = RolandSwitcherModel::Vr50HdMk2;
    persisted.rolandVr50HdHost = "127.0.0.1";
    persisted.rolandVr50HdSourceNumber = 4;
    persisted.rolandVr50HdTakeOnAirWhenProgramSelected = true;
    persisted.timingProfiles.insert(persisted.timingKey(), {2, true, false, 3, 2, 59940});
    persisted.timingProfiles.insert("atem", {1, false, true, 0, 6, 24000});
    if (persisted.timing().delayMs(3) != 50 || persisted.timingProfiles.value("atem").delayMs(6) != 250)
      return false;
    if (!saveSwitcherControlSettings(persisted) || loadSwitcherControlSettings() != persisted)
      return false;
    for (const auto &profile : rolandSwitcherProfiles()) {
      if (profile.model == RolandSwitcherModel::V8Hd || profile.model == RolandSwitcherModel::Vr50HdMk2) continue;
      persisted.rolandModel = profile.model;
      RolandModelSettings model; model.sourceNumber = profile.inputs; model.host = "127.0.0.1";
      model.password = "Password"; model.serialPort = "COM3";
      model.takeProgramWhenOnAir = true; model.takeOnAirWhenProgramSelected = profile.receive; model.ftbFollowsProgram = profile.fade;
      setActiveRolandSettings(persisted, model);
      if (!saveSwitcherControlSettings(persisted) || loadSwitcherControlSettings() != persisted) return false;
      if (rolandHasUsbMidiChoice(profile.model)) {
        model.useUsbMidi = true;
        setActiveRolandSettings(persisted, model);
        if (!saveSwitcherControlSettings(persisted) || loadSwitcherControlSettings() != persisted) return false;
      }
    }
    saveSwitcherControlSettings({});
    std::atomic<FakeSwitcher *> currentAdapter{nullptr};
    SwitcherController controller(program);
    if (previousFile.isNull()) qunsetenv("VTRPON_SWITCHER_SETTINGS_FILE");
    else qputenv("VTRPON_SWITCHER_SETTINGS_FILE", previousFile);
    controller.deviceFactory_ = [&](bool, bool, QObject *parent) {
      auto *adapter = new FakeSwitcher(parent);
      currentAdapter.store(adapter);
      return adapter;
    };
    ControllerOperations operations;
    int takes = 0;
    int notifications = 0;
    bool takeAvailable = true;
    bool outboundSuppressedDuringTake = true;
    bool allSourcesAreSwitcher = true;
    QString lastSource;
    operations.setGuard(ControllerOperations::Action::TakeSelectedOnAir,
                        &operations, [&] { return takeAvailable; });
    operations.bind(ControllerOperations::Action::TakeSelectedOnAir,
                    &operations, [&] {
      ++takes;
      outboundSuppressedDuringTake &= controller.suppressProgramToSwitcher_;
      // The actual operation can synchronously publish both state changes.
      controller.handleProgramOnAirChanged(true);
      controller.handleProgramFtbChanged(true);
    });
    QObject::connect(&operations, &ControllerOperations::operationAboutToExecute,
                     &operations, [&](ControllerOperations::Action action,
                                      const QVariantList &, const QString &source) {
      if (action != ControllerOperations::Action::TakeSelectedOnAir) return;
      ++notifications;
      lastSource = source;
      allSourcesAreSwitcher &= source == QLatin1String("Switcher");
    });
    controller.setOperations(&operations);
    bool ok = true;
    const auto expect = [&](bool condition, const char *message) {
      if (!condition) std::cerr << "FAIL: switcher: " << message << '\n';
      ok &= condition;
    };
    const auto flush = [&] {
      QElapsedTimer timer;
      timer.start();
      while (timer.elapsed() < 250) {
        QCoreApplication::processEvents();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
    };
    const auto queueNotifications = [](SwitcherDevice *device) {
      std::thread sender([device] {
        device->programInputChanged(1);
        device->errorOccurred(QStringLiteral("queued retired device"));
      });
      sender.join();
    };
    SwitcherControlSettings settings;
    settings.rolandV8HdEnabled = true;
    settings.takeProgramWhenOnAir = true;
    settings.takeOnAirWhenProgramSelected = true;
    settings.ftbFollowsProgram = true;
    settings.atemTakeProgramWhenOnAir = true;
    settings.atemTakeOnAirWhenProgramSelected = true;
    settings.atemFtbFollowsProgram = true;
    controller.applySettings(settings);
    auto *old = controller.device_;
    flush();
    const auto notifyCurrentAdapter = [&] {
      auto *adapter = currentAdapter.load();
      return adapter && QMetaObject::invokeMethod(adapter, [adapter] {
        adapter->notify();
      }, Qt::QueuedConnection);
    };
    expect(notifyCurrentAdapter(), "current fake adapter can queue input");
    flush();
    expect(takes == 1, "current Roland notification takes");
    expect(notifications == 1 && lastSource == QLatin1String("Switcher"),
           "adapter input enters the common operation with Switcher source");
    takeAvailable = false;
    expect(notifyCurrentAdapter(), "current fake adapter can queue guarded input");
    flush();
    expect(takes == 1 && notifications == 1,
           "rejected common guard neither takes nor notifies manual intervention");
    expect(!controller.suppressProgramToSwitcher_, "guard rejection restores outbound state");
    takeAvailable = true;
    old->programInputChanged(2);
    expect(takes == 1, "different source is ignored");
    controller.handleSwitcherProgramInputChanged(1);
    expect(takes == 1, "notification without the current sender is ignored");

    queueNotifications(old);
    settings.rolandV8HdEnabled = false;
    controller.applySettings(settings);
    old->programInputChanged(1);
    flush();
    expect(takes == 1, "disabled device, close and queued notifications ignored");
    expect(controller.switcherConnectionDetail() == QStringLiteral("Disabled"),
           "retired errors do not overwrite disabled state");

    settings.rolandV8HdEnabled = true;
    controller.applySettings(settings);
    old = controller.device_;
    queueNotifications(old);
    settings.rolandV8HdEnabled = false;
    controller.applySettings(settings);
    settings.rolandV8HdEnabled = true;
    controller.applySettings(settings);
    old->programInputChanged(1);
    flush();
    expect(takes == 1, "old generation ignored after re-enable");
    expect(controller.switcherReady(), "old queued error cannot clear ready state");
    controller.device_->programInputChanged(1);
    expect(takes == 2, "new generation still takes");

    old = controller.device_;
    queueNotifications(old);
    settings.atemEnabled = true;
    controller.applySettings(settings);
    old->programInputChanged(1);
    flush();
    expect(takes == 2 && controller.switcherReady(),
           "Roland notifications ignored after switching to ATEM");
    old = controller.device_;
    queueNotifications(old);
    settings.atemConnection = {"lan", "192.168.10.240"};
    controller.applySettings(settings);
    expect(!controller.switcherReady() && old != controller.device_, "LAN starts a fresh session");
    controller.handleProgramOnAirChanged(true);
    controller.handleProgramFtbChanged(true);
    flush();
    expect(takes == 2 && controller.switcherReady() && commandSequence.load() == 0,
           "old USB events and commands during LAN connection are discarded");
    const auto generation = controller.deviceGeneration_;
    settings.atemConnection.ipAddress = "192.168.10.241";
    controller.applySettings(settings);
    flush();
    expect(controller.deviceGeneration_ == generation + 1 && controller.switcherReady(),
           "changing the IP replaces the adapter");
    controller.retryConnection();
    flush();
    expect(controller.deviceGeneration_ == generation + 2 && controller.switcherReady() && takes == 2,
           "manual reconnect does not cause a take");
    controller.device_->programInputChanged(1);
    settings.timingProfiles["atem"].startFrames = 6;
    controller.applySettings(settings);
    controller.device_->programInputChanged(1);
    controller.device_->programInputChanged(2);
    flush();
    expect(takes == 3, "leaving before delayed take cancels it");
    expect(takes == 3, "current ATEM notification takes");

    old = controller.device_;
    queueNotifications(old);
    settings.atemTakeOnAirWhenProgramSelected = false;
    controller.applySettings(settings);
    flush();
    controller.device_->programInputChanged(1);
    expect(takes == 3, "receive mode disabled rejects old and current notifications");
    expect(notifications == 3 && allSourcesAreSwitcher,
           "only current accepted inputs notify with Switcher source");
    expect(outboundSuppressedDuringTake && commandSequence.load() == 0,
           "PROGRAM and FTB state changes during received takes do not echo outbound");
    expect(!controller.suppressProgramToSwitcher_, "received take restores outbound state");
    // A submitted sample and a displayed sample belong to different stages.
    struct Display final : SwitcherPlayout {
      SwitcherFrame state{2, 1, 2, 17, 17, 16, true, false};
      bool held = false;
      SwitcherFrame switcherFrame() const override { return state; }
      void switcherOperation(bool, bool) override {}
      void cancelSwitcherTake(bool) override {}
      void holdSwitcherPlayback() override { held = true; }
      void resumeSwitcherPlayback() override { held = false; }
    } display;
    auto *actualPlayout = controller.playout_;
    controller.playout_ = &display;
    settings.timingProfiles["atem"].waitForFrame = true;
    settings.timingProfiles["atem"].switchFrames = 3;
    controller.applySettings(settings);
    controller.handleProgramOnAirChanged(true);
    controller.checkFrame();
    expect(display.held && controller.waitingForOutput_ && !controller.delayedSwitch_.isActive(),
           "previous presentation cannot release the current take");
    display.state.presented = 17;
    controller.checkFrame();
    expect(display.held && controller.delayedSwitch_.isActive(), "outgoing frame delay follows presentation");
    flush();
    expect(!display.held && commandSequence.load() == 1, "one switch request releases playback");
    controller.playout_ = actualPlayout;
    controller.handleProgramFtbChanged(true);
    flush();
    expect(commandSequence.load() == 2 && !commandOrderFailed.load(),
           "PROGRAM and FTB commands execute serially on the worker");
    settings.atemEnabled = false;
    settings.rolandV8HdEnabled = true;
    settings.rolandModel = RolandSwitcherModel::Vr50HdMk2;
    settings.rolandVr50HdHost = "127.0.0.1";
    settings.rolandVr50HdSourceNumber = 4;
    settings.rolandVr50HdTakeOnAirWhenProgramSelected = true;
    settings.rolandVr50HdTakeProgramWhenOnAir = true;
    settings.rolandVr50HdFtbFollowsProgram = true;
    controller.applySettings(settings);
    flush();
    expect(controller.activeSourceNumber() == 4 &&
           controller.activeTakeProgramWhenOnAir() &&
           controller.activeTakeOnAirWhenProgramSelected() &&
           controller.activeFtbFollowsProgram(), "VR model selects its own settings");
    controller.device_->programInputChanged(1);
    expect(takes == 3, "V-8HD source is ignored with VR selected");
    controller.device_->programInputChanged(4);
    expect(takes == 4, "VR input reaches the common ON AIR operation");
    old = controller.device_;
    settings.rolandVr50HdHost = "127.0.0.2";
    controller.applySettings(settings);
    old->programInputChanged(4);
    flush();
    expect(takes == 4 && controller.device_ != old, "LAN endpoint changes replace the adapter");
    settings.rolandModel = RolandSwitcherModel::Vr120Hd;
    RolandModelSettings dualTransport;
    dualTransport.sourceNumber = 12; dualTransport.ftbFollowsProgram = true;
    dualTransport.takeProgramWhenOnAir = dualTransport.takeOnAirWhenProgramSelected = true;
    setActiveRolandSettings(settings, dualTransport);
    controller.applySettings(settings); flush();
    expect(controller.activeFtbFollowsProgram() && controller.startCheck(), "LAN FTB and report remain available");
    old = controller.device_;
    dualTransport.useUsbMidi = true; setActiveRolandSettings(settings, dualTransport);
    controller.applySettings(settings); old->programInputChanged(12); flush();
    expect(controller.device_ != old && takes == 4 && !controller.checkSession().active(),
           "USB selection replaces the LAN adapter, stops its report and rejects retired notifications");
    expect(!controller.activeFtbFollowsProgram() && activeRolandSettings(controller.settings()).ftbFollowsProgram,
           "USB disables runtime FTB while preserving the LAN preference");
    const int commandsBeforeFade = commandSequence.load();
    controller.handleProgramFtbChanged(true); flush();
    expect(commandSequence.load() == commandsBeforeFade, "USB FTB never reaches the adapter");
    expect(controller.startCheck() && controller.checkSession().report()["transport"] == "USB MIDI" &&
           !controller.checkSession().report()["capabilities"].toObject()["fade"].toBool(),
           "USB report uses the selected connection and its capabilities");
    old = controller.device_;
    dualTransport.useUsbMidi = false; setActiveRolandSettings(settings, dualTransport);
    controller.applySettings(settings); old->programInputChanged(12); flush();
    expect(controller.device_ != old && takes == 4 && controller.activeFtbFollowsProgram() &&
           !controller.checkSession().active(), "returning to LAN restores FTB and retires USB notifications and report");
    settings.atemEnabled = false;
    settings.rolandV8HdEnabled = false;
    controller.applySettings(settings);
    controller.requestShutdown();
    QElapsedTimer shutdown;
    shutdown.start();
    while (!controller.isShutdownComplete() && shutdown.elapsed() < 3000) flush();
    expect(controller.isShutdownComplete(), "worker stops after all adapter cleanup");
    expect(!adapterOnGui.load(), "adapter open executes off the Controller thread");
    expect(!overlappingAdapters.load() && liveAdapters.load() == 0,
           "configuration replacement closes each adapter before the next open");
    if (ok) std::cout << "PASS: switcher stale notification regression\n";
    return ok;
  }
};
}

bool runSwitcherControlRegression(ProgramPlayoutController *program) {
  const bool controllerOk = vtrpon::SwitcherControlTest::run(program);
  const bool vrOk = runRolandVr50HdLanRegression();
  const bool trialOk = runRolandSwitcherTrialRegression();
  return vrOk && trialOk && controllerOk;
}

std::function<void(int)> connectTimingFixture(vtrpon::SwitcherController &controller,
                                             vtrpon::RolandSwitcherModel device, bool usbMidi, int source) {
  return vtrpon::SwitcherControlTest::attach(controller, device, usbMidi, source);
}
int timingFixtureCommands() { return vtrpon::commandSequence.load(); }

bool checkAtemInputFixture(const QString &fixture, bool events) {
  QTemporaryDir directory;
  if (!directory.isValid()) return false;
  qputenv("VTRPON_SWITCHER_ADDON_DIR", directory.path().toUtf8());
  const auto path = directory.filePath("vtr-pon-atem-addon.dll");
  if (!QFile::copy(fixture, path)) return false;
  QLibrary library(path);
  const auto event = reinterpret_cast<int (*)(int, int)>(library.resolve("fixtureEvent"));
  const auto connection = reinterpret_cast<int (*)(const char *, const char *, int, int)>(
      library.resolve("fixtureConnection"));
  if (!event || !connection) return false;
  vtrpon::AtemAddonSwitcher adapter(true);
  adapter.configureInputSync(1);
  QList<int> changes;
  QObject::connect(&adapter, &vtrpon::SwitcherDevice::programInputChanged, &adapter,
                   [&](int value) { changes.append(value); });
  const auto until = [&](auto condition, int limit) {
    QElapsedTimer timer;
    timer.start();
    do {
      QCoreApplication::processEvents();
      if (condition()) return true;
      QThread::msleep(2);
    } while (timer.elapsed() < limit);
    return false;
  };
  if (!adapter.open() || !changes.isEmpty() || !connection("", "", 1, 0)) return false;
  int reads = 0;
  std::thread sdk([&] { reads = event(5, 1); });
  sdk.join();
  if (reads != 1 || !changes.isEmpty()) return false;
  if (!until([&] { return changes.size() == 1; }, events ? 160 : 650) || changes.last() != 5) return false;
  if (!adapter.setProgramInput(3)) return false;
  const int before = event(3, 1);
  if (!until([&] { return event(3, 0) > before; }, events ? 160 : 650) || changes.size() != 1)
    return false;
  event(2, 0);
  if (!until([&] { return changes.size() == 2; }, 900) || changes.last() != 2) return false;
  event(1, 1);
  adapter.close();
  QCoreApplication::processEvents();
  if (changes.size() != 2) return false;
  event(-1, 0);
  if (adapter.open()) return false;
  const int count = event(1, 0);
  vtrpon::AtemAddonSwitcher invalid(true, {"lan", ""});
  // The USB test above issued one input change.
  if (invalid.open() || !connection("", "", 2, 1)) return false;
  constexpr auto ip = "192.168.10.240";
  vtrpon::AtemAddonSwitcher lan(true, {"lan", ip});
  QString reason;
  if (!events) {
    // Legacy USB-only add-ons must not even attempt ConnectTo for LAN.
    return !lan.open(&reason) && !reason.isEmpty() && connection("", "", 2, 1);
  }
  QObject::connect(&lan, &vtrpon::SwitcherDevice::programInputChanged, &lan,
                   [&](int value) { changes.append(value); });
  if (lan.open(&reason) || reason.isEmpty() || !connection("192.168.10.241", ip, 3, 1)) return false;
  if (lan.open() || lan.setProgramInput(2) || lan.setFadeToBlack(true) ||
      !connection(ip, ip, 4, 1) || event(1, 0) != count) return false;
  lan.configureInputSync(1);
  if (!lan.open() || changes.size() != 2 || lan.connectionDetail() != "ATEM fixture") return false;
  if (!lan.setProgramInput(4) || !lan.setFadeToBlack(true) || !connection(ip, ip, 5, 3)) return false;
  event(4, 1);
  if (!until([&] { return event(4, 0) >= count + 2; }, 250) || changes.size() != 2) return false;
  event(2, 1);
  if (!until([&] { return changes.size() == 3; }, 250) || changes.last() != 2) return false;
  // Loss of identity blocks writes even between watchdog polls.
  if (!connection("192.168.10.241", ip, 5, 3) || lan.setFadeToBlack(false) ||
      lan.setProgramInput(3) || !connection(ip, ip, 5, 3)) return false;
  if (!lan.open() || changes.size() != 3 || !connection("", ip, 6, 3)) return false;
  bool disconnected = false;
  QObject::connect(&lan, &vtrpon::SwitcherDevice::connectionOpened, &lan,
                   [&](bool ready, const QString &) { disconnected = !ready; });
  return until([&] { return disconnected; }, 900) && !lan.setProgramInput(3)
      && changes.size() == 3 && connection("", ip, 6, 3);
}
