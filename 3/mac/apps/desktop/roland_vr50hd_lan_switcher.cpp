#include "roland_vr50hd_lan_switcher.h"

#include <QHostAddress>
#include <QRegularExpression>
#include <QScopedValueRollback>
#include <algorithm>
#include <chrono>
#include <utility>

namespace vtrpon {
namespace {
constexpr auto kResponseTimeout = std::chrono::milliseconds(3000);
constexpr auto kInitializationTimeout = std::chrono::milliseconds(12000);
constexpr auto kStartupSettle = std::chrono::milliseconds(150);
constexpr int kInitialQueryAttempts = 3;

// Keep printable addresses as text so SwitcherCheckSession can redact them.
// Control bytes must be visible without inserting terminal control sequences.
QString diagnosticBytes(const QByteArray &bytes) {
  QString result;
  for (unsigned char byte : bytes) {
    if (byte >= 0x20 && byte <= 0x7e) result += QLatin1Char(char(byte));
    else result += QStringLiteral("<%1>").arg(byte, 2, 16, QLatin1Char('0')).toUpper();
  }
  return result;
}
} // namespace

RolandVr50HdLanSwitcher::RolandVr50HdLanSwitcher(
    QString host, int port, bool receiveInputChanges, QObject *parent)
    : SwitcherDevice(parent), host_(host.trimmed()),
      port_(static_cast<quint16>(port)), validPort_(port > 0 && port <= 65535),
      receiveInputChanges_(receiveInputChanges), socket_(new QTcpSocket(this)),
      deadline_(new QTimer(this)), pollTimer_(new QTimer(this)),
      reconnectTimer_(new QTimer(this)), startupTimer_(new QTimer(this)) {
  socket_->setReadBufferSize(4096);
  deadline_->setSingleShot(true);
  deadline_->setTimerType(Qt::PreciseTimer);
  deadline_->setInterval(kResponseTimeout);
  startupTimer_->setSingleShot(true);
  startupTimer_->setInterval(kStartupSettle);
  reconnectTimer_->setSingleShot(true);
  reconnectTimer_->setInterval(3000);
  pollTimer_->setInterval(receiveInputChanges_ ? 250 : 2000);
  connect(socket_, &QTcpSocket::connected, this, [this] {
    connecting_ = false;
    initializationDeadline_.setRemainingTime(kInitializationTimeout);
    emit diagnosticEvent(QStringLiteral("TCP_CONNECTED"),
                         QStringLiteral("TCP connected; waiting for initial Telnet options."));
    deadline_->start(kInitializationTimeout);
    startupTimer_->start();
  });
  connect(startupTimer_, &QTimer::timeout, this, &RolandVr50HdLanSwitcher::beginHandshake);
  connect(socket_, &QTcpSocket::bytesWritten, this, [this](qint64 count) {
    if (!active_ || reconnectTimer_->isActive()) return;
    writtenBytes_ += count;
    if (!ready_ && writtenDiagnosticCount_++ < 8)
      emit diagnosticEvent(QStringLiteral("TX_WRITTEN"),
                           QStringLiteral("TCP wrote %1 bytes; session total=%2.").arg(count).arg(writtenBytes_));
  });
  connect(socket_, &QTcpSocket::readyRead, this, &RolandVr50HdLanSwitcher::receive);
  connect(socket_, &QTcpSocket::errorOccurred, this, [this] {
    fail(QStringLiteral("VR-50HD MK II LAN: %1").arg(socket_->errorString()));
  });
  connect(socket_, &QTcpSocket::disconnected, this, [this] {
    fail(QStringLiteral("VR-50HD MK II LAN disconnected."));
  });
  connect(deadline_, &QTimer::timeout, this, [this] {
    if (pending_.body == "CPG:1;") subscriptionFailed_ = true;
    if (initialQueryPending() && pending_.reply == Reply::Version && queryAttempts_ < kInitialQueryAttempts &&
        !initializationDeadline_.hasExpired()) {
      ++queryAttempts_;
      // Duplicate VER replies are distinguishable from baseline QPG replies.
      // Never retry QPG here: two delayed, different baseline replies could
      // otherwise be mistaken for an external input change after readiness.
      // Keep this TCP session for VER recovery; never retry a PGM/FDE setter.
      lineEnding_ = true;
      recordInitialReceive();
      emit diagnosticEvent(QStringLiteral("QUERY_RETRY"),
          QStringLiteral("Retry %1/%2 on the same TCP connection: %3 (STX, CRLF).")
              .arg(queryAttempts_).arg(kInitialQueryAttempts).arg(QString::fromLatin1(pending_.body)));
      writePending();
      return;
    }
    fail(connecting_ ? QStringLiteral("VR-50HD MK II LAN TCP connection timed out.") :
        pending_.reply == Reply::None ? QStringLiteral("VR-50HD MK II LAN initialization timed out before VER;.") :
        QStringLiteral("VR-50HD MK II LAN response timed out (%1).")
            .arg(QString::fromLatin1(pending_.body)));
  });
  connect(reconnectTimer_, &QTimer::timeout, this,
          &RolandVr50HdLanSwitcher::connectSocket);
  connect(pollTimer_, &QTimer::timeout, this, &RolandVr50HdLanSwitcher::poll);
}

RolandVr50HdLanSwitcher::~RolandVr50HdLanSwitcher() { close(); }

bool RolandVr50HdLanSwitcher::open(QString *errorDetail) {
  close();
  subscriptionFailed_ = false;
  const QHostAddress address(host_);
  if (!validPort_ || address.protocol() != QAbstractSocket::IPv4Protocol ||
      address.isNull() || address.isMulticast() ||
      address == QHostAddress(QHostAddress::AnyIPv4) ||
      address == QHostAddress(QHostAddress::Broadcast)) {
    if (errorDetail)
      *errorDetail = QStringLiteral("Enter the VR-50HD MK II IPv4 address and TCP port (default 8023).");
    return false;
  }
  active_ = true;
  connectSocket();
  return true;
}

void RolandVr50HdLanSwitcher::close() {
  if (active_) {
    recordInitialReceive();
    if (!ready_) emit diagnosticEvent(QStringLiteral("TRANSPORT"), transportSummary());
  }
  active_ = false;
  ready_ = false;
  connecting_ = false; localTarget_ = -1;
  deadline_->stop();
  pollTimer_->stop();
  reconnectTimer_->stop();
  startupTimer_->stop();
  socket_->abort();
  commands_.clear();
  pending_ = {};
  frame_.clear();
  inFrame_ = false;
  telnetState_ = 0;
  localSga_ = remoteSga_ = false;
  lastInput_ = -1;
}

void RolandVr50HdLanSwitcher::connectSocket() {
  if (!active_) return;
  reconnectTimer_->stop();
  lineEnding_ = false;
  localSga_ = remoteSga_ = false;
  queryAttempts_ = 0;
  receivedBytes_ = writtenBytes_ = 0;
  negotiationCount_ = acknowledgementCount_ = unknownFrameCount_ = 0;
  initialReceive_.clear();
  recordedReceiveBytes_ = 0;
  writtenDiagnosticCount_ = 0;
  connecting_ = true;
  deadline_->start(kResponseTimeout);
  socket_->connectToHost(QHostAddress(host_), port_);
}

void RolandVr50HdLanSwitcher::beginHandshake() {
  if (!active_ || reconnectTimer_->isActive() || ready_ ||
      pending_.reply != Reply::None || socket_->state() != QAbstractSocket::ConnectedState) return;
  // Do not insert a command into the middle of a split IAC negotiation. The
  // initialization deadline remains armed even if the peer never completes it.
  if (telnetState_ != 0) {
    startupTimer_->start();
    return;
  }
  enqueue({QByteArrayLiteral("VER;"), Reply::Version});
}

bool RolandVr50HdLanSwitcher::initialQueryPending() const {
  return !ready_ && !connecting_ &&
         (pending_.reply == Reply::Version || pending_.reply == Reply::Status);
}

void RolandVr50HdLanSwitcher::recordInitialReceive() {
  if (initialReceive_.isEmpty() || initialReceive_.size() == recordedReceiveBytes_) return;
  // Assemble the bounded startup sample before redaction. TCP packet boundaries
  // and event length limits must not split an address into unredactable pieces.
  const QString sample = diagnosticSample(initialReceive_, 4096);
  recordedReceiveBytes_ = initialReceive_.size();
  for (qsizetype offset = 0; offset < sample.size(); offset += 384)
    emit diagnosticEvent(QStringLiteral("RX_RAW"), sample.mid(offset, 384));
}

QString RolandVr50HdLanSwitcher::diagnosticSample(const QByteArray &bytes, qsizetype limit) const {
  QString sample = diagnosticBytes(bytes);
  sample.replace(host_, QStringLiteral("[address omitted]"));
  static const QRegularExpression ipv4(QStringLiteral("(?:[0-9]{1,3}\\.){3}[0-9]{1,3}"));
  sample.replace(ipv4, QStringLiteral("[address omitted]"));
  sample.truncate(limit);
  static const QRegularExpression tail(QStringLiteral("[0-9.]+$"));
  sample.replace(tail, QStringLiteral("[number fragment omitted]"));
  return sample;
}

QString RolandVr50HdLanSwitcher::transportSummary() const {
  return QStringLiteral("TCP session: txWritten=%1 rx=%2 telnetOptions=%3 telnetState=%4 "
                        "frameOpen=%5 partial=%6 ack=%7 unknown=%8 attempts=%9 framing=%10 "
                        "localSga=%11 remoteSga=%12.")
      .arg(writtenBytes_).arg(receivedBytes_).arg(negotiationCount_).arg(telnetState_)
      .arg(inFrame_ ? 1 : 0).arg(diagnosticSample(frame_, 96))
      .arg(acknowledgementCount_).arg(unknownFrameCount_).arg(queryAttempts_)
      .arg(lineEnding_ ? QStringLiteral("STX+CRLF") : QStringLiteral("STX"))
      .arg(localSga_ ? 1 : 0).arg(remoteSga_ ? 1 : 0);
}

void RolandVr50HdLanSwitcher::fail(const QString &detail) {
  if (!active_ || reconnectTimer_->isActive()) return;
  // Start before abort(), which can synchronously emit disconnected().
  reconnectTimer_->start();
  recordInitialReceive();
  emit diagnosticEvent(QStringLiteral("TRANSPORT"), transportSummary());
  ready_ = false;
  connecting_ = false; localTarget_ = -1;
  deadline_->stop();
  pollTimer_->stop();
  startupTimer_->stop();
  commands_.clear(); // Never replay old ON AIR/FTB operations after reconnect.
  pending_ = {};
  frame_.clear();
  inFrame_ = false;
  telnetState_ = 0;
  localSga_ = remoteSga_ = false;
  lastInput_ = -1;
  socket_->abort();
  emit connectionOpened(false, detail);
  emit errorOccurred(detail);
}

QString RolandVr50HdLanSwitcher::connectionDetail() const {
  return QStringLiteral("VR-50HD MK II LAN %1:%2").arg(host_).arg(port_);
}

bool RolandVr50HdLanSwitcher::setProgramInput(int sourceNumber, QString *errorDetail) {
  if (sourceNumber < 1 || sourceNumber > 4 || !ready_) {
    if (errorDetail)
      *errorDetail = QStringLiteral("VR-50HD MK II requires a ready LAN connection and INPUT 1-4.");
    return false;
  }
  return enqueue({QByteArrayLiteral("PGM:") + QByteArray::number(sourceNumber - 1) + ';',
                  Reply::Ack, sourceNumber - 1}, errorDetail);
}

bool RolandVr50HdLanSwitcher::setFadeToBlack(bool enabled, QString *errorDetail) {
  if (!ready_) {
    if (errorDetail) *errorDetail = QStringLiteral("VR-50HD MK II LAN is not ready.");
    return false;
  }
  // The device's Output Fade Color must be Black (no documented color command).
  return enqueue({enabled ? QByteArrayLiteral("FDE:1;") : QByteArrayLiteral("FDE:0;"),
                  Reply::Ack}, errorDetail);
}

bool RolandVr50HdLanSwitcher::enqueue(Command command, QString *errorDetail) {
  if (commands_.size() >= 32) {
    const QString detail = QStringLiteral("VR-50HD MK II LAN command queue is full.");
    if (errorDetail) *errorDetail = detail;
    fail(detail);
    return false;
  }
  commands_.enqueue(std::move(command));
  // A query must not claim replies already present in the current read. In
  // particular, status notifications following VER are not a fresh baseline.
  QMetaObject::invokeMethod(this, &RolandVr50HdLanSwitcher::sendNext, Qt::QueuedConnection);
  return true;
}

void RolandVr50HdLanSwitcher::sendNext() {
  if (!active_ || pending_.reply != Reply::None || commands_.isEmpty() ||
      socket_->state() != QAbstractSocket::ConnectedState) return;
  pending_ = commands_.dequeue();
  ++commandSequence_; // A retry of this same command keeps its original sequence.
  if (initialQueryPending() && pending_.reply == Reply::Version) queryAttempts_ = 1;
  writePending();
}

void RolandVr50HdLanSwitcher::writePending() {
  const QByteArray bytes = QByteArray(1, '\x02') + pending_.body +
                           (lineEnding_ ? QByteArrayLiteral("\r\n") : QByteArray());
  if (socket_->write(bytes) != bytes.size()) {
    fail(QStringLiteral("Could not send VR-50HD MK II LAN command."));
    return;
  }
  emit diagnosticEvent(QStringLiteral("TX"), diagnosticBytes(bytes));
  const auto remaining = initialQueryPending()
      ? std::chrono::duration_cast<std::chrono::milliseconds>(initializationDeadline_.remainingTimeAsDuration())
      : kResponseTimeout;
  deadline_->start(std::clamp(remaining, std::chrono::milliseconds(1), kResponseTimeout));
}

void RolandVr50HdLanSwitcher::completeCommand() {
  deadline_->stop();
  pending_ = {};
  // Defer until all bytes in this read are parsed; a duplicate ACK in the same
  // packet must not acknowledge a command that has not been sent yet.
  QMetaObject::invokeMethod(this, &RolandVr50HdLanSwitcher::sendNext, Qt::QueuedConnection);
}

void RolandVr50HdLanSwitcher::poll() {
  if (!ready_ || pending_.reply != Reply::None || !commands_.isEmpty()) return;
  if (receiveInputChanges_ && inputSync()) pacer_.begin();
  enqueue({QByteArrayLiteral("QPG;"), Reply::Status});
}

void RolandVr50HdLanSwitcher::receive() {
  // All input states already delivered with the first baseline belong to
  // initialization. Do not turn a second frame in that batch into an ON AIR
  // take merely because the first frame set ready_. Subsequent reads can
  // report genuine external changes normally.
  const QScopedValueRollback<bool> baselineBatch(initialStateBatch_, initialStateBatch_ || !ready_);
  const QByteArray bytes = socket_->readAll();
  receivedBytes_ += bytes.size();
  if (!ready_ && initialReceive_.size() < 512)
    initialReceive_ += bytes.left(512 - initialReceive_.size());
  for (unsigned char byte : bytes) {
    if (!active_ || reconnectTimer_->isActive()) break;
    // Keep option/subnegotiation bytes separate from Roland frames, including
    // when TCP splits them or inserts them in the middle of an application frame.
    if (telnetState_ == 1) {
      if (byte == 0xff) { telnetState_ = 0; consumeByte(byte); }
      else if (byte >= 0xfb && byte <= 0xfe) { telnetVerb_ = byte; telnetState_ = 2; }
      else if (byte == 0xfa) telnetState_ = 3;
      else telnetState_ = 0;
    } else if (telnetState_ == 2) {
      telnetState_ = 0;
      handleTelnetOption(telnetVerb_, byte);
    } else if (telnetState_ == 3) {
      if (byte == 0xff) telnetState_ = 4;
    } else if (telnetState_ == 4) {
      telnetState_ = byte == 0xf0 ? 0 : 3;
    } else if (byte == 0xff) telnetState_ = 1;
    else consumeByte(byte);
  }
}

void RolandVr50HdLanSwitcher::handleTelnetOption(unsigned char verb, unsigned char option) {
  // RFC 858: SUPPRESS-GO-AHEAD is negotiated independently in each direction.
  // Never initiate options or accept ECHO/terminal-specific features. RFC 854
  // requires duplicate requests for an already enabled mode to be left alone.
  const bool sga = option == 3;
  bool &enabled = verb == 0xfb || verb == 0xfc ? remoteSga_ : localSga_;
  unsigned char reply = 0;
  if (verb == 0xfb || verb == 0xfd) {
    if (!sga) reply = verb == 0xfb ? 0xfe : 0xfc;
    else if (!enabled) {
      enabled = true;
      reply = verb == 0xfb ? 0xfd : 0xfb;
    }
  } else if (sga && enabled) {
    enabled = false;
    reply = verb == 0xfc ? 0xfe : 0xfc;
  }
  QByteArray response;
  if (reply) {
    response.append(char(0xff));
    response.append(char(reply));
    response.append(char(option));
  }
  ++negotiationCount_;
  if (negotiationCount_ <= 8)
    emit diagnosticEvent(QStringLiteral("TELNET"),
        QStringLiteral("Received option %1/%2; reply=%3.")
            .arg(verb).arg(option).arg(response.isEmpty() ? QStringLiteral("none") : diagnosticBytes(response)));
  if (!response.isEmpty() && socket_->write(response) != response.size())
    fail(QStringLiteral("Could not send VR-50HD MK II Telnet response."));
}

void RolandVr50HdLanSwitcher::consumeByte(unsigned char byte) {
  if (byte == 0x02) {
    frame_.clear();
    inFrame_ = true;
    frameSequence_ = commandSequence_;
    frameFromInitialization_ = initialStateBatch_ || !ready_;
  } else if (byte == 0x06 && !inFrame_) {
    ++acknowledgementCount_;
    if (pending_.reply == Reply::Ack) {
      emit diagnosticEvent(QStringLiteral("RX"), QStringLiteral("ACK"));
      // A local input command must not be echoed back as another ON AIR take.
      if (pending_.programIndex >= 0) {
        lastInput_ = localTarget_ = pending_.programIndex;
        localTargetDeadline_.setRemainingTime(5000);
      }
      completeCommand();
    }
  } else if (inFrame_) {
    if (byte == ';') {
      inFrame_ = false;
      const QByteArray frame = std::exchange(frame_, {});
      handleFrame(frame, frameSequence_, frameFromInitialization_);
    } else if (frame_.size() >= 1024) {
      fail(QStringLiteral("VR-50HD MK II LAN response exceeded the frame limit."));
    } else frame_.append(char(byte));
  }
}

void RolandVr50HdLanSwitcher::handleFrame(const QByteArray &frame, quint64 sequence, bool fromInitialization) {
  if ((!ready_ && sequence != commandSequence_ &&
       ((pending_.reply == Reply::Version && frame.startsWith("VER:")) ||
        (pending_.reply == Reply::Status && frame.startsWith("QPG:")))) ||
      (ready_ && fromInitialization && frame.startsWith("QPG:"))) {
    // Origin belongs to STX, not to the read that later completes the frame.
    // Ignore the value too: updating lastInput_ here would make a subsequent
    // fresh poll of the unchanged input look like an external switch.
    ++unknownFrameCount_;
    if (unknownFrameCount_ <= 4)
      emit diagnosticEvent(QStringLiteral("RX_IGNORED"),
          QStringLiteral("Earlier initialization frame: %1").arg(diagnosticSample(frame, 96)));
    return;
  }
  if (frame.startsWith("ERR:") && pending_.body == "CPG:1;") {
    subscriptionFailed_ = true;
    completeCommand();
    emit diagnosticEvent("SYNC", QStringLiteral("CPG rejected, polling"));
    return;
  }
  if (frame.startsWith("ERR:")) {
    fail(QStringLiteral("VR-50HD MK II rejected %1: ERR:%2")
             .arg(QString::fromLatin1(pending_.body),
                  QString::fromLatin1(frame.mid(4))));
    return;
  }
  if (pending_.reply == Reply::Version && frame.startsWith("VER:")) {
    if (frame.mid(4).split(',').value(0).trimmed() != "VR-50HDMK2") {
      fail(QStringLiteral("The LAN device did not identify itself as VR-50HDMK2."));
      return;
    }
    const auto comma = frame.indexOf(',');
    const QByteArray version = comma >= 0 ? frame.mid(comma + 1).trimmed() : QByteArray();
    if (version.isEmpty() || std::any_of(version.cbegin(), version.cend(), [](unsigned char byte) {
          return byte < 0x20 || byte > 0x7e;
        })) {
      fail(QStringLiteral("Invalid VR-50HD MK II version response."));
      return;
    }
    emit diagnosticEvent(QStringLiteral("VERSION"), QString::fromLatin1(frame.left(100)));
    completeCommand();
    enqueue({QByteArrayLiteral("QPG;"), Reply::Status});
    return;
  }
  // Some firmware labels an unsolicited selection PGM rather than QPG.
  // Use it as a wake-up only, never to complete an outstanding status read.
  if (ready_ && inputSync() == 2 && receiveInputChanges_ && frame.startsWith("PGM:")) {
    emit diagnosticEvent("HINT", QStringLiteral("CPG activity, verifying QPG"));
    poll();
    return;
  }
  if (!frame.startsWith("QPG:")) {
    ++unknownFrameCount_;
    if (!ready_ && unknownFrameCount_ <= 4)
      emit diagnosticEvent(QStringLiteral("RX_IGNORED"), diagnosticSample(frame, 96));
    return;
  }
  const QByteArray value = frame.mid(4).trimmed();
  if (value.size() != 1 || value[0] < '0' || value[0] > '4') {
    fail(QStringLiteral("Invalid VR-50HD MK II input status."));
    return;
  }
  const bool statusReply = pending_.reply == Reply::Status && sequence == commandSequence_;
  if (!statusReply && !ready_) return;
  emit diagnosticEvent(QStringLiteral("RX"), QString::fromLatin1(frame));
  const int input = value[0] - '0';
  if (localTarget_ >= 0) {
    if (input == localTarget_) { localTarget_ = -1; emit programInputBaseline(input + 1); }
    else if (localTargetDeadline_.hasExpired()) {
      localTarget_ = -1;
      emit diagnosticEvent(QStringLiteral("OBSERVATION"), QStringLiteral("Requested input was not observed before another source became active."));
    }
    if (localTarget_ >= 0 || input == lastInput_) {
      if (statusReply) completeCommand();
      return;
    }
  }
  const auto elapsed = pacer_.finish(*pollTimer_, 75);
  if (elapsed >= 0 && input != lastInput_)
    emit diagnosticEvent("TIMING", QStringLiteral("QPG %1 ms, interval %2 ms")
                            .arg(elapsed).arg(pollTimer_->interval()));
  const int previous = lastInput_;
  lastInput_ = input; // STILL is a valid observed state, never a selectable PC input.
  if (statusReply) completeCommand();
  if (!ready_) {
    ready_ = true;
    recordInitialReceive();
    emit diagnosticEvent(QStringLiteral("TRANSPORT"), transportSummary());
    emit programInputBaseline(input + 1);
    pacer_.reset();
    if (receiveInputChanges_ && inputSync()) {
      pollTimer_->setInterval(100);
      if (inputSync() == 2 && !subscriptionFailed_) enqueue({"CPG:1;", Reply::Ack});
    }
    pollTimer_->start();
    emit connectionOpened(true, connectionDetail());
  } else if (!initialStateBatch_ && receiveInputChanges_ && previous >= 0 && previous != input &&
             !(pending_.reply == Reply::Ack && pending_.programIndex == input)) {
    emit programInputChanged(input + 1);
  }
}

} // namespace vtrpon
