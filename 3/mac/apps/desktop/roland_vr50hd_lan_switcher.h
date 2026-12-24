#pragma once

#include "switcher_control.h"

#include <QQueue>
#include <QDeadlineTimer>
#include <QTcpSocket>
#include <QTimer>

namespace vtrpon {

// VR-50HD MK II Reference Manual v2, pp. 60-62. One command in flight;
// setters wait for ACK, queries wait for their documented response.
class RolandVr50HdLanSwitcher final : public SwitcherDevice {
public:
  RolandVr50HdLanSwitcher(QString host, int port, bool receiveInputChanges,
                         QObject *parent = nullptr);
  ~RolandVr50HdLanSwitcher() override;
  bool open(QString *errorDetail = nullptr) override;
  bool opensAsynchronously() const override { return true; }
  void close() override;
  bool setProgramInput(int sourceNumber, QString *errorDetail = nullptr) override;
  bool setFadeToBlack(bool enabled, QString *errorDetail = nullptr) override;
  QString connectionDetail() const override;

private:
  enum class Reply { None, Version, Status, Ack };
  struct Command {
    QByteArray body;
    Reply reply = Reply::None;
    int programIndex = -1;
  };
  void connectSocket();
  void beginHandshake();
  void fail(const QString &detail);
  bool enqueue(Command command, QString *errorDetail = nullptr);
  void sendNext();
  void writePending();
  bool initialQueryPending() const;
  void recordInitialReceive();
  QString diagnosticSample(const QByteArray &bytes, qsizetype limit) const;
  QString transportSummary() const;
  void receive();
  void handleTelnetOption(unsigned char verb, unsigned char option);
  void consumeByte(unsigned char byte);
  void handleFrame(const QByteArray &frame, quint64 sequence, bool fromInitialization);
  void completeCommand();
  void poll();

  QString host_;
  quint16 port_;
  bool validPort_;
  bool receiveInputChanges_;
  QTcpSocket *socket_;
  QTimer *deadline_;
  QTimer *pollTimer_;
  QTimer *reconnectTimer_;
  QTimer *startupTimer_;
  QQueue<Command> commands_;
  Command pending_;
  QByteArray frame_;
  bool inFrame_ = false;
  quint64 commandSequence_ = 0;
  quint64 frameSequence_ = 0;
  bool frameFromInitialization_ = false;
  // SGA is the only supported option; state is independent for each direction.
  int telnetState_ = 0;
  unsigned char telnetVerb_ = 0;
  bool localSga_ = false;
  bool remoteSga_ = false;
  bool active_ = false;
  InputPacer pacer_;
  bool subscriptionFailed_ = false;
  bool ready_ = false;
  bool initialStateBatch_ = false;
  bool connecting_ = false;
  bool lineEnding_ = false;
  int queryAttempts_ = 0;
  QDeadlineTimer initializationDeadline_;
  qint64 receivedBytes_ = 0;
  qint64 writtenBytes_ = 0;
  int negotiationCount_ = 0;
  int acknowledgementCount_ = 0;
  int unknownFrameCount_ = 0;
  QByteArray initialReceive_;
  qsizetype recordedReceiveBytes_ = 0;
  int writtenDiagnosticCount_ = 0;
  int lastInput_ = -1;
  int localTarget_ = -1;
  QDeadlineTimer localTargetDeadline_;
};

} // namespace vtrpon
