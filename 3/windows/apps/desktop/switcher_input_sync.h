#pragma once
#include <QElapsedTimer>
#include <QTimer>
#include <QVariantMap>

namespace vtrpon {
struct SwitcherFrame {
  quint64 selection = 0, epoch = 0, onAir = 0;
  quint64 revision = 0, rendered = 0, presented = 0;
  bool video = false, remote = false;
};

// All calls on the controller thread. Device workers only publish input states.
class SwitcherPlayout {
public:
  virtual SwitcherFrame switcherFrame() const = 0;
  virtual void switcherOperation(bool taking, bool leaving) = 0;
  virtual void cancelSwitcherTake(bool hideStandby) = 0;
  virtual void holdSwitcherPlayback() = 0;
  virtual void resumeSwitcherPlayback() = 0;
protected:
  ~SwitcherPlayout() = default;
};

struct SwitcherTiming {
  // 0: legacy, 1: adaptive, 2: adaptive with opt-in device subscriptions.
  int mode = 1;
  bool standby = false;
  bool waitForFrame = false;
  int startFrames = 0;
  int switchFrames = 0;
  int rate = 60000; // frames per 1000 seconds
  bool operator==(const SwitcherTiming &) const = default;
  int delayMs(int frames) const { return qRound(frames * 1000000.0 / qMax(1, rate)); }
  QVariantMap toMap() const {
    return {{"mode", mode}, {"standby", standby}, {"waitForFrame", waitForFrame},
            {"start", startFrames}, {"switch", switchFrames}, {"rate", rate}};
  }
  static SwitcherTiming fromMap(const QVariantMap &v) {
    SwitcherTiming result;
    const int mode = v.value("mode", 1).toInt();
    result.mode = mode >= 0 && mode <= 2 ? mode : 0;
    result.standby = v.value("standby").toBool();
    result.waitForFrame = v.value("waitForFrame").toBool();
    result.startFrames = qBound(0, v.value("start").toInt(), 60);
    result.switchFrames = qBound(0, v.value("switch").toInt(), 60);
    const int rate = v.value("rate").toInt();
    if (QList<int>{23976, 24000, 25000, 29970, 30000, 50000, 59940, 60000}.contains(rate))
      result.rate = rate;
    return result;
  }
};

// Measure a whole status transaction, including any assignment lookup. A missed
// tick never creates a backlog. Recover gradually, only after sustained headroom.
class InputPacer {
public:
  void reset() { started_.invalidate(); fast_ = 0; }
  void begin() { started_.start(); }
  int next(int current, int minimum, qint64 elapsed) {
    if (elapsed * 4 >= current * 3) {
      fast_ = 0;
      return qMin(500, qMax(minimum, current * 2));
    }
    if (current < minimum) { fast_ = 0; return minimum; }
    if (elapsed * 2 >= current) fast_ = 0;
    else if (++fast_ >= 12) {
      fast_ = 0;
      return qMax(minimum, current - 25);
    }
    return current;
  }
  qint64 finish(QTimer &timer, int minimum) {
    if (!started_.isValid()) return -1;
    const auto elapsed = started_.elapsed();
    started_.invalidate();
    const int interval = next(timer.interval(), minimum, elapsed);
    if (interval != timer.interval()) timer.setInterval(interval);
    return elapsed;
  }
private:
  QElapsedTimer started_;
  int fast_ = 0;
};
} // namespace vtrpon
