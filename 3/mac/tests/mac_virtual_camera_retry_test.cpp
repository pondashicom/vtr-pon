#include "controller_settings.h"
#include "uvc_input_guard.h"
#include "virtual_camera/mac_retry.h"
#include "virtual_camera/output.h"
#include <QCoreApplication>
#include <QDebug>
#include <QElapsedTimer>
#include <QFile>
#include <QImage>
#include <QProcess>
#include <QTemporaryDir>
#include <QThread>
#include <QTranslator>
#include <libproc.h>
#include <unistd.h>

using namespace vtrpon;
using namespace vtrpon::vcam;

#define CHECK(expr) do { if(!(expr)) { qCritical()<<"FAIL at line"<<__LINE__<<#expr<<virtualCameraStatus(); return false; } } while(false)

static pid_t pid=42;
static int queries=0;
static pid_t mockPid(pid_t) { ++queries; return pid; }

static bool checkSchedule() {
    MacCameraRetry retry;
    uint64_t now=0;
    constexpr auto second=MacCameraRetry::second;
    for(int delay:{2,5,15}) {
        retry.failed(SenderExit::Resources,now,mockPid);
        now+=delay*second;
        CHECK(!retry.ready(now-1,mockPid));
        CHECK(retry.ready(now,mockPid));
    }
    CHECK(queries==0);
    retry.failed(SenderExit::Resources,now,mockPid);
    CHECK(!retry.ready(now+5*second-1,mockPid) && queries==1);
    CHECK(!retry.ready(now+=5*second,mockPid) && queries==2);
    pid=0;
    CHECK(!retry.ready(now+=5*second,mockPid));
    pid=43;
    CHECK(retry.ready(now+=5*second,mockPid));
    retry.failed(SenderExit::Resources,now,mockPid);
    CHECK(!retry.ready(now+=30*second,mockPid) && retry.retries==3);
    pid=0;
    retry.failed(SenderExit::Resources,now,mockPid);
    pid=44;
    CHECK(!retry.ready(now+60*second,mockPid));
    pid=0;
    retry.failed(SenderExit::ExtensionUnavailable,now,mockPid);
    pid=45;
    CHECK(retry.ready(now+5*second,mockPid));
    retry={};
    retry.failed(SenderExit::InvalidMapping,now,mockPid);
    CHECK(!retry.ready(now+60*second,mockPid));
    qInfo()<<"PASS retry deadlines, extension replacement, unknown PID, late activation and invalid mapping";
    return true;
}

static void pump(int ms) {
    QElapsedTimer elapsed; elapsed.start();
    while(elapsed.elapsed()<ms) { QCoreApplication::processEvents(); QThread::msleep(5); }
}

static bool checkRecoveredVideo(const QString &receiver,const QString &evidence) {
    QImage frame(width,height,QImage::Format_ARGB32);
    frame.fill(Qt::green);
    QProcess capture;
    capture.setProcessChannelMode(QProcess::ForwardedChannels);
    capture.start(receiver,{"--device-id",QString::fromLatin1(deviceUid),"--device-name","VTR-PON Virtual Camera",
        "--no-bars","--allow-static","--warmup","15","--frames","60","--output",evidence});
    QElapsedTimer timeout; timeout.start();
    unsigned sent=0;
    while(capture.state()!=QProcess::NotRunning && timeout.elapsed()<12000) {
        if(virtualCameraFrameDemand() && publishVirtualCameraFrame(frame,sent,false,virtualCameraSourceGeneration())) ++sent;
        pump(30);
    }
    CHECK(sent>0 && capture.state()==QProcess::NotRunning && capture.exitStatus()==QProcess::NormalExit && capture.exitCode()==0);
    const QImage received(QDir(evidence).filePath("first-frame.png"));
    CHECK(received.size()==frame.size() && received.pixelColor(960,540)==QColor(Qt::green));
    qInfo()<<"PASS green video received after automatic retry";
    return true;
}

