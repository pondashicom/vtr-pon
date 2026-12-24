#pragma once
#include "mac_protocol.h"
#include <iterator>
#include <sys/types.h>

namespace vtrpon::vcam {
// Used on the controller thread only. No camera, mapping or registration is
// held while waiting. A replacement extension permits just one extra attempt.
struct MacCameraRetry {
    enum class Wait { None, Delay, Extension, Manual };
    Wait wait=Wait::None;
    SenderExit reason=SenderExit::Success;
    unsigned retries=0;
    uint64_t deadline=0;
    pid_t failedPid=0;

    static constexpr unsigned delays[]={2,5,15};
    static constexpr uint64_t second=1000000000ULL;
    using ExtensionPid=pid_t (*)(pid_t previous);

    void failed(SenderExit result,uint64_t now,ExtensionPid extensionPid) {
        reason=result;
        if(result!=SenderExit::Resources && result!=SenderExit::ExtensionUnavailable &&
           result!=SenderExit::Disconnected) {
            wait=Wait::Manual;
        } else if(retries<std::size(delays)) {
            wait=Wait::Delay;
            deadline=now+delays[retries++]*second;
        } else {
            failedPid=extensionPid(0);
            // A missing extension may be enabled for the first time. For a
            // resource error an unknown PID is not proof of a replacement.
            wait=failedPid || result==SenderExit::ExtensionUnavailable ? Wait::Extension : Wait::Manual;
            deadline=now+5*second;
        }
    }

    bool ready(uint64_t now,ExtensionPid extensionPid) {
        if(wait==Wait::None) return true;
        if(wait==Wait::Manual || now<deadline) return false;
        if(wait==Wait::Extension) {
            deadline=now+5*second;
            const pid_t current=extensionPid(failedPid);
            if(!current || current==failedPid) return false;
        }
        wait=Wait::None;
        reason=SenderExit::Success;
        failedPid=0;
        return true;
    }
};
}
