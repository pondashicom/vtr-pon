#include "mac_capture_input.h"

#include <QCoreApplication>
#include <QDebug>
#include <QElapsedTimer>
#include <QThread>
#include <atomic>

namespace {
enum class Scan { InitialFailure, Connected, Failed, Partial, Disconnected };
std::atomic<Scan> scan{Scan::InitialFailure};
const UvcDevice first{"Camera A", "avfoundation:A"};
const UvcDevice second{"Camera B", "avfoundation:B"};

bool waitFor(auto condition) {
  QElapsedTimer timer;
  timer.start();
  while (!condition() && timer.elapsed() < 3500) {
    QCoreApplication::processEvents();
    QThread::msleep(5);
  }
  return condition();
}
} // namespace

// Only the native enumeration call is substituted. Use the real worker,
// UI refresh timer and public device list read by the NDI/DeckLink timer.
QList<UvcDevice> vtrpon::macCameraDevices(QString *error) {
  switch (scan.load()) {
  case Scan::InitialFailure:
    *error = "initial failure";
    return {};
  case Scan::Failed:
    *error = "temporary failure";
    return {};
  case Scan::Partial:
    *error = "partial failure";
    return {first};
  case Scan::Connected:
    return {first, second};
  case Scan::Disconnected:
    return {};
  }
}

int main(int argc, char **argv) {
  QCoreApplication app(argc, argv);
  UvcDeviceMonitor monitor;
  int notifications = 0;
  QObject::connect(&monitor, &UvcDeviceMonitor::devicesChanged, &app,
                   [&] { ++notifications; });
  const auto expect = [&](Scan next, const QString &error,
                          const QList<UvcDevice> &devices) {
    const int previous = notifications;
    scan.store(next);
    if (!waitFor([&] { return notifications > previous; }) ||
        monitor.isAvailable() != error.isEmpty() ||
        monitor.errorDetail() != error || monitor.devices() != devices) {
      qCritical() << "Unexpected scan result" << int(next) << monitor.isAvailable()
                  << monitor.errorDetail() << monitor.devices().size();
      return false;
    }
    // A failed snapshot stays in the worker between polls. Each 50 ms GUI
    // refresh must compare against the retained list without re-notifying.
    QElapsedTimer settle;
    settle.start();
    waitFor([&] { return settle.elapsed() >= 150; });
    if (notifications != previous + 1 || monitor.devices() != devices) {
      qCritical() << "Repeated notification or list change" << int(next);
      return false;
    }
    return true;
  };

  const QList<UvcDevice> connected{first, second};
  const bool ok = expect(Scan::InitialFailure, "initial failure", {}) &&
                  expect(Scan::Connected, {}, connected) &&
                  expect(Scan::Failed, "temporary failure", connected) &&
                  expect(Scan::Partial, "partial failure", connected) &&
                  expect(Scan::Connected, {}, connected) &&
                  expect(Scan::Disconnected, {}, {}) &&
                  expect(Scan::Connected, {}, connected);
  monitor.requestShutdown();
  if (!waitFor([&] { return monitor.shutdownComplete(); }) || !ok) return 1;
  qInfo() << "Camera discovery PASS, notifications:" << notifications;
  return 0;
}
