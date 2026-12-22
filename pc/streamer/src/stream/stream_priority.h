// The priority of a thread that must not wait behind the game it streams, for as long as this lives.
#pragma once

#ifdef _WIN32
#include "win_compat.h"
// after windows.h
#include <avrt.h>
#elif defined(__APPLE__)
#include <pthread/qos.h>
#endif

namespace rcs {

class StreamPriority {
   public:
#ifdef _WIN32
    StreamPriority() {
        DWORD taskIndex = 0;
        m_task = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);  // highest MMCSS class
        if (m_task) AvSetMmThreadPriority(m_task, AVRT_PRIORITY_HIGH);
    }
    ~StreamPriority() {
        if (m_task) AvRevertMmThreadCharacteristics(m_task);
    }

   private:
    HANDLE m_task = nullptr;
#elif defined(__APPLE__)
    StreamPriority() { pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0); }
    ~StreamPriority() {}
#else
    StreamPriority() {}  // Linux: a user's program can't raise it
    ~StreamPriority() {}
#endif

   public:
    StreamPriority(const StreamPriority&) = delete;
    StreamPriority& operator=(const StreamPriority&) = delete;
};

}  // namespace rcs
