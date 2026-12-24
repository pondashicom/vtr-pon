#include "async_shutdown_test_utils.h"
#include "controller_operations.h"
#include "edit_panel.h"
#include "edit_session_controller.h"
#include "playlist_model.h"
#include "playlist_panel.h"
#include "user_info.h"
#include "uvc_audio_mapping.h"
#include "uvc_source_session_manager.h"

#include <QComboBox>
#include <QDeadlineTimer>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QListWidget>
#include <QPushButton>
#include <QTranslator>

#include <algorithm>
#include <cstdlib>
#include <iostream>

namespace {
template <typename Predicate>
bool waitUntil(Predicate ready) {
  QDeadlineTimer deadline(12000);
  do {
    QCoreApplication::processEvents();
    if (ready()) return true;
    QThread::msleep(1);
  } while (!deadline.hasExpired());
  return false;
}

#define CHECK(condition) \
  do { if (!(condition)) { std::cerr << "FAIL: " #condition << '\n'; return false; } } while (false)
} // namespace

bool runEditSelectionRegression(const QString &video, int items, int selections) {
  CHECK(items >= 2 && items <= 100 && selections >= items);
  QTranslator translator;
  const QDir appDir(QCoreApplication::applicationDirPath());
  CHECK(translator.load(appDir.filePath("vtrpon_ja.qm")) ||
        translator.load(appDir.filePath("../vtrpon_ja.qm")));
  CHECK(QCoreApplication::installTranslator(&translator));
  int requests = 0;
  int readyRefreshes = 0;
  int offline = 0;
  int online = 0;
  ControllerOperations operations;
  UserInfoCenter info;
  PlaylistModel model;
  PlaylistPanel playlist(&model, nullptr, false, &info, false, &operations);
  EditPanel panel(&info, nullptr, &operations);
  UvcSourceSessionManager sources(false);
  UvcAudioMappingStore mappings;
  EditSessionController edit(&panel, &playlist, &model, &sources, &mappings);
  struct Cleanup {
    EditSessionController &edit;
    PlaylistModel &model;
    UvcSourceSessionManager &sources;
    ~Cleanup() {
      edit.requestShutdown();
      model.requestShutdown();
      sources.requestShutdown();
      if (!awaitShutdown([&] {
            return edit.shutdownComplete() && model.shutdownComplete() && sources.shutdownComplete();
          })) std::abort();
    }
  } cleanup{edit, model, sources};
  CHECK(edit.isAvailable());
  using A = ControllerOperations::Action;
  operations.bindMember(A::EditLoadSelected, &edit, &EditSessionController::loadSelectedItem);
  operations.connectInput(&playlist, &PlaylistPanel::editRequested, A::EditLoadSelected);
  auto *list = playlist.findChild<QListWidget *>("playlistList");
  auto *play = panel.findChild<QPushButton *>("editPlayButton");
  auto *targets = panel.findChild<QComboBox *>("editGotoTargetComboBox");
  CHECK(list && play && targets);

  QList<PlaylistItemRegistration> files;
  for (int i = 0; i < items; ++i) {
    PlaylistItemRegistration file;
    file.filePath = QFileInfo(video).absolutePath() + QStringLiteral("/item-%1.avi").arg(i);
    file.mediaType = PlaylistMediaType::Video;
    CHECK(QFile::copy(video, file.filePath));
    files.append(file);
  }
  const auto ids = model.addItems(files);
  CHECK(ids.size() == items);
  playlist.setEditActivationMode(PlaylistEditActivationMode::Selection);
  QObject::connect(&playlist, &PlaylistPanel::editRequested, &edit, [&] { ++requests; });
  // The editor refreshes its settings both when loading starts and when it
  // finishes. Only count the refresh with transport enabled.
  QObject::connect(targets->model(), &QAbstractItemModel::rowsInserted, &edit,
                   [&](const QModelIndex &, int first, int) {
                     if (first == 0 && play->isEnabled()) ++readyRefreshes;
                   });
  auto select = [&](int row) {
    list->setCurrentRow(row);
    list->itemClicked(list->item(row));
  };
  QList<double> times;
  int row = list->currentRow();
  for (int i = 1; i <= selections; ++i) {
    QElapsedTimer elapsed;
    elapsed.start();
    row = (row + 1) % items;
    select(row);
    CHECK(requests == i && model.editItemId() == ids[row] && !play->isEnabled());
    CHECK(waitUntil([&] { return play->isEnabled(); }));
    CHECK(readyRefreshes == i);
    times.append(elapsed.nsecsElapsed() / 1.0e6);
    if (i % 20 == 0 || i == selections) {
      std::sort(times.begin(), times.end());
      const auto n = times.size();
      std::cout << "items=" << items << " selections=" << i << " requests=" << requests
                << " completions=" << readyRefreshes << " median_ms="
                << (times[(n - 1) / 2] + times[n / 2]) / 2 << std::endl;
      times.clear();
    }
  }

  // Superseded requests must not finish against the final selection.
  for (int i = 0; i < 100; ++i) {
    row = (row + 1) % items;
    select(row);
  }
  CHECK(requests == selections + 100 && !play->isEnabled());
  CHECK(waitUntil([&] { return play->isEnabled(); }));
  CHECK(model.editItemId() == ids[row] && readyRefreshes == selections + 1);

  // Lose a registered file before the next EDIT load, then restore it.
  row = (row + 1) % items;
  const auto path = files[row].filePath;
  const auto id = ids[row];
  QObject::connect(&model, &PlaylistModel::itemMediaAvailabilityChanged, &edit,
                   [&, id](quint64 changed, bool missing) {
                     if (changed == id) ++(missing ? offline : online);
                   });
  CHECK(QFile::remove(path));
  select(row);
  // A periodic availability scan may notice the missing file before EDIT.
  // Keep it missing until the asynchronous load itself reports the failure.
  CHECK(model.editItemId() == id && waitUntil([&] {
    return offline > 0 && info.source() == QStringLiteral("EDIT") &&
           info.severity() == UserInfoSeverity::Error;
  }));
  CHECK(!play->isEnabled() && QFile::copy(video, path));
  model.refreshMediaAvailability();
  CHECK(waitUntil([&] { return online > 0; }));
  QElapsedTimer restored;
  restored.start();
  CHECK(waitUntil([&] { return restored.elapsed() >= 300; }));
  std::cout << "offline=" << offline << " online=" << online << std::endl;
  CHECK(offline == 1 && online == 1 && !model.itemMediaOffline(id));
  edit.loadSelectedItem();
  CHECK(waitUntil([&] { return play->isEnabled(); }));
  CHECK(readyRefreshes == selections + 2 && model.editItemId() == id);

  // A settings change must still refresh the active editor just once.
  auto settings = model.itemState(id)->settings;
  settings.inPointMs = 100;
  CHECK(model.updateItemSettings(id, settings));
  CHECK(readyRefreshes == selections + 3);
  return true;
}
