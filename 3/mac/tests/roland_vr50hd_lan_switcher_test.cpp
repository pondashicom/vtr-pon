#include "roland_vr50hd_lan_switcher.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QPointer>
#include <QTcpServer>
#include <QThread>
#include <functional>
#include <iostream>

namespace {
bool runVr50HandshakeOrderingRegression() {
  bool ok = true;
  const auto check = [&](bool value, const char *message) {
    if (!value) std::cerr << "FAIL: VR-50HD handshake ordering: " << message << '\n';
    ok &= value;
    return value;
  };
  const auto waitFor = [](const std::function<bool()> &condition, int limit) {
    QElapsedTimer elapsed;
    elapsed.start();
    while (!condition() && elapsed.elapsed() < limit) {
      QCoreApplication::processEvents();
      QThread::msleep(1);
    }
    return condition();
  };
  const auto frame = [](const QByteArray &body) { return QByteArray(1, '\x02') + body + ';'; };
  const auto settle = [&] {
    QElapsedTimer elapsed;
    elapsed.start();
    waitFor([&] { return elapsed.elapsed() >= 60; }, 100);
  };
  enum class Mode { Coalesced, SplitBeforeQuery, SplitBaseline, EarlyVersion, Sga };
  for (const auto mode : {Mode::Coalesced, Mode::SplitBeforeQuery, Mode::SplitBaseline, Mode::EarlyVersion, Mode::Sga}) {
    const bool sga = mode == Mode::Sga;
    QTcpServer server;
    if (!check(server.listen(QHostAddress::LocalHost), "ordering server listens")) return false;
    QPointer<QTcpSocket> peer;
    QByteArray incoming, allReceived;
    int versions = 0, statuses = 0, setters = 0;
    bool ready = false;
    QList<int> notifications;
    QList<int> expectedNotifications;
    QObject::connect(&server, &QTcpServer::newConnection, &server, [&] {
      auto *client = server.nextPendingConnection();
      peer = client;
      incoming.clear();
      allReceived.clear();
      QObject::connect(client, &QTcpSocket::disconnected, client, &QObject::deleteLater);
      if (mode == Mode::EarlyVersion) client->write(QByteArray(1, '\x02') + "VER:VR-50HDMK2,2.03");
      if (sga) {
        // SGA is directional. Request it in both directions, across TCP reads;
        // ECHO and TERMINAL-TYPE remain unsupported.
        client->write(QByteArray::fromHex("fffb"));
        QTimer::singleShot(25, client, [client] {
          client->write(QByteArray::fromHex("03fffd03fffb01fffd18"));
        });
      }
      QObject::connect(client, &QTcpSocket::readyRead, &server, [&, client] {
        const auto bytes = client->readAll();
        incoming += bytes;
        allReceived += bytes;
        while (incoming.contains(';')) {
          const auto end = incoming.indexOf(';');
          QByteArray command = incoming.left(end + 1);
          incoming.remove(0, end + 1);
          const auto start = command.indexOf('\x02');
          if (start < 0) continue;
          command = command.mid(start + 1);
          if (command == "VER;") {
            ++versions;
            if (mode == Mode::EarlyVersion) { client->write(";"); continue; }
            if (sga && (!allReceived.contains(QByteArray::fromHex("fffd03")) ||
                        !allReceived.contains(QByteArray::fromHex("fffb03")))) continue;
            auto reply = sga
                ? QByteArray(1, '\x02') + "VER:VR-" + QByteArray::fromHex("fffa18") +
                    frame("VER:OTHER,1.0") + frame("QPG:0") + QByteArray::fromHex("fffffff0") + "50HDMK2,2.03;"
                : frame("VER:VR-50HDMK2,2.03");
            if (mode == Mode::Coalesced) reply += frame("QPG:0") + frame("QPG:1") + QByteArray(1, '\x06');
            if (mode == Mode::SplitBeforeQuery) reply += QByteArray(1, '\x02') + "QPG:0";
            client->write(reply);
          } else if (command == "QPG;") {
            ++statuses;
            if (sga) client->write(frame("QPG:2"));
            // Otherwise hold the actual query response. The old status frames
            // bundled with VER must not complete this new transaction.
          } else if (command.startsWith("PGM:") || command.startsWith("FDE:")) ++setters;
        }
      });
    });
    vtrpon::RolandVr50HdLanSwitcher device("127.0.0.1", server.serverPort(), true);
    QObject::connect(&device, &vtrpon::SwitcherDevice::connectionOpened, &server,
                     [&](bool value, const QString &) { ready = value; });
    QObject::connect(&device, &vtrpon::SwitcherDevice::programInputChanged, &server,
                     [&](int value) { notifications.append(value); });
    device.open();
    if (mode == Mode::EarlyVersion && check(waitFor([&] { return versions == 1; }, 1500), "version query sent")) {
      settle();
      check(!ready && statuses == 0, "a version frame begun before the query cannot identify the device");
      peer->write(frame("VER:VR-50HDMK2,2.03"));
    }
    if (sga) {
      check(waitFor([&] { return ready; }, 1800), "SGA agreement permits the first version query");
      check(versions == 1, "SGA does not require a query timeout or retry");
      check(allReceived.contains(QByteArray::fromHex("fffe01")) &&
            allReceived.contains(QByteArray::fromHex("fffc18")), "unsupported options are still refused");
      if (ready) {
        peer->write(QByteArray::fromHex("fffb03fffd03"));
        QElapsedTimer duplicates;
        duplicates.start();
        waitFor([&] { return duplicates.elapsed() >= 60; }, 100);
        check(allReceived.count(QByteArray::fromHex("fffd03")) == 1 &&
              allReceived.count(QByteArray::fromHex("fffb03")) == 1, "duplicate SGA requests do not create negotiation loops");
        peer->write(QByteArray::fromHex("fffc03fffe03"));
        check(waitFor([&] { return allReceived.contains(QByteArray::fromHex("fffe03")) &&
                                  allReceived.contains(QByteArray::fromHex("fffc03")); }, 500),
              "SGA can be disabled independently in both directions");
        peer->write(QByteArray::fromHex("fffc03fffe03fffb03fffd03"));
        check(waitFor([&] { return allReceived.count(QByteArray::fromHex("fffd03")) == 2 &&
                                  allReceived.count(QByteArray::fromHex("fffb03")) == 2; }, 500),
              "SGA can be enabled again without acknowledging repeated disable messages");
        check(allReceived.count(QByteArray::fromHex("fffe03")) == 1 &&
              allReceived.count(QByteArray::fromHex("fffc03")) == 1, "repeated disable messages are not reflected");
        device.close();
        ready = false;
        device.open();
        check(waitFor([&] { return ready; }, 1800), "reopening clears SGA state before the next negotiation");
        check(allReceived.count(QByteArray::fromHex("fffd03")) == 1 &&
              allReceived.count(QByteArray::fromHex("fffb03")) == 1, "a new TCP connection negotiates SGA again");
      }
    } else if (check(waitFor([&] { return statuses == 1; }, 1500), "baseline query sent after version")) {
      settle();
      check(!ready && notifications.isEmpty(), "pre-query status backlog cannot establish readiness or trigger ON AIR");
      if (mode == Mode::SplitBeforeQuery) {
        peer->write(";");
        settle();
        check(!ready && notifications.isEmpty(), "a frame begun before the query cannot complete it in a later read");
      }
      peer->write(frame("QPG:2") + (mode == Mode::SplitBaseline
          ? QByteArray(1, '\x02') + "QPG:1" : frame("QPG:1")));
      check(waitFor([&] { return ready; }, 500), "fresh baseline response establishes readiness");
      check(notifications.isEmpty(), "the complete initial status batch establishes a baseline without taking ON AIR");
      if (mode == Mode::SplitBaseline) {
        peer->write(";");
        settle();
        check(notifications.isEmpty(), "an initial frame completed in a later read cannot take ON AIR");
      }
      peer->write(frame("QPG:2"));
      settle();
      check(notifications.isEmpty(), "discarded initial frames cannot manufacture a later input change");
      peer->write(frame("QPG:3"));
      expectedNotifications = {4};
      check(waitFor([&] { return notifications == expectedNotifications; }, 500),
            "later external input changes remain observable after baseline initialization");
    }
    check(notifications == expectedNotifications && setters == 0,
          "handshake never switches input, fades or takes ON AIR");
    device.close();
  }
  for (const auto &invalid : {QByteArrayLiteral("VER:VR-50HDMK2"), QByteArrayLiteral("VER:VR-50HDMK2,"),
                              QByteArrayLiteral("VER:VR-50HDMK2,2.03") + char(6)}) {
    QTcpServer server;
    if (!check(server.listen(QHostAddress::LocalHost), "invalid version server listens")) return false;
    QByteArray incoming;
    bool ready = false, failed = false;
    int statuses = 0;
    QObject::connect(&server, &QTcpServer::newConnection, &server, [&] {
      auto *client = server.nextPendingConnection();
      QObject::connect(client, &QTcpSocket::disconnected, client, &QObject::deleteLater);
      QObject::connect(client, &QTcpSocket::readyRead, &server, [&, client] {
        incoming += client->readAll();
        if (incoming.contains("VER;")) { incoming.clear(); client->write(frame(invalid)); }
        else if (incoming.contains("QPG;")) { ++statuses; incoming.clear(); client->write(frame("QPG:0")); }
      });
    });
    vtrpon::RolandVr50HdLanSwitcher device("127.0.0.1", server.serverPort(), true);
    QObject::connect(&device, &vtrpon::SwitcherDevice::connectionOpened, &server,
                     [&](bool value, const QString &) { ready = value; });
    QObject::connect(&device, &vtrpon::SwitcherDevice::errorOccurred, &server,
                     [&](const QString &) { failed = true; });
    device.open();
    check(waitFor([&] { return failed || ready; }, 1500) && failed && !ready && statuses == 0,
          "missing, empty or non-ASCII version information cannot establish readiness");
    device.close();
  }
  if (ok) std::cout << "PASS: VR-50HD MK II handshake transaction boundaries and SGA\n";
  return ok;
}

bool runVr50StartupRecoveryRegression() {
  bool ok = true;
  const auto check = [&](bool value, const char *message) {
    if (!value) std::cerr << "FAIL: VR-50HD startup: " << message << '\n';
    ok &= value;
    return value;
  };
  const auto waitFor = [](const std::function<bool()> &condition, int limit) {
    QElapsedTimer elapsed;
    elapsed.start();
    while (!condition() && elapsed.elapsed() < limit) {
      QCoreApplication::processEvents();
      QThread::msleep(1);
    }
    return condition();
  };
  const auto frame = [](const QByteArray &body) { return QByteArray(1, '\x02') + body + ';'; };
  enum class Mode { LineBuffered, TelnetGate, LateTelnetGate, LateSplitVersion, RetryStatus, Silent };
  for (const auto mode : {Mode::LineBuffered, Mode::TelnetGate, Mode::LateTelnetGate, Mode::LateSplitVersion,
                          Mode::RetryStatus, Mode::Silent}) {
    QTcpServer server;
    if (!check(server.listen(QHostAddress::LocalHost), "startup server listens")) return false;
    QPointer<QTcpSocket> peer;
    QByteArray incoming, parseBuffer;
    int connections = 0, versions = 0, statuses = 0, inputs = 0, fades = 0, failures = 0;
    bool negotiated = mode != Mode::TelnetGate && mode != Mode::LateTelnetGate;
    bool ready = false, holdInputAck = false;
    QString failure;
    QList<int> notifications;
    vtrpon::RolandModelSettings settings;
    settings.host = QStringLiteral("127.0.0.1");
    settings.port = server.serverPort();
    vtrpon::SwitcherCheckSession report;
    report.start(vtrpon::RolandSwitcherModel::Vr50HdMk2, settings);
    QObject::connect(&server, &QTcpServer::newConnection, &server, [&] {
      auto *client = server.nextPendingConnection();
      peer = client;
      ++connections;
      incoming.clear();
      parseBuffer.clear();
      QObject::connect(client, &QTcpSocket::disconnected, client, &QObject::deleteLater);
      if (mode == Mode::TelnetGate) {
        client->write(QByteArray::fromHex("ff"));
        QTimer::singleShot(300, client, [client] { client->write(QByteArray::fromHex("fb01")); });
      }
      if (mode == Mode::Silent) {
        // The address spans TCP writes and the 384-character diagnostic event
        // boundary. Redaction must happen on the assembled sample first.
        client->write(QByteArray(382, 'x') + " 192.168.");
        QTimer::singleShot(25, client, [client, frame] {
          client->write("2.3\r\n" + QByteArray(1, '\x06') + frame("HEL:" + QByteArray(85, 'x') + " 10.23.45.67") +
                        QByteArray(1, '\x02') + "VER:VR-50HDMK2,192.168.");
        });
      }
      QObject::connect(client, &QTcpSocket::readyRead, &server, [&, client] {
        incoming += client->readAll();
        // Model a Telnet line reader: nothing is delivered to the command parser
        // before LF. The first buffered VER is still present when a retry adds it.
        if (mode == Mode::LineBuffered) {
          const auto lastLine = incoming.lastIndexOf('\n');
          if (lastLine < 0) return;
          parseBuffer += incoming.left(lastLine + 1);
          incoming.remove(0, lastLine + 1);
        } else {
          parseBuffer += incoming;
          incoming.clear();
        }
        if (parseBuffer.contains(QByteArray::fromHex("fffe01"))) negotiated = true;
        if (mode == Mode::LateTelnetGate && parseBuffer.contains(QByteArray::fromHex("fffd03"))) negotiated = true;
        while (parseBuffer.contains(';')) {
          const auto end = parseBuffer.indexOf(';');
          QByteArray command = parseBuffer.left(end + 1);
          parseBuffer.remove(0, end + 1);
          const auto start = command.indexOf('\x02');
          if (start < 0) continue;
          command = command.mid(start + 1);
          if (command == "VER;") {
            ++versions;
            if (mode == Mode::LateTelnetGate && versions == 1) {
              // Some peers send their initial options only after application
              // data has arrived. A later query must use the negotiated session.
              client->write(QByteArray::fromHex("fffb"));
              QTimer::singleShot(50, client, [client] { client->write(QByteArray::fromHex("03")); });
              continue;
            }
            if (!negotiated || mode == Mode::Silent) continue;
            const auto response = frame("VER:VR-50HDMK2,2.03");
            if (mode == Mode::LateSplitVersion) {
              if (versions == 1) {
                client->write(response.left(10));
                QTimer::singleShot(3200, client, [client, response] { client->write(response.mid(10)); });
              }
            } else client->write(response);
          } else if (command == "QPG;") {
            ++statuses;
            if (mode == Mode::RetryStatus && statuses == 1) {
              // Without request IDs, an old and a new baseline cannot safely
              // share a connection. This delayed reply must die with its socket.
              QTimer::singleShot(3200, client, [client, frame] {
                client->write(frame("QPG:0") + frame("QPG:1"));
              });
            } else client->write(frame("QPG:0"));
          } else if (command.startsWith("PGM:")) {
            ++inputs;
            if (!holdInputAck) client->write(QByteArray(1, '\x06'));
          } else if (command.startsWith("FDE:")) {
            ++fades;
            client->write(QByteArray(1, '\x06'));
          }
        }
      });
    });
    vtrpon::RolandVr50HdLanSwitcher device("127.0.0.1", server.serverPort(), true);
    QObject::connect(&device, &vtrpon::SwitcherDevice::connectionOpened, &server,
                     [&](bool value, const QString &detail) {
                       ready = value;
                       report.append("CONNECTION", detail);
                     });
    QObject::connect(&device, &vtrpon::SwitcherDevice::errorOccurred, &server,
                     [&](const QString &detail) { ++failures; failure = detail; report.append("ERROR", detail); });
    QObject::connect(&device, &vtrpon::SwitcherDevice::diagnosticEvent, &server,
                     [&](const QString &kind, const QString &detail) { report.append(kind, detail); });
    QObject::connect(&device, &vtrpon::SwitcherDevice::programInputChanged, &server,
                     [&](int value) { notifications.append(value); });
    check(device.open(), "startup open is asynchronous");
    check(!device.setProgramInput(1) && !device.setFadeToBlack(true), "startup cannot queue setters");
    if (mode == Mode::Silent) {
      check(waitFor([&] { return versions >= 2 || !failure.isEmpty(); }, 4500) && failure.isEmpty(),
            "first timeout retries instead of disconnecting");
      bool rawBeforeFailure = false;
      for (const auto &event : report.report().value("events").toArray())
        rawBeforeFailure |= event.toObject().value("kind") == "RX_RAW";
      check(rawBeforeFailure, "a snapshot during startup already includes unrecognized receive data");
      check(waitFor([&] { return !failure.isEmpty(); }, 11500), "silent peer eventually fails");
      check(!ready && failure.contains("timed out (VER;)"), "silence never becomes readiness");
      check(versions == 3 && connections == 1, "initial queries retry with a bound on one TCP connection");
      bool summary = false, written = false, ignored = false;
      QString raw;
      for (const auto &event : report.report().value("events").toArray()) {
        const auto entry = event.toObject();
        const auto kind = entry.value("kind").toString();
        const auto detail = entry.value("detail").toString();
        if (kind == "RX_RAW") raw += detail;
        written |= kind == "TX_WRITTEN";
        ignored |= kind == "RX_IGNORED";
        summary |= kind == "TRANSPORT" && detail.contains("frameOpen=1") && detail.contains("VER:VR-50HDMK2");
        check(!detail.contains("192.168.") && !detail.contains("10.23.") && !detail.contains("127.0.0.1"),
              "raw, ignored and partial-frame diagnostics retain address redaction");
      }
      check(raw.contains("[address omitted]") && !raw.contains("192.168.") && summary && written && ignored,
            "timeout report preserves receive evidence without leaking a split address");
      check(report.report().value("implementation") == "mac-roland-vr50hd-lan-3", "report identifies corrected LAN adapter");
    } else {
      const bool recovered = mode == Mode::RetryStatus
          ? waitFor([&] { return ready; }, 8000)
          : waitFor([&] { return ready || !failure.isEmpty(); }, 6500) && ready;
      if (!check(recovered, "initial connection recovers")) {
        device.close();
        return false;
      }
      if (mode == Mode::RetryStatus)
        check(failures == 1 && connections == 2, "missing baseline uses a fresh TCP session to exclude stale input replies");
      else
        check(failure.isEmpty() && connections == 1, "version recovery keeps one error-free TCP session");
      if (mode == Mode::LineBuffered || mode == Mode::LateSplitVersion || mode == Mode::LateTelnetGate)
        check(versions == 2, "a missing first reply causes only a read-only version retry");
      if (mode == Mode::TelnetGate)
        check(negotiated && versions == 1, "fragmented Telnet negotiation precedes first query");
      if (mode == Mode::RetryStatus)
        check(statuses == 2, "one baseline query is sent per TCP connection");
      bool versionAttemptsRecorded = false;
      const int expectedAttempts = mode == Mode::LineBuffered || mode == Mode::LateSplitVersion ||
                                   mode == Mode::LateTelnetGate ? 2 : 1;
      for (const auto &event : report.report().value("events").toArray()) {
        const auto entry = event.toObject();
        versionAttemptsRecorded |= entry.value("kind") == "TRANSPORT" &&
            entry.value("detail").toString().contains(QStringLiteral("attempts=%1 ").arg(expectedAttempts));
      }
      check(versionAttemptsRecorded, "ready summary preserves version attempts after baseline query");
      check(inputs == 0 && fades == 0 && notifications.isEmpty(), "connection recovery never switches input, fades or takes ON AIR");
      if (mode == Mode::LineBuffered) {
        check(device.setProgramInput(2) && device.setFadeToBlack(true), "recovered line mode accepts operator setters");
        check(waitFor([&] { return inputs == 1 && fades == 1; }, 1000), "line framing persists for input and fade commands");
        check(inputs == 1 && fades == 1, "operator setters are sent once");
        QElapsedTimer acknowledged;
        acknowledged.start();
        waitFor([&] { return acknowledged.elapsed() >= 50; }, 100);
        holdInputAck = true;
        check(device.setProgramInput(3) && device.setFadeToBlack(false), "operator commands queue in order");
        check(waitFor([&] { return !failure.isEmpty(); }, 4000), "setter ACK timeout still fails promptly");
        check(inputs == 2 && fades == 1 && !ready, "timed-out setter is not retried and queued fade is discarded");
      }
    }
    device.close();
    const int before = versions;
    QElapsedTimer stopped;
    stopped.start();
    waitFor([&] { return stopped.elapsed() >= 250; }, 350);
    check(versions == before, "close cancels delayed startup work and retries");
  }
  {
    QTcpServer server;
    if (!check(server.listen(QHostAddress::LocalHost), "cancellation server listens")) return false;
    int commands = 0;
    bool accepted = false;
    QObject::connect(&server, &QTcpServer::newConnection, &server, [&] {
      auto *client = server.nextPendingConnection();
      accepted = true;
      client->write(QByteArray::fromHex("ff")); // incomplete IAC must not allow VER
      QObject::connect(client, &QTcpSocket::readyRead, &server, [&, client] { commands += client->readAll().size(); });
    });
    vtrpon::RolandVr50HdLanSwitcher device("127.0.0.1", server.serverPort(), true);
    device.open();
    check(waitFor([&] { return accepted; }, 1000), "cancellation connection established");
    QElapsedTimer waiting;
    waiting.start();
    waitFor([&] { return waiting.elapsed() >= 350; }, 500);
    check(commands == 0, "incomplete initial negotiation blocks application queries");
    device.close();
    waiting.restart();
    waitFor([&] { return waiting.elapsed() >= 250; }, 350);
    check(commands == 0, "close cancels the pending initial query timer");
  }
  if (ok) std::cout << "PASS: VR-50HD MK II initial connection recovery and diagnostics\n";
  return ok;
}
} // namespace

