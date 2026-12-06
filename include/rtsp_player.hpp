#pragma once

#include "sys_utils.hpp"
#include "types.hpp"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

class RtspPlayer {
public:
    RtspPlayer() = default;
    ~RtspPlayer();

    RtspPlayer(const RtspPlayer&) = delete;
    RtspPlayer& operator=(const RtspPlayer&) = delete;

    void start(const std::string& rtspUrl,
               RtspTransport transport,
               DecoderMode decoderMode,
               int maxOutWidth = 1280,
               int maxOutHeight = 720,
               bool autoReconnect = true,
               int cpuThreads = 1);

    void stop();

    bool isRunning() const { return running_.load(); }
    std::string currentUrl() const;
    StreamStats getStats() const;

    // Copies the latest YUV420P frame into caller-owned buffers if frameSeq changed.
    // Returns true if a new frame was copied.
    bool acquireLatestFrame(uint64_t& lastSeq,
                            int& outWidth,
                            int& outHeight,
                            std::vector<uint8_t>& outY,
                            std::vector<uint8_t>& outU,
                            std::vector<uint8_t>& outV);

private:
    void workerLoop(std::string url,
                    RtspTransport transport,
                    DecoderMode decoderMode,
                    int maxOutWidth,
                    int maxOutHeight,
                    bool autoReconnect);

    void setStatus(bool connecting, bool connected, const std::string& status, const std::string& error = "");
    void publishYuv420p(int width, int height,
                        const uint8_t* yData, int yStride,
                        const uint8_t* uData, int uStride,
                        const uint8_t* vData, int vStride);

    static int avInterruptCallback(void* opaque);

    sys_utils::StackThread worker_;
    std::atomic<bool> running_{false};
    std::atomic<bool> stopRequested_{false};
    std::atomic<int64_t> ioDeadlineMs_{0};

    mutable std::mutex urlMutex_;
    std::string url_;

    mutable std::mutex statsMutex_;
    StreamStats stats_;

    std::mutex frameMutex_;
    int frameW_ = 0;
    int frameH_ = 0;
    uint64_t frameSeq_ = 0;
    std::vector<uint8_t> bufY_;
    std::vector<uint8_t> bufU_;
    std::vector<uint8_t> bufV_;
};