static bool checkRuntime(QCoreApplication &app,const QString &receiver,const QString &evidence,const QString &build) {
    QTemporaryDir tmp;
    CHECK(tmp.isValid());
    app.setProperty("vtrpon.settingsFile",tmp.filePath("user.ini"));
    const auto trace=tmp.filePath("launches");
    qputenv("VTRPON_TEST_CAMERA_TRACE",QFile::encodeName(trace));
    auto times=[&] {
        QFile f(trace);
        QList<uint64_t> values;
        if(f.open(QIODevice::ReadOnly)) while(!f.atEnd()) values.append(f.readLine().trimmed().toULongLong());
        return values;
    };
    auto waitFor=[&](const char *id,int count,int timeout) {
        QElapsedTimer elapsed; elapsed.start();
        while(elapsed.elapsed()<timeout) {
            pump(10);
            if(virtualCameraStatus()==qtTrId(id) && times().size()==count) {
                qInfo()<<count<<elapsed.elapsed()<<"ms"<<virtualCameraStatus();
                return true;
            }
        }
        qCritical()<<"Launch timestamps"<<times();
        return false;
    };
    auto released=[] {
        pid_t children[16]{};
        return proc_listpids(PROC_PPID_ONLY,getpid(),children,sizeof(children))==0 &&
            !virtualCameraFrameDemand() && uvcInputAllowed("avfoundation:usb-test") &&
            !uvcInputAllowed(QStringLiteral("avfoundation:")+QString::fromLatin1(deviceUid));
    };
    for(const auto &locale:{"ja","en"}) {
        QTranslator tr;
        CHECK(tr.load(build+"/vtrpon_"+locale+".qm"));
        for(auto id:{"virtual_camera.mac.retrying","virtual_camera.mac.waiting","virtual_camera.mac.retry_on_enable",
                     "virtual_camera.mac.start_failed","virtual_camera.mac.reconnecting"})
            CHECK(!tr.translate(nullptr,id).isEmpty());
    }
    QTranslator ja;
    CHECK(ja.load(build+"/vtrpon_ja.qm") && app.installTranslator(&ja));
    VirtualCameraRuntime runtime;
    qputenv("VTRPON_TEST_CAMERA_FAILURE","resources");
    CHECK(setVirtualCameraEnabled(true));
    CHECK(waitFor("virtual_camera.mac.retrying",1,2500) && released());
    CHECK(setVirtualCameraEnabled(true)); // Same value and settings reload must not reset the budget.
    reloadVirtualCameraEnabled();
    CHECK(waitFor("virtual_camera.mac.retrying",2,4000) && released());
    CHECK(waitFor("virtual_camera.mac.retrying",3,7000) && released());
    CHECK(waitFor("virtual_camera.mac.waiting",4,17000) && released());
    const auto launches=times();
    const int delays[]={2,5,15};
    for(int i=0;i<3;++i) {
        auto interval=launches[i+1]-launches[i];
        qInfo()<<"retry"<<i+1<<"interval (ms)"<<interval/1000000;
        CHECK(interval>=delays[i]*MacCameraRetry::second && interval<(delays[i]+2)*MacCameraRetry::second);
    }
    pump(5500);
    CHECK(times().size()==4 && released());
    CHECK(setVirtualCameraEnabled(false));
    CHECK(virtualCameraStatus()==qtTrId("virtual_camera.mac.retry_on_enable"));
    CHECK(setVirtualCameraEnabled(true));
    CHECK(waitFor("virtual_camera.mac.retrying",5,1500));
    CHECK(setVirtualCameraEnabled(false));
    pump(2500);
    CHECK(times().size()==5 && released());

    qputenv("VTRPON_TEST_CAMERA_FAILURE","unsupported");
    CHECK(setVirtualCameraEnabled(true));
    CHECK(waitFor("virtual_camera.mac.start_failed",6,1500));
    pump(2500);
    CHECK(times().size()==6 && released());
    auto settings=makeControllerSettings();
    qputenv("VTRPON_TEST_CAMERA_FAILURE","resources");
    for(bool value:{false,true}) {
        settings.setValue("virtualCamera/enabled",value); settings.sync();
        reloadVirtualCameraEnabled();
    }
    CHECK(waitFor("virtual_camera.mac.retrying",7,1500));
    qunsetenv("VTRPON_TEST_CAMERA_FAILURE");
    CHECK(waitFor("virtual_camera.mac.receiver_wait",8,4000));
    CHECK(checkRecoveredVideo(receiver,evidence));
    CHECK(setVirtualCameraEnabled(false) && setVirtualCameraEnabled(true));
    CHECK(waitFor("virtual_camera.mac.receiver_wait",9,2000));
    CHECK(setVirtualCameraEnabled(false));
    pump(600);
    CHECK(released());
    qInfo()<<"PASS bounded retries, no sender during waits, USB guard, OFF/ON, settings reload, terminal error and real reconnection";
    return true;
}

int main(int argc,char **argv) {
    QCoreApplication app(argc,argv);
    const auto args=app.arguments();
    return args.size()==4 && checkSchedule() && checkRuntime(app,args[1],args[2],args[3]) ? 0 : 1;
}
