#pragma once

#include <QHostAddress>
#include <QString>

namespace vtrpon {

struct AtemConnection {
  QString mode = QStringLiteral("usb");
  QString ipAddress;

  bool lan() const { return mode == QLatin1String("lan"); }
  bool valid() const {
    if (!lan() && mode != QLatin1String("usb")) return false;
    if (ipAddress.isEmpty()) return !lan();
    // QHostAddress also accepts abbreviated, octal and hexadecimal forms.
    const QHostAddress address(ipAddress);
    if (address.protocol() != QAbstractSocket::IPv4Protocol ||
        address.toString() != ipAddress) return false;
    const auto first = address.toIPv4Address() >> 24;
    return first > 0 && first != 127 && first < 224;
  }

  bool operator==(const AtemConnection &) const = default;
};

} // namespace vtrpon
