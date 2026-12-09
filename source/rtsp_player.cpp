#include "rtsp_player.hpp"
#include "intelbras.hpp"
#include "sys_utils.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <thread>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/hwcontext.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>
}

namespace {

int64_t steadyNowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

std::string avErrString(int errnum) {
    char buf[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(errnum, buf, sizeof(buf));
    return std::string(buf);
}

struct HwFormatCtx {
    AVPixelFormat hwPixFmt = AV_PIX_FMT_NONE;
};

AVPixelFormat getHwPixelFormat(AVCodecContext* ctx, const AVPixelFormat* pixFmts) {
    if (!pixFmts) return AV_PIX_FMT_NONE;
    auto* info = static_cast<HwFormatCtx*>(ctx ? ctx->opaque : nullptr);
    if (info && info->hwPixFmt != AV_PIX_FMT_NONE) {
        for (const AVPixelFormat* p = pixFmts; *p != AV_PIX_FMT_NONE; ++p) {
            if (*p == info->hwPixFmt) {
                return *p;
            }
        }
    }
    return pixFmts[0];
}

void computeTargetSize(int srcW, int srcH, int maxW, int maxH, int& dstW, int& dstH) {
    if (srcW < 16 || srcH < 16 || srcW > 7680 || srcH > 4320 || maxW < 16 || maxH < 16) {
        dstW = 0;
        dstH = 0;
        return;
    }
    if (srcW <= maxW && srcH <= maxH) {
        dstW = std::max(16, srcW & ~1);
        dstH = std::max(16, srcH & ~1);
        return;
    }
    double scaleW = static_cast<double>(maxW) / static_cast<double>(srcW);
    double scaleH = static_cast<double>(maxH) / static_cast<double>(srcH);
    double scale = std::min(scaleW, scaleH);
    dstW = std::max(16, static_cast<int>(srcW * scale) & ~1);
    dstH = std::max(16, static_cast<int>(srcH * scale) & ~1);
}

} // namespace

RtspPlayer::~RtspPlayer() {
    stop();
}

void RtspPlayer::start(const std::string& rtspUrl,
                       RtspTransport transport,
                       DecoderMode decoderMode,
                       int maxOutWidth,
                       int maxOutHeight,
                       bool autoReconnect,
                       int) {
    stop();

    if (rtspUrl.empty()) {
        setStatus(false, false, "URL vazia", "Nenhuma URL RTSP configurada");
        return;
    }

    {
        std::lock_guard<std::mutex> lk(urlMutex_);
        url_ = rtspUrl;
    }
    {
        std::lock_guard<std::mutex> lk(frameMutex_);
        frameW_ = 0;
        frameH_ = 0;
        frameSeq_ = 0;
    }
    {
        std::lock_guard<std::mutex> lk(statsMutex_);
        stats_ = StreamStats{};
        stats_.connecting = true;
        stats_.statusText = "Conectando ao stream RTSP...";
    }

    stopRequested_.store(false);
    running_.store(true);

    // CRITICAL on Nintendo Switch: allocate 2 MB stack for FFmpeg RTSP/H.264/HEVC worker
    // (libnx default pthread/std::thread stack is only ~128 KB and overflows immediately!)
    bool ok = worker_.start(2 * 1024 * 1024, [this, rtspUrl, transport, decoderMode, maxOutWidth, maxOutHeight, autoReconnect]() {
        workerLoop(rtspUrl, transport, decoderMode, maxOutWidth, maxOutHeight, autoReconnect);
    });

    if (!ok) {
        running_.store(false);
        setStatus(false, false, "Erro ao iniciar thread", "Memoria insuficiente (tente abrir em Full RAM)");
    }
}

void RtspPlayer::stop() {
    stopRequested_.store(true);
    worker_.join();
    running_.store(false);
}

std::string RtspPlayer::currentUrl() const {
    std::lock_guard<std::mutex> lk(urlMutex_);
    return url_;
}

StreamStats RtspPlayer::getStats() const {
    std::lock_guard<std::mutex> lk(statsMutex_);
    return stats_;
}

bool RtspPlayer::acquireLatestFrame(uint64_t& lastSeq,
                                    int& outWidth,
                                    int& outHeight,
                                    std::vector<uint8_t>& outY,
                                    std::vector<uint8_t>& outU,
                                    std::vector<uint8_t>& outV) {
    std::lock_guard<std::mutex> lk(frameMutex_);
    if (frameSeq_ == 0 || frameSeq_ == lastSeq || frameW_ < 16 || frameH_ < 16) {
        return false;
    }
    const std::size_t expectedY = static_cast<std::size_t>(frameW_) * static_cast<std::size_t>(frameH_);
    const std::size_t expectedUV = static_cast<std::size_t>(frameW_ / 2) * static_cast<std::size_t>(frameH_ / 2);
    if (bufY_.size() < expectedY || bufU_.size() < expectedUV || bufV_.size() < expectedUV) {
        return false;
    }
    lastSeq = frameSeq_;
    outWidth = frameW_;
    outHeight = frameH_;
    outY = bufY_;
    outU = bufU_;
    outV = bufV_;
    return true;
}

int RtspPlayer::avInterruptCallback(void* opaque) {
    auto* self = static_cast<RtspPlayer*>(opaque);
    if (!self) return 0;
    if (self->stopRequested_.load()) return 1;
    int64_t deadline = self->ioDeadlineMs_.load();
    if (deadline > 0 && steadyNowMs() > deadline) {
        return 1;
    }
    return 0;
}

void RtspPlayer::setStatus(bool connecting, bool connected, const std::string& status, const std::string& error) {
    std::lock_guard<std::mutex> lk(statsMutex_);
    stats_.connecting = connecting;
    stats_.connected = connected;
    stats_.statusText = status;
    stats_.errorText = error;
    if (!connected) {
        stats_.fps = 0.0f;
        stats_.kbps = 0.0f;
    }
}

void RtspPlayer::publishYuv420p(int width, int height,
                                const uint8_t* yData, int yStride,
                                const uint8_t* uData, int uStride,
                                const uint8_t* vData, int vStride) {
    if (width < 16 || height < 16 || (width & 1) || (height & 1)) return;
    if (!yData || !uData || !vData) return;
    if (yStride < width || uStride < (width / 2) || vStride < (width / 2)) return;

    const std::size_t ySize = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
    const int uvW = width / 2;
    const int uvH = height / 2;
    const std::size_t uvSize = static_cast<std::size_t>(uvW) * static_cast<std::size_t>(uvH);

    std::lock_guard<std::mutex> lk(frameMutex_);
    if (frameW_ != width || frameH_ != height ||
        bufY_.size() != ySize || bufU_.size() != uvSize || bufV_.size() != uvSize) {
        frameW_ = width;
        frameH_ = height;
        bufY_.resize(ySize);
        bufU_.resize(uvSize);
        bufV_.resize(uvSize);
    }

    if (yStride == width) {
        std::memcpy(bufY_.data(), yData, ySize);
    } else {
        for (int row = 0; row < height; ++row) {
            std::memcpy(bufY_.data() + static_cast<std::size_t>(row) * width,
                        yData + static_cast<std::size_t>(row) * yStride,
                        static_cast<std::size_t>(width));
        }
    }

    if (uStride == uvW) {
        std::memcpy(bufU_.data(), uData, uvSize);
    } else {
        for (int row = 0; row < uvH; ++row) {
            std::memcpy(bufU_.data() + static_cast<std::size_t>(row) * uvW,
                        uData + static_cast<std::size_t>(row) * uStride,
                        static_cast<std::size_t>(uvW));
        }
    }

    if (vStride == uvW) {
        std::memcpy(bufV_.data(), vData, uvSize);
    } else {
        for (int row = 0; row < uvH; ++row) {
            std::memcpy(bufV_.data() + static_cast<std::size_t>(row) * uvW,
                        vData + static_cast<std::size_t>(row) * vStride,
                        static_cast<std::size_t>(uvW));
        }
    }

    ++frameSeq_;
}

void RtspPlayer::workerLoop(std::string url,
                            RtspTransport transport,
                            DecoderMode decoderMode,
                            int maxOutWidth,
                            int maxOutHeight,
                            bool autoReconnect) {
    int attempt = 0;
    RtspTransport activeTransport = transport;
    sys_utils::logMsg("RTSP", "Iniciando stream: %s (transport=%s, mode=%s)",
                      intelbras::maskRtspPassword(url).c_str(),
                      activeTransport == RtspTransport::UDP ? "udp" : "tcp",
                      decoderMode == DecoderMode::HardwareNVTegra ? "nvtegra" : "sw");

    while (!stopRequested_.load()) {
        ++attempt;
        // Auto-fallback between TCP and UDP after 2 consecutive connection failures
        if (attempt == 3) {
            activeTransport = (activeTransport == RtspTransport::TCP) ? RtspTransport::UDP : RtspTransport::TCP;
            sys_utils::logMsg("RTSP", "Auto-fallback de transporte para %s",
                              activeTransport == RtspTransport::UDP ? "udp" : "tcp");
        }
        setStatus(true, false,
                  attempt == 1 ? "Conectando ao RTSP..." :
                  (attempt == 3 ? (std::string("Tentando auto-fallback RTSP ") + (activeTransport == RtspTransport::UDP ? "UDP" : "TCP") + "...") :
                                  ("Reconectando (" + std::to_string(attempt) + ")...")),
                  "");

        AVFormatContext* fmtCtx = avformat_alloc_context();
        if (!fmtCtx) {
            setStatus(false, false, "Erro de memoria", "Falha ao alocar AVFormatContext");
            break;
        }

        fmtCtx->interrupt_callback.callback = &RtspPlayer::avInterruptCallback;
        fmtCtx->interrupt_callback.opaque = this;

        AVDictionary* opts = nullptr;
        av_dict_set(&opts, "rtsp_transport", activeTransport == RtspTransport::UDP ? "udp" : "tcp", 0);
        av_dict_set(&opts, "timeout", "5000000", 0);
        av_dict_set(&opts, "rw_timeout", "5000000", 0);
        av_dict_set(&opts, "max_delay", "500000", 0);
        av_dict_set(&opts, "fflags", "nobuffer", 0);
        av_dict_set(&opts, "flags", "low_delay", 0);
        av_dict_set(&opts, "probesize", "524288", 0);
        av_dict_set(&opts, "analyzeduration", "1000000", 0);
        av_dict_set(&opts, "user_agent", "FNS-DVR/1.1", 0);

        ioDeadlineMs_.store(steadyNowMs() + 7000);
        int ret = avformat_open_input(&fmtCtx, url.c_str(), nullptr, &opts);
        av_dict_free(&opts);

        if (ret < 0) {
            // Note: avformat_open_input frees fmtCtx and sets it to NULL on failure.
            if (fmtCtx) {
                avformat_free_context(fmtCtx);
                fmtCtx = nullptr;
            }
            if (stopRequested_.load()) break;

            std::string err = avErrString(ret);
            sys_utils::logMsg("RTSP", "avformat_open_input falhou: %s (%d)", err.c_str(), ret);
            if (ret == AVERROR_EXIT) {
                err = "Timeout de conexao RTSP (tente alternar TCP/UDP com [Y])";
            } else if (err.find("401") != std::string::npos || err.find("Unauthorized") != std::string::npos) {
                err = "Credenciais RTSP invalidas (401 Unauthorized)";
            }
            setStatus(false, false, "Falha na conexao", err);
            if (!autoReconnect) break;

            int waitMs = std::min(5000, 1200 + attempt * 600);
            for (int t = 0; t < waitMs && !stopRequested_.load(); t += 100) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            continue;
        }

        ioDeadlineMs_.store(steadyNowMs() + 6000);
        ret = avformat_find_stream_info(fmtCtx, nullptr);
        if (ret < 0) {
            avformat_close_input(&fmtCtx);
            if (stopRequested_.load()) break;
            sys_utils::logMsg("RTSP", "avformat_find_stream_info falhou: %s", avErrString(ret).c_str());
            setStatus(false, false, "Erro no stream", "find_stream_info: " + avErrString(ret));
            if (!autoReconnect) break;
            for (int t = 0; t < 1500 && !stopRequested_.load(); t += 100) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            continue;
        }

        int videoStreamIdx = av_find_best_stream(fmtCtx, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
        if (videoStreamIdx < 0 || !fmtCtx->streams[videoStreamIdx] || !fmtCtx->streams[videoStreamIdx]->codecpar) {
            avformat_close_input(&fmtCtx);
            setStatus(false, false, "Sem video", "Nenhuma trilha de video encontrada no RTSP.");
            break;
        }

        AVStream* videoStream = fmtCtx->streams[videoStreamIdx];
        const AVCodec* codec = avcodec_find_decoder(videoStream->codecpar->codec_id);
        if (!codec) {
            const char* cname = avcodec_get_name(videoStream->codecpar->codec_id);
            std::string cnameStr = cname ? cname : "desconhecido";
            avformat_close_input(&fmtCtx);
            setStatus(false, false, "Codec nao suportado", "Codec: " + cnameStr);
            break;
        }

        AVCodecContext* codecCtx = avcodec_alloc_context3(codec);
        if (!codecCtx) {
            avformat_close_input(&fmtCtx);
            setStatus(false, false, "Erro de memoria", "avcodec_alloc_context3 falhou");
            break;
        }

        if (avcodec_parameters_to_context(codecCtx, videoStream->codecpar) < 0) {
            avcodec_free_context(&codecCtx);
            avformat_close_input(&fmtCtx);
            setStatus(false, false, "Erro no codec", "Falha ao copiar parametros do video");
            break;
        }

        codecCtx->flags |= AV_CODEC_FLAG_LOW_DELAY;
        codecCtx->flags2 |= AV_CODEC_FLAG2_FAST;
        // CRITICAL on Switch libnx: keep thread_count = 1 so libavcodec does NOT spawn
        // internal pthread workers with libnx's tiny ~128 KB default stack (causes instant crash!).
        // All decoding runs safely inside our 2 MB StackThread.
        codecCtx->thread_count = 1;
        codecCtx->thread_type = 0;

        // Optional Tegra X1 hardware acceleration via switch-ffmpeg NVTEGRA
        AVBufferRef* hwDeviceCtx = nullptr;
        HwFormatCtx hwFmtInfo{};
        bool hwActive = false;

        if (decoderMode == DecoderMode::HardwareNVTegra) {
            AVPixelFormat nvPixFmt = AV_PIX_FMT_NONE;
            for (int i = 0;; ++i) {
                const AVCodecHWConfig* cfg = avcodec_get_hw_config(codec, i);
                if (!cfg) break;
                if ((cfg->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX) &&
                    cfg->device_type == AV_HWDEVICE_TYPE_NVTEGRA) {
                    nvPixFmt = cfg->pix_fmt;
                    break;
                }
            }
            if (nvPixFmt != AV_PIX_FMT_NONE) {
                if (av_hwdevice_ctx_create(&hwDeviceCtx, AV_HWDEVICE_TYPE_NVTEGRA, nullptr, nullptr, 0) == 0 && hwDeviceCtx) {
                    hwFmtInfo.hwPixFmt = nvPixFmt;
                    codecCtx->opaque = &hwFmtInfo;
                    codecCtx->get_format = &getHwPixelFormat;
                    codecCtx->hw_device_ctx = av_buffer_ref(hwDeviceCtx);
                    hwActive = true;
                }
            }
        }

        ret = avcodec_open2(codecCtx, codec, nullptr);
        if (ret < 0 && hwActive) {
            av_buffer_unref(&codecCtx->hw_device_ctx);
            av_buffer_unref(&hwDeviceCtx);
            codecCtx->opaque = nullptr;
            codecCtx->get_format = nullptr;
            hwActive = false;
            ret = avcodec_open2(codecCtx, codec, nullptr);
        }

        if (ret < 0) {
            if (hwDeviceCtx) av_buffer_unref(&hwDeviceCtx);
            avcodec_free_context(&codecCtx);
            avformat_close_input(&fmtCtx);
            sys_utils::logMsg("RTSP", "avcodec_open2 falhou: %s", avErrString(ret).c_str());
            setStatus(false, false, "Erro no decoder", "avcodec_open2: " + avErrString(ret));
            break;
        }

        sys_utils::logMsg("RTSP", "Conectado! codec=%s %dx%d hw=%d",
                          codec->name ? codec->name : "video",
                          codecCtx->width, codecCtx->height, hwActive ? 1 : 0);

        {
            std::lock_guard<std::mutex> lk(statsMutex_);
            stats_.connecting = false;
            stats_.connected = true;
            stats_.usingHwAccel = hwActive;
            stats_.codecName = codec->name ? codec->name : "video";
            stats_.width = codecCtx->width;
            stats_.height = codecCtx->height;
            stats_.statusText = "Ao Vivo";
            stats_.errorText.clear();
        }
        attempt = 0;

        AVPacket* pkt = av_packet_alloc();
        AVFrame* frame = av_frame_alloc();
        AVFrame* swFrame = av_frame_alloc();
        AVFrame* scaledFrame = av_frame_alloc();

        if (!pkt || !frame || !swFrame || !scaledFrame) {
            if (scaledFrame) av_frame_free(&scaledFrame);
            if (swFrame) av_frame_free(&swFrame);
            if (frame) av_frame_free(&frame);
            if (pkt) av_packet_free(&pkt);
            if (hwDeviceCtx) av_buffer_unref(&hwDeviceCtx);
            avcodec_free_context(&codecCtx);
            avformat_close_input(&fmtCtx);
            setStatus(false, false, "Erro de memoria", "Falha ao alocar buffers de frame");
            break;
        }

        SwsContext* swsCtx = nullptr;
        int swsSrcW = 0, swsSrcH = 0, swsDstW = 0, swsDstH = 0;
        AVPixelFormat swsSrcFmt = AV_PIX_FMT_NONE;
        uint8_t* scaledBuf = nullptr;

        int framesInWindow = 0;
        int64_t bytesInWindow = 0;
        int64_t windowStartMs = steadyNowMs();
        bool loggedFirstFrame = false;

        while (!stopRequested_.load()) {
            ioDeadlineMs_.store(steadyNowMs() + 5000);
            ret = av_read_frame(fmtCtx, pkt);
            if (ret < 0) {
                if (!stopRequested_.load()) {
                    sys_utils::logMsg("RTSP", "av_read_frame parou: %s", avErrString(ret).c_str());
                    setStatus(false, false, "Sinal perdido",
                              ret == AVERROR_EOF ? "Stream encerrado" : avErrString(ret));
                }
                break;
            }

            if (pkt->stream_index != videoStreamIdx || pkt->size <= 0) {
                av_packet_unref(pkt);
                continue;
            }

            bytesInWindow += pkt->size;
            ret = avcodec_send_packet(codecCtx, pkt);
            av_packet_unref(pkt);

            if (ret < 0 && ret != AVERROR(EAGAIN) && ret != AVERROR_INVALIDDATA) {
                continue;
            }

            while (!stopRequested_.load()) {
                ret = avcodec_receive_frame(codecCtx, frame);
                if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF || ret < 0) {
                    break;
                }

                AVFrame* usable = frame;
                if (hwActive && frame->format == hwFmtInfo.hwPixFmt) {
                    av_frame_unref(swFrame);
                    if (av_hwframe_transfer_data(swFrame, frame, 0) == 0) {
                        usable = swFrame;
                    } else {
                        av_frame_unref(frame);
                        continue;
                    }
                }

                int srcW = usable->width;
                int srcH = usable->height;
                AVPixelFormat srcFmt = static_cast<AVPixelFormat>(usable->format);
                int dstW = 0, dstH = 0;
                computeTargetSize(srcW, srcH, maxOutWidth, maxOutHeight, dstW, dstH);

                if (dstW >= 16 && dstH >= 16 && srcFmt != AV_PIX_FMT_NONE && usable->data[0] != nullptr) {
                    bool isDirectYuv420 =
                        (srcFmt == AV_PIX_FMT_YUV420P || srcFmt == AV_PIX_FMT_YUVJ420P) &&
                        (dstW == srcW && dstH == srcH) &&
                        (usable->data[1] != nullptr && usable->data[2] != nullptr) &&
                        (usable->linesize[0] >= dstW && usable->linesize[1] >= (dstW / 2) && usable->linesize[2] >= (dstW / 2));

                    if (isDirectYuv420) {
                        publishYuv420p(dstW, dstH,
                                       usable->data[0], usable->linesize[0],
                                       usable->data[1], usable->linesize[1],
                                       usable->data[2], usable->linesize[2]);
                    } else {
                        if (!swsCtx || swsSrcW != srcW || swsSrcH != srcH ||
                            swsDstW != dstW || swsDstH != dstH || swsSrcFmt != srcFmt) {
                            if (swsCtx) {
                                sws_freeContext(swsCtx);
                                swsCtx = nullptr;
                            }
                            if (scaledBuf) {
                                av_free(scaledBuf);
                                scaledBuf = nullptr;
                            }
                            // Normalize deprecated YUVJ formats to standard YUV for swscale safety
                            AVPixelFormat safeSrcFmt = srcFmt;
                            if (safeSrcFmt == AV_PIX_FMT_YUVJ420P) safeSrcFmt = AV_PIX_FMT_YUV420P;
                            else if (safeSrcFmt == AV_PIX_FMT_YUVJ422P) safeSrcFmt = AV_PIX_FMT_YUV422P;
                            else if (safeSrcFmt == AV_PIX_FMT_YUVJ444P) safeSrcFmt = AV_PIX_FMT_YUV444P;

                            swsCtx = sws_getContext(srcW, srcH, safeSrcFmt,
                                                    dstW, dstH, AV_PIX_FMT_YUV420P,
                                                    SWS_FAST_BILINEAR, nullptr, nullptr, nullptr);
                            if (swsCtx) {
                                int numBytes = av_image_get_buffer_size(AV_PIX_FMT_YUV420P, dstW, dstH, 16);
                                if (numBytes > 0) {
                                    scaledBuf = static_cast<uint8_t*>(av_malloc(static_cast<std::size_t>(numBytes)));
                                    if (scaledBuf) {
                                        av_image_fill_arrays(scaledFrame->data, scaledFrame->linesize,
                                                             scaledBuf, AV_PIX_FMT_YUV420P, dstW, dstH, 16);
                                        swsSrcW = srcW;
                                        swsSrcH = srcH;
                                        swsDstW = dstW;
                                        swsDstH = dstH;
                                        swsSrcFmt = srcFmt;
                                    }
                                }
                            }
                        }
                        if (swsCtx && scaledBuf) {
                            sws_scale(swsCtx,
                                      usable->data, usable->linesize, 0, srcH,
                                      scaledFrame->data, scaledFrame->linesize);
                            publishYuv420p(dstW, dstH,
                                           scaledFrame->data[0], scaledFrame->linesize[0],
                                           scaledFrame->data[1], scaledFrame->linesize[1],
                                           scaledFrame->data[2], scaledFrame->linesize[2]);
                        }
                    }

                    if (!loggedFirstFrame) {
                        loggedFirstFrame = true;
                        sys_utils::logMsg("RTSP", "Primeiro frame decodificado: src=%dx%d fmt=%d -> dst=%dx%d",
                                          srcW, srcH, static_cast<int>(srcFmt), dstW, dstH);
                    }

                    ++framesInWindow;
                    int64_t nowMs = steadyNowMs();
                    int64_t dt = nowMs - windowStartMs;
                    if (dt >= 1000) {
                        float fps = static_cast<float>(framesInWindow) * 1000.0f / static_cast<float>(dt);
                        float kbps = (static_cast<float>(bytesInWindow) * 8.0f) / static_cast<float>(dt);
                        {
                            std::lock_guard<std::mutex> lk(statsMutex_);
                            stats_.width = srcW;
                            stats_.height = srcH;
                            stats_.fps = fps;
                            stats_.kbps = kbps;
                            stats_.connected = true;
                            stats_.connecting = false;
                        }
                        framesInWindow = 0;
                        bytesInWindow = 0;
                        windowStartMs = nowMs;
                    }
                }

                av_frame_unref(frame);
            }
        }

        if (swsCtx) sws_freeContext(swsCtx);
        if (scaledBuf) av_free(scaledBuf);
        av_frame_free(&scaledFrame);
        av_frame_free(&swFrame);
        av_frame_free(&frame);
        av_packet_free(&pkt);
        if (hwDeviceCtx) av_buffer_unref(&hwDeviceCtx);
        avcodec_free_context(&codecCtx);
        avformat_close_input(&fmtCtx);

        if (stopRequested_.load() || !autoReconnect) {
            break;
        }
        for (int t = 0; t < 1500 && !stopRequested_.load(); t += 100) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }

    ioDeadlineMs_.store(0);
    running_.store(false);
}
