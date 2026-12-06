#include "sys_utils.hpp"

#include <cstdarg>
#include <cstdio>
#include <ctime>
#include <memory>
#include <mutex>
#include <switch.h>
#include <sys/stat.h>

namespace sys_utils {

namespace {
std::mutex gLogMutex;
FILE* gLogFile = nullptr;
} // namespace

void logInit() {
    std::lock_guard<std::mutex> lk(gLogMutex);
    mkdir("sdmc:/switch", 0777);
    mkdir("sdmc:/switch/fns-dvr", 0777);
    if (gLogFile) {
        std::fclose(gLogFile);
        gLogFile = nullptr;
    }
    gLogFile = std::fopen(kLogPath, "w");
    if (gLogFile) {
        std::fprintf(gLogFile, "=== FNS DVR Log Iniciado (v%s) | AppletMode=%d ===\n",
                     APP_VERSION, isAppletMode() ? 1 : 0);
        std::fflush(gLogFile);
    }
}

void logMsg(const char* level, const char* fmt, ...) {
    std::lock_guard<std::mutex> lk(gLogMutex);
    if (!gLogFile) return;

    std::time_t now = std::time(nullptr);
    std::tm t{};
    localtime_r(&now, &t);
    std::fprintf(gLogFile, "[%02d:%02d:%02d][%s] ", t.tm_hour, t.tm_min, t.tm_sec, level ? level : "INFO");

    va_list args;
    va_start(args, fmt);
    std::vfprintf(gLogFile, fmt, args);
    va_end(args);

    std::fputc('\n', gLogFile);
    std::fflush(gLogFile);
}

bool isAppletMode() {
    AppletType at = appletGetAppletType();
    return at != AppletType_Application && at != AppletType_SystemApplication;
}

StackThread::~StackThread() {
    join();
}

void* StackThread::trampoline(void* arg) {
    std::unique_ptr<std::function<void()>> fn(static_cast<std::function<void()>*>(arg));
    if (fn && *fn) {
        (*fn)();
    }
    return nullptr;
}

bool StackThread::start(std::size_t stackBytes, std::function<void()> fn) {
    join();

    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0) {
        return false;
    }

    // Align stack size to 4 KB page boundary and enforce safe minimum
    if (stackBytes < 256 * 1024) stackBytes = 256 * 1024;
    stackBytes = (stackBytes + 0xFFF) & ~static_cast<std::size_t>(0xFFF);
    pthread_attr_setstacksize(&attr, stackBytes);

    auto* heapFn = new std::function<void()>(std::move(fn));
    int rc = pthread_create(&tid_, &attr, &StackThread::trampoline, heapFn);
    pthread_attr_destroy(&attr);

    if (rc != 0) {
        delete heapFn;
        logMsg("ERR", "pthread_create falhou (rc=%d, stack=%zu)", rc, stackBytes);
        return false;
    }

    active_ = true;
    return true;
}

void StackThread::join() {
    if (active_) {
        pthread_join(tid_, nullptr);
        active_ = false;
    }
}

} // namespace sys_utils

// ============================================================================
// Critical Nintendo Switch FFmpeg patch:
// switch-ffmpeg's av_get_random_seed() tries /dev/urandom (missing on Horizon OS)
// and falls back to `mrs x1, pmccntr_el0` (privileged EL0 trap -> 0x4A8 crash!).
// Wrapping av_get_random_seed & av_random_bytes redirects all FFmpeg RNG calls
// (used by RTSP/RTP demuxer) to libnx's safe OS-seeded ChaCha CSPRNG (randomGet).
// ============================================================================
extern "C" int __wrap_av_random_bytes(uint8_t* buf, size_t len) {
    if (buf && len > 0) {
        randomGet(buf, len);
    }
    return 0;
}

extern "C" uint32_t __wrap_av_get_random_seed(void) {
    return static_cast<uint32_t>(randomGet64());
}
