#pragma once

#include <cstddef>
#include <functional>
#include <pthread.h>
#include <string>

namespace sys_utils {

constexpr const char* kLogPath = "sdmc:/switch/fns-dvr/fns-dvr.log";

void logInit();
void logMsg(const char* level, const char* fmt, ...);
bool isAppletMode();

// RAII pthread wrapper with explicit stack size (critical on Nintendo Switch libnx
// where default pthread/std::thread stack is only ~128 KB and overflows inside FFmpeg/TLS).
class StackThread {
public:
    StackThread() = default;
    ~StackThread();

    StackThread(const StackThread&) = delete;
    StackThread& operator=(const StackThread&) = delete;

    bool start(std::size_t stackBytes, std::function<void()> fn);
    void join();
    bool joinable() const { return active_; }

private:
    static void* trampoline(void* arg);

    pthread_t tid_{};
    bool active_ = false;
};

} // namespace sys_utils
