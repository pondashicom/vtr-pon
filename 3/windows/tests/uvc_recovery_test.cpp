#include "async_shutdown_test_utils.h"
#include "uvc_fault_test_source.h"
#include "uvc_source_session_manager.h"

#include <atomic>
#include <cstdlib>
#include <iostream>

namespace {
using Manager = UvcSourceSessionManager;
namespace fake = UvcFaultTest;

// Only this executable registers a synthetic KS factory. Count the actual
// creations to distinguish an MF retry from a successful fallback.
std::atomic_int ksOpens{0};
struct KsSource { fake::Source parent; };
struct KsSourceClass { fake::SourceClass parent; };
G_DEFINE_TYPE(KsSource, ks_source, fake::fault_uvc_source_get_type())
void ks_source_class_init(KsSourceClass *) {}
void ks_source_init(KsSource *) { ++ksOpens; }

QString camera(const char *name)
{
    return QStringLiteral("\\\\?\\usb#%1#{e5323777-f976-4f5b-9b55-b94699c46e44}\\global")
        .arg(QString::fromLatin1(name));
}

bool released(Manager &manager, const QString &path)
{
    return !manager.sourceIsRetiring(path) && fake::liveSources.load() == 0;
}

bool editRetry(Manager &manager)
{
    const auto path = camera("denied-fault");
    fake::injectOpenFailure = true;
    manager.setAvailableDevicePaths({path});
    manager.setRegisteredDevicePaths({path});
    manager.setPreviewDevicePaths({path});
    if (!awaitShutdown([&] { return manager.sourceOffline(path) && released(manager, path); }, 6000)
        || fake::deniedOpens != 1) return false;

    fake::injectOpenFailure = false;
    QElapsedTimer timer;
    timer.start();
    manager.setEditPreviewPath(path);
    manager.setEditPreviewPath({});
    manager.setEditPreviewPath(path);
    if (!awaitShutdown([&] { return manager.sourceAvailable(path); }, 6500)) return false;
    std::cout << "First retry after EDIT (ms) " << timer.elapsed() << '\n';
    return timer.elapsed() >= 2000 && !manager.sourceOffline(path) && fake::createdSources == 2;
}

bool ksRecovery(Manager &manager)
{
    const auto path = camera("resource-fault");
    fake::injectOpenFailure = true;
    fake::holdStop = true;
    manager.setAvailableDevicePaths({path});
    manager.setRegisteredDevicePaths({path});
    manager.setPreviewDevicePaths({path});
    if (!awaitShutdown([&] { return manager.sourceIsRetiring(path); }, 6000)
        || fake::resourceOpens != 1 || ksOpens != 0) return false;
    fake::injectOpenFailure = false;
    fake::holdStop = false;
    if (!awaitShutdown([&] { return manager.sourceAvailable(path); }, 6000)
        || ksOpens != 1 || fake::createdSources != 2) return false;

    // Losing the stream after a good KS frame is a new failure. No manual
    // ensureSource, EDIT selection or device list update may trigger recovery.
    fake::dropFrames = true;
    if (!awaitShutdown([&] { return manager.sourceOffline(path); }, 7500)) return false;
    fake::dropFrames = false;
    QElapsedTimer timer;
    timer.start();
    if (!awaitShutdown([&] { return manager.sourceAvailable(path); }, 6500)) return false;
    std::cout << "Automatic recovery after frame loss (ms) " << timer.elapsed() << '\n';
    return !manager.sourceOffline(path) && fake::createdSources == 3 && ksOpens == 1;
}

bool hiddenReopen(Manager &manager)
{
    const auto path = camera("hidden-reopen");
    manager.setAvailableDevicePaths({path});
    manager.setRegisteredDevicePaths({path});
    manager.setPreviewDevicePaths({path});
    if (!awaitShutdown([&] { return manager.sourceAvailable(path); }, 6000)) return false;
    manager.setPreviewDevicePaths({});
    if (!awaitShutdown([&] { return released(manager, path); }, 4000)) return false;

    auto hideDuringOpen = [&] {
        fake::openEntered = false;
        fake::holdOpen = true;
        manager.setPreviewDevicePaths({path});
        if (!awaitShutdown([] { return fake::openEntered.load(); }, 5000)) return false;
        manager.setPreviewDevicePaths({});
        return true;
    };
    if (!hideDuringOpen()) return false;
    fake::holdOpen = false;
    if (!awaitShutdown([&] { return released(manager, path); }, 5000)
        || manager.sourceOffline(path) || fake::createdSources != 2) return false;

    // A pending deck binding still needs the opening producer, even before
    // the deck has acquired its first frame and even with the playlist hidden.
    Manager::ProgramSource deck;
    auto requestHiddenDeck = [&] {
        if (!hideDuringOpen() || manager.bindProgramDeck(0, path, deck)) return false;
        fake::holdOpen = false;
        return awaitShutdown([&] {
            return manager.sourceIsPlaying(path) && !manager.latestThumbnail(path).isNull();
        }, 6000);
    };
    if (!requestHiddenDeck() || !manager.bindProgramDeck(0, path, deck) || !deck.isValid()) return false;
    manager.setEditPreviewPath(path);
    manager.releaseProgramDeck(0);
    if (!manager.sourceIsPlaying(path)) return false;
    manager.setEditPreviewPath({});
    if (!awaitShutdown([&] { return released(manager, path); }, 4000)) return false;

    // Cancelling a pending request must release the input even if the deck
    // never retried the binding after its producer started.
    if (!requestHiddenDeck()) return false;
    manager.releaseProgramDeck(0);
    return awaitShutdown([&] { return released(manager, path); }, 4000) && fake::createdSources == 4;
}
} // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    gst_init(nullptr, nullptr);
    if (argc != 2 || !fake::install()) return 2;
    auto *registry = gst_registry_get();
    if (auto *factory = gst_registry_find_feature(registry, "vtrponksvideosrc", GST_TYPE_ELEMENT_FACTORY)) {
        gst_registry_remove_feature(registry, factory);
        gst_object_unref(factory);
    }
    if (!gst_element_register(nullptr, "vtrponksvideosrc", GST_RANK_NONE, ks_source_get_type())) return 2;
    fake::expectedCaptureWidth = 1920;
    const auto scenario = app.arguments().at(1);
    Manager manager(false);
    const bool ok = scenario == "edit-retry" ? editRetry(manager)
        : scenario == "ks-recovery" ? ksRecovery(manager)
        : scenario == "hidden-reopen" && hiddenReopen(manager);
    fake::holdOpen = false;
    fake::holdStop = false;
    fake::dropFrames = false;
    manager.requestShutdown();
    if (!awaitShutdown([&] { return manager.shutdownComplete() && fake::liveSources == 0; }, 7000)) std::abort();
    std::cout << argv[1] << " success " << ok << " sources " << fake::createdSources.load()
              << " KS " << ksOpens.load() << " live " << fake::liveSources.load() << '\n';
    return ok && !fake::unexpectedCaptureMode.load() ? 0 : 1;
}
