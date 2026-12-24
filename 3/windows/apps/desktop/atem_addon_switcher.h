#pragma once

#include "switcher_control.h"
#include "switcher_addon_api.h"

#include <QLibrary>
#include <QDeadlineTimer>
#include <QString>
#include <QTimer>

#include <cstdint>
#include <atomic>

namespace vtrpon {

class AtemAddonSwitcher final : public SwitcherDevice {
  Q_OBJECT

public:
  explicit AtemAddonSwitcher(bool receiveProgramInputChanges,
                             const AtemConnection &connection = {},
                             QObject *parent = nullptr);
  ~AtemAddonSwitcher() override;

  static QString addonFilePath();
  static bool addonInstalled();

  bool open(QString *errorDetail = nullptr) override;
  void close() override;
  bool setProgramInput(int sourceNumber,
                       QString *errorDetail = nullptr) override;
  bool setFadeToBlack(bool enabled, QString *errorDetail = nullptr) override;
  QString connectionDetail() const override;

private:
  bool loadAddon(QString *errorDetail);
  bool verifyAddress(QString *errorDetail);
  bool pollProgramInput(QString *errorDetail = nullptr);
  void failConnection(const QString &detail);

  std::atomic<quint64> connectionEpoch_{0};
  QDeadlineTimer requestDeadline_;
  int64_t requestedInput_ = -1;
  bool listening_ = false;
  bool receiveProgramInputChanges_ = false;
  const AtemConnection connection_;
  VtrPonGetIpFn getIp_ = nullptr;
  QLibrary library_;
  const VtrPonSwitcherAddonApiV1 *api_ = nullptr;
  void *instance_ = nullptr;
  QTimer pollTimer_;
  int64_t lastProgramInputNumber_ = -1;
  QString productName_;
};

} // namespace vtrpon