bool runRolandVr50HdLanRegression() {
  if (!runVr50HandshakeOrderingRegression()) return false;
  if (!runVr50StartupRecoveryRegression()) return false;
  bool ok = true;
  const auto check = [&](bool result, const char *message) {
    if (!result) std::cerr << "FAIL: VR-50HD LAN: " << message << '\n';
    ok &= result;
    return result;
  };
  const auto waitFor = [](const std::function<bool()> &condition, int limit = 2000) {
    QElapsedTimer timer;
    timer.start();
    while (!condition() && timer.elapsed() < limit) {
      QCoreApplication::processEvents();
      QThread::msleep(1);
    }
    return condition();
  };
  const auto settle = [&](int ms) {
    QElapsedTimer timer;
    timer.start();
    waitFor([&] { return timer.elapsed() >= ms; }, ms + 100);
  };
  const auto frame = [](const QByteArray &body) { return QByteArray(1, '\x02') + body + ';'; };

  QTcpServer server;
  if (!check(server.listen(QHostAddress::LocalHost), "loopback server listens")) return false;
  QPointer<QTcpSocket> peer;
  QByteArray incoming;
  QList<QByteArray> received;
  int input = 0;
  int connections = 0;
  bool holdAck = false, ignoreStatus = false, wrongModel = false, rejectFade = false, holdReflection = false;
  QObject::connect(&server, &QTcpServer::newConnection, &server, [&] {
    peer = server.nextPendingConnection();
    ++connections;
    incoming.clear();
    auto *client = peer.data();
    QObject::connect(client, &QTcpSocket::disconnected, client, &QObject::deleteLater);
    QObject::connect(client, &QTcpSocket::readyRead, &server, [&, client] {
      incoming += client->readAll();
      while (incoming.contains(';')) {
        const qsizetype end = incoming.indexOf(';');
        QByteArray command = incoming.left(end + 1);
        incoming.remove(0, end + 1);
        const qsizetype start = command.indexOf('\x02');
        if (start < 0) continue;
        command = command.mid(start + 1);
        received.append(command);
        if (command == "VER;") {
          // Deliberately split a response and a Telnet negotiation over TCP reads.
          client->write(QByteArray::fromHex("fffb01") + frame(wrongModel ? "VER:OTHER,1.0" : "VER:VR-50HDMK2,2.03").left(7));
          const QByteArray rest = frame(wrongModel ? "VER:OTHER,1.0" : "VER:VR-50HDMK2,2.03").mid(7);
          QTimer::singleShot(15, client, [client, rest] { client->write(rest); });
        } else if (command == "QPG;") {
          if (!ignoreStatus) client->write(frame("QPG:" + QByteArray::number(input)));
        } else if (command == "CPG:1;") {
          client->write(QByteArray(1, '\x06'));
        } else if (command.startsWith("PGM:")) {
          if (!holdReflection) input = command.mid(4, 1).toInt();
          if (!holdAck) client->write(QByteArray(1, '\x06'));
        } else if (command.startsWith("FDE:")) {
          if (rejectFade) client->write(frame("ERR:4"));
          else if (!holdAck) client->write(QByteArray(1, '\x06'));
        }
      }
    });
  });
  vtrpon::RolandVr50HdLanSwitcher device("127.0.0.1", server.serverPort(), true);
  bool ready = false;
  QString detail;
  QList<int> notifications;
  int failures = 0;
  QObject::connect(&device, &vtrpon::SwitcherDevice::connectionOpened, &server,
                   [&](bool value, const QString &message) { ready = value; detail = message; });
  QObject::connect(&device, &vtrpon::SwitcherDevice::errorOccurred, &server,
                   [&](const QString &) { ++failures; });
  QObject::connect(&device, &vtrpon::SwitcherDevice::programInputChanged, &server,
                   [&](int source) { notifications.append(source); });
  check(device.open(), "open starts without blocking");
  if (!check(waitFor([&] { return ready; }), "model and baseline responses establish readiness")) return false;
  check(notifications.isEmpty(), "connection baseline never starts ON AIR");
  check(received.mid(0, 2) == QList<QByteArray>{"VER;", "QPG;"}, "documented query framing");
  input = 3;
  check(waitFor([&] { return notifications == QList<int>{4}; }), "input 4 detected by polling");
  settle(550);
  check(notifications == QList<int>{4}, "unchanged input does not retrigger");
  check(!device.setProgramInput(5), "STILL is not a selectable PC input");

  holdAck = true;
  check(device.setProgramInput(2), "input command queues");
  check(device.setFadeToBlack(true), "FTB ON queues behind input");
  check(device.setFadeToBlack(false), "FTB OFF queues behind ON");
  check(waitFor([&] { return received.contains("PGM:1;"); }), "input is zero-based");
  settle(100);
  check(!received.contains("FDE:1;"), "no setter is sent before ACK");
  peer->write(QByteArray(1, '\x06'));
  check(waitFor([&] { return received.contains("FDE:1;"); }), "ACK releases FTB ON");
  check(!received.contains("FDE:0;"), "FTB OFF still waits for ACK");
  peer->write(QByteArray(1, '\x06'));
  check(waitFor([&] { return received.contains("FDE:0;"); }), "ACK releases FTB OFF");
  peer->write(QByteArray(1, '\x06'));
  holdAck = false;
  settle(600);
  check(notifications == QList<int>{4}, "local PGM echo cannot retake ON AIR");
  input = 4;
  check(waitFor([&] { return notifications.size() == 2; }), "STILL is observed");
  input = 1;
  check(waitFor([&] { return notifications.size() == 3; }), "return from STILL detected");
  check(notifications.last() == 2, "returned input is one-based");

  holdReflection = true;
  const int beforeDelayedReflection = notifications.size();
  check(device.setProgramInput(3), "local input with delayed hardware reflection queues");
  check(waitFor([&] { return received.contains("PGM:2;"); }), "delayed local setter reaches the device");
  settle(550);
  check(notifications.size() == beforeDelayedReflection, "stale QPG after setter ACK cannot trigger ON AIR");
  input = 2; holdReflection = false; settle(350);
  check(notifications.size() == beforeDelayedReflection, "eventual local input reflection cannot trigger ON AIR");
  input = 0;
  check(waitFor([&] { return notifications.size() == beforeDelayedReflection + 1; }), "later external departure remains observable");
  input = 2;
  check(waitFor([&] { return notifications.size() == beforeDelayedReflection + 2; }), "later external return remains observable");

  rejectFade = true;
  device.setFadeToBlack(true);
  device.setProgramInput(4); // Must be discarded when the first command fails.
  check(waitFor([&] { return failures > 0 && !ready; }), "ERR clears readiness");
  check(detail.contains("ERR:4"), "device rejection is visible");
  const int notificationCount = notifications.size();
  const int commandCount = received.count("PGM:3;");
  rejectFade = false;
  check(waitFor([&] { return connections >= 2 && ready; }, 5000), "connection automatically recovers");
  check(notifications.size() == notificationCount, "reconnect baseline never takes");
  check(received.count("PGM:3;") == commandCount, "failed-session commands never replay");

  const int oldFailures = failures;
  ignoreStatus = true;
  check(waitFor([&] { return failures > oldFailures && !ready; }, 4000), "missing response times out");
  check(detail.contains("timed out"), "timeout diagnostic");
  device.close();
  const int oldConnections = connections;
  settle(3200);
  check(connections == oldConnections, "close cancels reconnect");

  ignoreStatus = false;
  wrongModel = true;
  const int failuresBeforeModel = failures;
  check(device.open(), "wrong-model test connects");
  check(waitFor([&] { return failures > failuresBeforeModel; }), "wrong model rejected");
  check(!ready && detail.contains("identify"), "TCP alone is not ready");
  device.close();
  wrongModel = false;
  check(device.open(), "malformed-response test connects");
  check(waitFor([&] { return ready; }), "reopened");
  peer->write(frame("QPG:99"));
  check(waitFor([&] { return !ready; }), "out-of-range response rejected");
  device.close();

  vtrpon::RolandVr50HdLanSwitcher invalid("", 8023, false);
  check(!invalid.open(&detail), "blank host rejected without network access");
  vtrpon::RolandVr50HdLanSwitcher sendOnly("127.0.0.1", server.serverPort(), false);
  bool sendOnlyReady = false;
  int sendOnlyNotifications = 0;
  QObject::connect(&sendOnly, &vtrpon::SwitcherDevice::connectionOpened, &server,
                   [&](bool value, const QString &) { sendOnlyReady = value; });
  QObject::connect(&sendOnly, &vtrpon::SwitcherDevice::programInputChanged, &server,
                   [&](int) { ++sendOnlyNotifications; });
  check(sendOnly.open() && waitFor([&] { return sendOnlyReady; }), "send-only mode connects");
  peer->write(frame("QPG:3") + frame("QPG:2"));
  settle(80);
  check(sendOnlyNotifications == 0, "disabled receive mode ignores input notifications");
  sendOnly.close();
  vtrpon::RolandVr50HdLanSwitcher subscribed("127.0.0.1", server.serverPort(), true);
  subscribed.configureInputSync(2);
  notifications.clear();
  input = 0;
  QObject::connect(&subscribed, &vtrpon::SwitcherDevice::programInputChanged, &server,
                   [&](int source) { notifications.append(source); });
  check(!received.contains("CPG:1;"), "no automatic transmission without explicit subscription");
  check(subscribed.open() && waitFor([&] { return received.contains("CPG:1;"); }),
        "automatic transmission requested after baseline");
  if (peer) {
    peer->write(frame("PGM:3"));
    settle(140);
    check(notifications.isEmpty(), "unconfirmed input hint is ignored");
    input = 3;
    peer->write(frame("PGM:3"));
    check(waitFor([&] { return notifications == QList<int>{4}; }), "verified QPG takes exactly once");
  }
  subscribed.close();
  if (ok) std::cout << "PASS: VR-50HD MK II LAN protocol regression\n";
  return ok;
}
