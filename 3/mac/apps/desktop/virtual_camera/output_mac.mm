#include "output.h"
#include "mac_retry.h"
#include "../controller_settings.h"
#include "../uvc_input_guard.h"
#include <QCoreApplication>
#include <QProcess>
#include <QTimer>
#include <QUuid>
#include <QImage>
#include <QDir>
#include <QDebug>
#include <cerrno>
#import <AppKit/AppKit.h>
#import <SystemExtensions/SystemExtensions.h>
#import <Security/Security.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <unistd.h>
#include <libproc.h>
#include <vector>
#include <cstring>
#include <new>
#include <mutex>

namespace {
QString activationMessage;
}
@interface VTRCameraActivation : NSObject<OSSystemExtensionRequestDelegate>
@end
@implementation VTRCameraActivation
- (void)requestNeedsUserApproval:(OSSystemExtensionRequest *)request {
    activationMessage=qtTrId("virtual_camera.mac.approval");
}
- (OSSystemExtensionReplacementAction)request:(OSSystemExtensionRequest *)request actionForReplacingExtension:(OSSystemExtensionProperties *)existing withExtension:(OSSystemExtensionProperties *)replacement { return OSSystemExtensionReplacementActionReplace; }
- (void)request:(OSSystemExtensionRequest *)request didFinishWithResult:(OSSystemExtensionRequestResult)result {
    activationMessage=qtTrId(result==OSSystemExtensionRequestCompleted ? "virtual_camera.mac.activated" : "virtual_camera.mac.reboot");
    if(result==OSSystemExtensionRequestCompleted) {
        const auto message=activationMessage;
        QTimer::singleShot(5000,[message] { if(activationMessage==message) activationMessage.clear(); });
    }
}
- (void)request:(OSSystemExtensionRequest *)request didFailWithError:(NSError *)error {
    activationMessage=qtTrId("virtual_camera.mac.activation_failed").arg(QString::fromNSString(error.localizedDescription));
}
@end
namespace vtrpon {
namespace {
struct Mapping {
    int fd=-1;
    int error=0;
    vcam::MacShared *shared=nullptr;
    Mapping() {
        auto name=(QStringLiteral("/vtrcam-")+QUuid::createUuid().toString(QUuid::Id128).left(18)).toUtf8();
        fd=shm_open(name.constData(),O_CREAT|O_EXCL|O_RDWR,0600);
        if(fd<0) { error=errno; qWarning()<<"Virtual camera shm_open failed"<<error; return; }
        if(shm_unlink(name.constData()) || fcntl(fd,F_SETFD,FD_CLOEXEC) || ftruncate(fd,sizeof(vcam::MacShared))) { error=errno; qWarning()<<"Virtual camera mapping setup failed"<<error; return; }
        void *p=mmap(nullptr,sizeof(vcam::MacShared),PROT_READ|PROT_WRITE,MAP_SHARED,fd,0);
        if(p==MAP_FAILED) { error=errno; qWarning()<<"Virtual camera mmap failed"<<error; return; }
        auto *s=new(p) vcam::MacShared;
        pthread_mutexattr_t a;
        error=pthread_mutexattr_init(&a);
        if(!error) {
            error=pthread_mutexattr_setpshared(&a,PTHREAD_PROCESS_SHARED);
            if(!error) error=pthread_mutex_init(&s->mutex,&a);
            pthread_mutexattr_destroy(&a);
        }
        if(!error) shared=s; else { qWarning()<<"Virtual camera mutex initialization failed"<<error; munmap(p,sizeof(vcam::MacShared)); }
    }
    ~Mapping() { if(shared) munmap(shared,sizeof(vcam::MacShared)); if(fd>=0) close(fd); }
};
std::atomic_bool enabled{false}, returnMonitor{false};
std::atomic<uint64_t> sourceGeneration{1};
std::mutex mappingMutex;
std::weak_ptr<Mapping> active;
std::shared_ptr<Mapping> loadMapping() { std::unique_lock lock(mappingMutex,std::try_to_lock); return lock ? active.lock() : nullptr; }
void storeMapping(const std::shared_ptr<Mapping> &m) { std::lock_guard lock(mappingMutex); active=m; }
VTRCameraActivation *activationDelegate;

// Settings, process callbacks and the status label run on the GUI thread.
// Remember even an OFF -> ON that happens entirely between timer ticks.
uint64_t enableRequest=0;
vcam::MacCameraRetry retry;
bool applyEnabled(bool value) {
    if(enabled.exchange(value)==value) return false;
    if(value) { ++enableRequest; retry={}; }
    return true;
}

// Camera Extensions run outside the login session. Query the installed
// extension's executable only when retries are exhausted, without opening CMIO.
pid_t runningExtension(pid_t previous) {
    const QByteArray id(vcam::extensionId);
    const auto suffix="/"+id+".systemextension/Contents/MacOS/"+id;
    const auto matches=[&](pid_t pid) {
        char path[PROC_PIDPATHINFO_MAXSIZE];
        const int size=proc_pidpath(pid,path,sizeof(path));
        if(size<=0) return false;
        const QByteArrayView executable(path,size);
        return executable.startsWith("/Library/SystemExtensions/") && executable.endsWith(suffix);
    };
    if(previous && matches(previous)) return previous;
    const int count=proc_listallpids(nullptr,0);
    if(count<=0) return 0;
    std::vector<pid_t> pids(count+32);
    const int used=proc_listallpids(pids.data(),int(pids.size()*sizeof(pid_t)));
    for(int i=0;i<used;++i)
        if(pids[i]>0 && matches(pids[i])) return pids[i];
    return 0;
}
}
bool virtualCameraEnabled() { return enabled.load(); }
bool virtualCameraReturnMonitor() { return returnMonitor.load(); }
uint64_t virtualCameraSourceGeneration() { return sourceGeneration.load(); }
void invalidateCameraSource() {
    const auto generation = sourceGeneration.fetch_add(1) + 1;
    // Source changes must not be dropped when a readback briefly owns the
    // host-side pointer lock. This never acquires the receiver-owned mutex.
    std::lock_guard lock(mappingMutex);
    if (auto mapping = active.lock(); mapping && mapping->shared)
        mapping->shared->sourceGeneration.store(generation);
}
bool setVirtualCameraReturnMonitor(bool value) {
    auto s=makeControllerSettings(); s.sync();
    if(s.status()!=QSettings::NoError || !s.isWritable()) return false;
    const QString key=QStringLiteral("virtualCamera/returnMonitor");
    const bool existed=s.contains(key); const auto old=s.value(key);
    s.setValue(key,value); s.sync();
    if(s.status()!=QSettings::NoError) { if(existed) s.setValue(key,old); else s.remove(key); s.sync(); return false; }
    if(returnMonitor.exchange(value)!=value) invalidateCameraSource();
    return true;
}
bool setVirtualCameraEnabled(bool value) {
    auto s=makeControllerSettings(); s.sync();
    if(s.status()!=QSettings::NoError || !s.isWritable()) return false;
    const QString key=QStringLiteral("virtualCamera/enabled");
    const bool existed=s.contains(key); const auto old=s.value(key);
    s.setValue(key,value); s.sync();
    if(s.status()!=QSettings::NoError) { if(existed) s.setValue(key,old); else s.remove(key); s.sync(); return false; }
    if(applyEnabled(value)) invalidateCameraSource();
    activationMessage.clear(); return true;
}
void reloadVirtualCameraEnabled() {
    auto s=makeControllerSettings();
    const bool savedEnabled=s.value("virtualCamera/enabled",false).toBool();
    const bool savedSource=s.value("virtualCamera/returnMonitor",false).toBool();
    const bool enabledChanged=applyEnabled(savedEnabled);
    const bool sourceChanged=returnMonitor.exchange(savedSource)!=savedSource;
    if(enabledChanged || sourceChanged) invalidateCameraSource();
}
bool virtualCameraFrameDemand() {
    if(!enabled.load()) return false;
    auto m=loadMapping(); auto *s=m ? m->shared : nullptr;
    return s && s->enabled.load() && s->demand.load() && vcam::nowNs()-s->heartbeat.load()<1500000000ULL;
}
bool publishVirtualCameraFrame(const QImage &image,uint64_t /*sourceSequence*/,bool isReturn,uint64_t generation) {
    const auto allowed=[&] { return enabled.load() && returnMonitor.load()==isReturn && generation==sourceGeneration.load(); };
    if(!allowed() || image.size()!=QSize(vcam::width,vcam::height) || image.format()!=QImage::Format_ARGB32) return false;
    auto m=loadMapping(); auto *s=m ? m->shared : nullptr;
    if(!s || !s->enabled.load() || !s->demand.load() || pthread_mutex_trylock(&s->mutex)) return false;
    bool published=false;
    if(allowed() && s->enabled.load()) {
        for(unsigned y=0;y<vcam::height;++y) std::memcpy(s->pixels+y*vcam::stride,image.constScanLine(y),vcam::stride);
        if(allowed()) {
            // Publication order spans both sources; source frame counters may restart.
            ++s->sequence; s->frameGeneration=generation; s->publishedNs=vcam::nowNs(); published=true;
        }
    }
    pthread_mutex_unlock(&s->mutex); return published;
}
QString virtualCameraStatus() {
    if(!activationMessage.isEmpty()) return activationMessage;
    using Wait=vcam::MacCameraRetry::Wait;
    if(!enabled.load()) return qtTrId(retry.reason==vcam::SenderExit::Resources
        ? "virtual_camera.mac.retry_on_enable" : "virtual_camera.mac.off");
    if(retry.reason==vcam::SenderExit::ExtensionUnavailable) return qtTrId("virtual_camera.mac.extension_wait");
    if(retry.wait==Wait::Delay) {
        return qtTrId(retry.reason==vcam::SenderExit::Resources
            ? "virtual_camera.mac.retrying" : "virtual_camera.mac.reconnecting");
    }
    if(retry.wait==Wait::Extension || retry.wait==Wait::Manual) {
        if(retry.reason==vcam::SenderExit::Resources) return qtTrId("virtual_camera.mac.waiting");
        return qtTrId("virtual_camera.mac.start_failed");
    }
    auto m=loadMapping(); auto *s=m ? m->shared : nullptr;
    if(!s) return qtTrId("virtual_camera.mac.helper_wait");
    switch(s->state.load()) {
    case 1: return qtTrId("virtual_camera.mac.receiver_wait");
    case 2: return qtTrId("virtual_camera.mac.sending");
    case 3: return qtTrId("virtual_camera.mac.source_wait");
    default: return qtTrId("virtual_camera.mac.extension_wait");
    }
}
bool activateVirtualCameraExtension() {
    activationMessage.clear();
    if(![NSBundle.mainBundle.bundlePath hasPrefix:@"/Applications/"]) {
        activationMessage=qtTrId("virtual_camera.mac.applications"); return false;
    }
    if(!activationDelegate) activationDelegate=[VTRCameraActivation new];
    auto request=[OSSystemExtensionRequest activationRequestForExtension: [NSString stringWithUTF8String:vcam::extensionId] queue:dispatch_get_main_queue()];
    request.delegate=activationDelegate;
    activationMessage=qtTrId("virtual_camera.mac.activating");
    [OSSystemExtensionManager.sharedManager submitRequest:request]; return true;
}
void openVirtualCameraSettings() {
    [NSWorkspace.sharedWorkspace openURL:[NSURL URLWithString:@"x-apple.systempreferences:com.apple.LoginItems-Settings.extension"]];
}
bool cameraSenderSignatureValid(const QString &path) {
    SecCodeRef self=nullptr; CFDictionaryRef information=nullptr;
    const auto selfStatus=SecCodeCopySelf(kSecCSDefaultFlags,&self);
    const auto infoStatus=self ? SecCodeCopySigningInformation(self,kSecCSSigningInformation,&information) : errSecCSUnsigned;
    auto *info=(__bridge NSDictionary *)information;
    NSString *team=info[(__bridge NSString*)kSecCodeInfoTeamIdentifier];
    if(self) CFRelease(self);
    NSString *expression=team ? [NSString stringWithFormat:@"anchor apple generic and identifier \"com.pondashi.vtrpon3.camera-output\" and certificate leaf[subject.OU] = \"%@\"",team] : nil;
    SecRequirementRef requirement=nullptr; SecStaticCodeRef code=nullptr;
    const auto requirementStatus=expression ? SecRequirementCreateWithString((__bridge CFStringRef)expression,kSecCSDefaultFlags,&requirement) : errSecCSUnsigned;
    const auto codeStatus=SecStaticCodeCreateWithPath((__bridge CFURLRef)[NSURL fileURLWithPath:path.toNSString()],kSecCSDefaultFlags,&code);
    const bool valid=selfStatus==errSecSuccess && infoStatus==errSecSuccess && requirementStatus==errSecSuccess && codeStatus==errSecSuccess &&
        SecStaticCodeCheckValidity(code,kSecCSStrictValidate,requirement)==errSecSuccess;
    if(information) CFRelease(information);
    if(requirement) CFRelease(requirement);
    if(code) CFRelease(code);
    return valid;
}
class VirtualCameraRuntime::Impl : public QObject {
public:
    QProcess process;
    QTimer timer;
    std::shared_ptr<Mapping> mapping;
    uint64_t request=0, stopAt=0, startedAt=0, restartAt=0;
    Impl() {
        UvcSelfCameraRegistration registration; registration.finish(QStringLiteral("avfoundation:")+QString::fromLatin1(vcam::deviceUid));
        retry={};
        reloadVirtualCameraEnabled();
        process.setProcessChannelMode(QProcess::ForwardedErrorChannel);
        QObject::connect(&process,&QProcess::errorOccurred,this,[this](QProcess::ProcessError error) {
            qWarning()<<"Virtual camera sender:"<<process.errorString();
            // FailedToStart does not emit finished().
            if(error==QProcess::FailedToStart) failed(vcam::SenderExit::StartFailed);
        });
        QObject::connect(&process,&QProcess::finished,this,[this](int code,QProcess::ExitStatus status) {
            qInfo()<<"Virtual camera sender exited"<<code<<status;
            const auto result=status==QProcess::CrashExit || stopAt
                ? vcam::SenderExit::Disconnected : static_cast<vcam::SenderExit>(code);
            failed(result);
        });
        QObject::connect(&timer,&QTimer::timeout,this,[this] { tick(); });
        timer.start(100); tick();
    }
    void failed(vcam::SenderExit result) {
        // Only a sender that read a real demand value has established a session.
        const bool connected=mapping && mapping->shared && mapping->shared->state.load()!=0;
        storeMapping({});
        mapping.reset();
        stopAt=0;
        if(!enabled.load() || request!=enableRequest) return;
        const auto now=vcam::nowNs();
        if(connected) {
            // Preserve fast watchdog recovery after an established connection.
            retry={};
            restartAt=now+500000000ULL;
            return;
        }
        retry.failed(result,now,runningExtension);
        qWarning()<<"Virtual camera startup failed"<<int(result)<<"retries"<<retry.retries
                  <<"wait"<<int(retry.wait)<<"extension PID"<<retry.failedPid;
    }
    void stop(uint64_t now) {
        storeMapping({});
        if(mapping) { mapping->shared->enabled.store(0); mapping->shared->demand.store(0); }
        if(!stopAt) { stopAt=now; process.terminate(); }
        else if(now-stopAt>250000000ULL) process.kill();
    }
    void tick() {
        const auto now=vcam::nowNs();
        if(process.state()!=QProcess::NotRunning) {
            const auto heartbeat=mapping ? mapping->shared->heartbeat.load() : 0;
            if(!enabled.load() || request!=enableRequest || stopAt ||
               now>(heartbeat ? heartbeat : startedAt)+3000000000ULL) stop(now);
            return;
        }
        if(!enabled.load() || (request==enableRequest && now<restartAt) ||
           !retry.ready(now,runningExtension)) return;
        request=enableRequest;
        mapping=std::make_shared<Mapping>();
        if(!mapping->shared) {
            failed(vcam::resourceError(mapping->error) ? vcam::SenderExit::Resources : vcam::SenderExit::InvalidMapping);
            return;
        }
        mapping->shared->sourceGeneration.store(sourceGeneration.load());
        const int fd=mapping->fd;
        process.setChildProcessModifier([fd] {
            if(dup2(fd,STDIN_FILENO)<0)
                _exit(int(vcam::resourceError(errno) ? vcam::SenderExit::Resources : vcam::SenderExit::InvalidMapping));
        });
        const auto sender=QDir(QCoreApplication::applicationDirPath()).absoluteFilePath(QStringLiteral("../Helpers/vtr-pon-camera-output.app/Contents/MacOS/vtr-pon-camera-output"));
        if(!cameraSenderSignatureValid(sender)) {
            qWarning()<<"Virtual camera sender signature or team is invalid:"<<sender;
            failed(vcam::SenderExit::StartFailed); return;
        }
        process.setProgram(sender);
        process.setArguments({QString::number(getpid())});
        storeMapping(mapping); startedAt=now; process.start();
    }
    ~Impl() override {
        timer.stop(); process.disconnect(this); storeMapping({}); if(mapping) mapping->shared->enabled.store(0);
        if(process.state()!=QProcess::NotRunning) { process.terminate(); if(!process.waitForFinished(200)) { process.kill(); process.waitForFinished(200); } }
    }
};
VirtualCameraRuntime::VirtualCameraRuntime():impl_(std::make_unique<Impl>()) {}
VirtualCameraRuntime::~VirtualCameraRuntime()=default;
}
