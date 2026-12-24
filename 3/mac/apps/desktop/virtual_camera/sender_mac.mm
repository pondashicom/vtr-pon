#include "mac_protocol.h"
#import <Foundation/Foundation.h>
#import <CoreMediaIO/CoreMediaIO.h>
#import <CoreVideo/CoreVideo.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <signal.h>
#include <atomic>
#include <cstring>
#include <thread>
#include <chrono>
#include <vector>
#include <cstdio>
#include <cstdlib>
#include <cerrno>
using namespace vtrpon::vcam;
namespace {
volatile sig_atomic_t running=1;
void stop(int) { running=0; }
SenderExit connectionError(const char *stage, OSStatus status) {
    std::fprintf(stderr,"Virtual camera: %s (%d)\n",stage,int(status));
    if(resourceError(status) || status==memFullErr || status==kCVReturnAllocationFailed ||
       status==kCVReturnWouldExceedAllocationThreshold || status==kCMFormatDescriptionError_AllocationFailed)
        return SenderExit::Resources;
    if(status==kCMIOHardwareNotRunningError || status==kCMIOHardwareBadObjectError ||
       status==kCMIOHardwareBadDeviceError || status==kCMIOHardwareBadStreamError)
        return SenderExit::ExtensionUnavailable;
    return SenderExit::StartFailed;
}
template<typename T> OSStatus read(CMIOObjectID object,CMIOObjectPropertySelector selector,T &value,CMIOObjectPropertyScope scope=kCMIOObjectPropertyScopeGlobal) {
    CMIOObjectPropertyAddress a{selector,scope,kCMIOObjectPropertyElementMain}; UInt32 size=sizeof(T);
    return CMIOObjectGetPropertyData(object,&a,0,nullptr,size,&size,&value);
}
OSStatus list(CMIOObjectID object,CMIOObjectPropertySelector selector,std::vector<CMIOObjectID> &ids,CMIOObjectPropertyScope scope=kCMIOObjectPropertyScopeGlobal) {
    CMIOObjectPropertyAddress a{selector,scope,kCMIOObjectPropertyElementMain}; UInt32 size=0;
    auto status=CMIOObjectGetPropertyDataSize(object,&a,0,nullptr,&size);
    if(status!=noErr) return status;
    if(size>65536 || size%sizeof(CMIOObjectID)) return kCMIOHardwareBadPropertySizeError;
    ids.resize(size/sizeof(CMIOObjectID));
    if(size) status=CMIOObjectGetPropertyData(object,&a,0,nullptr,size,&size,ids.data());
    if(status==noErr) ids.resize(size/sizeof(CMIOObjectID));
    return status;
}
struct Sink {
    CMIODeviceID device=0; CMIOStreamID stream=0;
    CMSimpleQueueRef queue=nullptr; CVPixelBufferPoolRef pool=nullptr; CMVideoFormatDescriptionRef format=nullptr;
    bool started=false;
    SenderExit connect() {
        std::vector<CMIOObjectID> devices,streams;
        auto status=list(kCMIOObjectSystemObject,kCMIOHardwarePropertyDevices,devices);
        if(status!=noErr) return connectionError("camera enumeration failed",status);
        for(auto id:devices) {
            CFStringRef uid=nullptr;
            status=read(id,kCMIODevicePropertyDeviceUID,uid);
            if(resourceError(status) || status==memFullErr) return connectionError("camera ID lookup failed",status);
            if(status!=noErr || !uid) continue;
            const bool match=CFStringCompare(uid,CFSTR("BAC4B305-4C38-44BE-A1D3-DA855F14415D"),kCFCompareCaseInsensitive)==kCFCompareEqualTo;
            CFRelease(uid); if(match) { device=id; break; }
        }
        if(!device) return SenderExit::ExtensionUnavailable;
        status=list(device,kCMIODevicePropertyStreams,streams,kCMIODevicePropertyScopeOutput);
        if(status!=noErr) return connectionError("camera stream enumeration failed",status);
        if(streams.size()!=1) return SenderExit::ExtensionUnavailable;
        stream=streams.front();
        status=CMIOStreamCopyBufferQueue(stream,[](CMIOStreamID,void*,void*) {},nullptr,&queue);
        if(status!=noErr || !queue) return connectionError("camera queue unavailable",status);
        NSDictionary *attrs=@{(__bridge NSString*)kCVPixelBufferWidthKey:@(width),(__bridge NSString*)kCVPixelBufferHeightKey:@(height),
            (__bridge NSString*)kCVPixelBufferPixelFormatTypeKey:@(kCVPixelFormatType_32BGRA),(__bridge NSString*)kCVPixelBufferIOSurfacePropertiesKey:@{}};
        status=CVPixelBufferPoolCreate(nullptr,nullptr,(__bridge CFDictionaryRef)attrs,&pool);
        if(status!=kCVReturnSuccess) return connectionError("camera pixel buffer pool creation failed",status);
        status=CMVideoFormatDescriptionCreate(nullptr,kCVPixelFormatType_32BGRA,width,height,nullptr,&format);
        if(status!=noErr) return connectionError("camera format creation failed",status);
#ifdef VTRPON_VCAM_TEST
        // Only the separate test sender can fail after acquiring the queue and pool.
        if(const char *trace=std::getenv("VTRPON_TEST_CAMERA_TRACE")) {
            if(auto *log=std::fopen(trace,"a")) {
                std::fprintf(log,"%llu\n",static_cast<unsigned long long>(nowNs()));
                std::fclose(log);
            }
            if(const char *fault=std::getenv("VTRPON_TEST_CAMERA_FAILURE"))
                return connectionError("injected failure",std::strcmp(fault,"resources")==0
                    ? OSStatus(kCVReturnAllocationFailed) : OSStatus(kCMIODeviceUnsupportedFormatError));
        }
#endif
        status=CMIODeviceStartStream(device,stream);
        if(status!=noErr) return connectionError("camera stream start failed",status);
        started=true;
        std::fprintf(stderr,"Virtual camera: ON AIR producer connected\n");
        return SenderExit::Success;
    }
    SenderExit demand(bool &wanted) {
        CFStringRef clients=nullptr;
        const auto status=read(device,'vcus',clients);
        if(status!=noErr) return connectionError("camera demand unavailable",status);
        if(!clients) return SenderExit::Disconnected;
        wanted=CFStringGetIntValue(clients)>0;
        CFRelease(clients);
        return SenderExit::Success;
    }
    bool publish(MacShared *shared) {
        if(CMSimpleQueueGetFullness(queue)>=1) { shared->dropped.fetch_add(1); return false; }
        CVPixelBufferRef pixel=nullptr;
        NSDictionary *aux=@{(__bridge NSString*)kCVPixelBufferPoolAllocationThresholdKey:@6};
        if(CVPixelBufferPoolCreatePixelBufferWithAuxAttributes(nullptr,pool,(__bridge CFDictionaryRef)aux,&pixel)!=kCVReturnSuccess) return false;
        bool fresh=false;
        uint64_t pts=0, generation=0;
        if(!pthread_mutex_trylock(&shared->mutex)) {
            pts=shared->publishedNs;
            generation=shared->frameGeneration;
            fresh=shared->enabled.load() && generation==shared->sourceGeneration.load() && pts && nowNs()-pts<1500000000ULL;
            if(fresh && CVPixelBufferLockBaseAddress(pixel,0)==kCVReturnSuccess) {
                auto *out=static_cast<unsigned char*>(CVPixelBufferGetBaseAddress(pixel));
                const auto row=CVPixelBufferGetBytesPerRow(pixel);
                for(unsigned y=0;y<height;++y) std::memcpy(out+y*row,shared->pixels+y*stride,stride);
                CVPixelBufferUnlockBaseAddress(pixel,0);
            } else fresh=false;
            pthread_mutex_unlock(&shared->mutex);
        }
        if(!fresh) { CFRelease(pixel); return false; }
        CMSampleTimingInfo timing{CMTimeMake(1,30),CMTimeMake(pts,1000000000),kCMTimeInvalid};
        CMSampleBufferRef sample=nullptr;
        const auto status=CMSampleBufferCreateForImageBuffer(nullptr,pixel,true,nullptr,nullptr,format,&timing,&sample);
        CFRelease(pixel);
        if(status!=noErr || !sample) return false;
        if(!shared->enabled.load() || generation!=shared->sourceGeneration.load()) { CFRelease(sample); return false; }
        // Queue takes the retained sample; the CMIO consumer releases it.
        if(CMSimpleQueueEnqueue(queue,sample)!=noErr) { CFRelease(sample); shared->dropped.fetch_add(1); return false; }
        shared->sent.fetch_add(1); return true;
    }
    ~Sink() {
        if(started) CMIODeviceStopStream(device,stream);
        if(queue) {
            CMSimpleQueueRef removed=nullptr;
            CMIOStreamCopyBufferQueue(stream,nullptr,nullptr,&removed);
            if(removed) CFRelease(removed);
            while(const void *p=CMSimpleQueueDequeue(queue)) CFRelease(p);
            CFRelease(queue);
        }
        if(pool) CFRelease(pool); if(format) CFRelease(format);
    }
};
}
int main(int argc,char **argv) {
    if(argc!=2) return int(SenderExit::InvalidRequest);
    const auto parent=static_cast<pid_t>(strtol(argv[1],nullptr,10));
    if(parent<=1 || getppid()!=parent) return int(SenderExit::InvalidRequest);
    // Darwin rounds POSIX shared memory to VM pages; validate minimum size.
    struct stat info{}; if(fstat(STDIN_FILENO,&info) || info.st_uid!=geteuid() || info.st_size<sizeof(MacShared)) { std::fprintf(stderr,"Camera mapping descriptor invalid: size=%lld expected=%zu errno=%d\n",static_cast<long long>(info.st_size),sizeof(MacShared),errno); return int(SenderExit::InvalidMapping); }
    auto *shared=static_cast<MacShared*>(mmap(nullptr,sizeof(MacShared),PROT_READ|PROT_WRITE,MAP_SHARED,STDIN_FILENO,0));
    if(shared==MAP_FAILED) {
        const int error=errno;
        std::perror("Camera mapping mmap");
        return int(resourceError(error) ? SenderExit::Resources : SenderExit::InvalidMapping);
    }
    close(STDIN_FILENO);
    if(shared->magic!=macMagic || shared->version!=macVersion) { std::fprintf(stderr,"Camera mapping ABI mismatch\n"); return int(SenderExit::InvalidMapping); }
    signal(SIGTERM,stop); signal(SIGINT,stop);
    SenderExit result=SenderExit::Success;
    @autoreleasepool {
        shared->heartbeat.store(nowNs());
        Sink sink;
        if(running && shared->enabled.load() && getppid()==parent) result=sink.connect();
        while(sink.started && running && shared->enabled.load() && getppid()==parent) {
            const auto deadline=std::chrono::steady_clock::now()+std::chrono::nanoseconds(1000000000/30);
            shared->heartbeat.store(nowNs());
            bool wanted=false;
            result=sink.demand(wanted);
            if(result!=SenderExit::Success) break;
            shared->demand.store(wanted);
            shared->state.store(!wanted ? 1 : sink.publish(shared) ? 2 : 3);
            std::this_thread::sleep_until(deadline);
        }
        shared->demand.store(0);
    }
    munmap(shared,sizeof(MacShared));
    return int(result);
}
