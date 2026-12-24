#pragma once

#include "switcher_control.h"

#include <QByteArray>
#include <QPointer>
#include <QString>
#include <QTimer>
#include <QDeadlineTimer>
#include <atomic>
#include <deque>
#include <memory>

#ifdef _WIN32
#include <windows.h>
#include <mmsystem.h>
#include <QWinEventNotifier>
#endif

namespace vtrpon {
#ifdef __APPLE__
class MacRolandMidi;
#endif

class RolandV8HdMidiSwitcher final : public SwitcherDevice {
  Q_OBJECT

public:
  explicit RolandV8HdMidiSwitcher(bool receiveProgramInputChanges,
                                  QObject *parent = nullptr);
  RolandV8HdMidiSwitcher(RolandSwitcherModel model, RolandModelSettings settings,
                         bool receiveProgramInputChanges, QObject *parent = nullptr);
  ~RolandV8HdMidiSwitcher() override;

  bool open(QString *errorDetail = nullptr) override;
  bool opensAsynchronously() const override { return true; }
  void close() override;
  bool setProgramInput(int sourceNumber,
                       QString *errorDetail = nullptr) override;
  bool setFadeToBlack(bool enabled, QString *errorDetail = nullptr) override;

private:
  friend class RolandMidiTrialTest;
  std::function<bool(const QByteArray &)> writeForTest_;
  RolandSwitcherModel model_ = RolandSwitcherModel::V8Hd;
  RolandModelSettings settings_;
  QTimer responseTimeout_;
  bool queryPending_ = false;
  InputPacer pacer_;
  QElapsedTimer lastHint_;
  bool hintPending_ = false;
  int requests_ = 0;
  void inputHint(unsigned status, unsigned data1, unsigned data2);
  bool modelReady_ = false;
  bool baselineKnown_ = false;
  void observeInput(int sourceNumber);
  bool sendProgramQuery();
  QByteArray currentQueryAddress() const;
  bool panelModePending_ = false, fadeAssignPending_ = false;
  int v1SdiFadeAssign_ = -1;
  void markMidiReady();
  RolandProgramQuery programQuery_;
  void resetReceiveState();
  int localTarget_ = 0;
  QDeadlineTimer localTargetDeadline_;
  QByteArray midiReceiveBuffer_;
  void receiveMidiBytes(const QByteArray &bytes);
#ifdef _WIN32
  static void CALLBACK midiInCallback(HMIDIIN handle, UINT message,
                                      DWORD_PTR instance, DWORD_PTR param1,
                                      DWORD_PTR param2);
  void handleShortMessage(DWORD message);
  bool prepareInputBuffer(QString *errorDetail);
  bool sendShortMessage(DWORD message, QString *errorDetail);
  bool queueOutput(QByteArray message, DWORD shortMessage, QString *errorDetail);
  void pumpOutput();
  void completeOutput();
  void outputTimedOut();
#endif
  bool sendSysEx(const QByteArray &message, QString *errorDetail);
#ifdef __APPLE__
  bool openMac(QString *error);
  void pollMac();
  void failMac(const QString &error);
  std::unique_ptr<MacRolandMidi> macMidi_;
  QTimer macReceiveTimer_, macReconnectTimer_;
#endif
  void startOutputFadeRamp(bool enabled);
  void sendNextOutputFadeStep();
  QByteArray makeDataSetMessage(quint8 address1, quint8 address2,
                                quint8 address3,
                                const QByteArray &data) const;
  void requestTally();
  void parseDataSetMessage(const QByteArray &message);
  QString midiErrorText(unsigned int result) const;

#ifdef _WIN32
  HMIDIOUT midiOut_ = nullptr;
  HMIDIIN midiIn_ = nullptr;
  MIDIHDR inputHeader_{};
  QByteArray inputBuffer_;
  std::atomic_bool closing_ = false;
  struct OutputMessage { QByteArray bytes; DWORD shortMessage = 0; MIDIHDR header{}; };
  std::deque<std::unique_ptr<OutputMessage>> outputQueue_;
  HANDLE outputEvent_ = nullptr;
  QWinEventNotifier *outputNotifier_ = nullptr;
  QTimer outputTimeout_;
  bool outputPending_ = false;
  bool outputFailed_ = false;
  bool outputCooldown_ = false;
  quint64 outputGeneration_ = 0;
#endif
  bool receiveProgramInputChanges_ = false;
  QTimer tallyPollTimer_;
  QTimer outputFadeTimer_;
  int lastProgramInputNumber_ = 0;
  int outputFadeLevel_ = 0;
  int outputFadeTargetLevel_ = 0;
};

} // namespace vtrpon
