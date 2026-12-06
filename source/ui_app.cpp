#include "ui_app.hpp"
#include "config_store.hpp"
#include "intelbras.hpp"
#include "swkbd_helper.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <netinet/in.h>
#include <sys/socket.h>

namespace {

constexpr int kScreenW = 1280;
constexpr int kScreenH = 720;

// OLED-friendly high-contrast color palette
constexpr SDL_Color kColBlack      = {0, 0, 0, 255};
constexpr SDL_Color kColPanel      = {14, 19, 28, 255};
constexpr SDL_Color kColCard       = {20, 27, 39, 255};
constexpr SDL_Color kColCardSel    = {24, 39, 58, 255};
constexpr SDL_Color kColBorder     = {42, 56, 76, 255};
constexpr SDL_Color kColCyan       = {0, 212, 255, 255};
constexpr SDL_Color kColGreen      = {16, 185, 129, 255};
constexpr SDL_Color kColAmber      = {245, 158, 11, 255};
constexpr SDL_Color kColIndigo     = {99, 102, 241, 255};
constexpr SDL_Color kColRed        = {239, 68, 68, 255};
constexpr SDL_Color kColWhite      = {245, 248, 252, 255};
constexpr SDL_Color kColMuted      = {148, 163, 184, 255};
constexpr SDL_Color kColHudBg      = {0, 0, 0, 195};
constexpr SDL_Color kColOverlay    = {8, 12, 18, 232};

int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

std::string truncateWithEllipsis(const std::string& s, std::size_t maxChars) {
    if (s.size() <= maxChars) return s;
    if (maxChars <= 3) return s.substr(0, maxChars);
    return s.substr(0, maxChars - 3) + "...";
}

bool pointInRect(int px, int py, const SDL_Rect& r) {
    return px >= r.x && px <= (r.x + r.w) && py >= r.y && py <= (r.y + r.h);
}

float applyDeadzone(float raw, float deadzone) {
    float a = std::fabs(raw);
    if (a < deadzone) return 0.0f;
    float scaled = (a - deadzone) / (1.0f - deadzone);
    if (scaled > 1.0f) scaled = 1.0f;
    float curved = 0.25f + 0.65f * (scaled * scaled);
    return (raw < 0.0f) ? -curved : curved;
}

} // namespace

void UiApp::VideoSurface::resetTexture() {
    if (texture) {
        SDL_DestroyTexture(texture);
        texture = nullptr;
    }
    texW = 0;
    texH = 0;
    lastSeq = 0;
}

void UiApp::VideoSurface::stopAndReset() {
    if (player) {
        player->stop();
        player.reset();
    }
    resetTexture();
    cameraIndex = -1;
}

UiApp::~UiApp() {
    shutdown();
}

bool UiApp::init() {
    isAppletMode_ = sys_utils::isAppletMode();
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "1");

    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_TIMER) < 0) {
        sys_utils::logMsg("ERR", "SDL_Init falhou: %s", SDL_GetError());
        return false;
    }
    if (TTF_Init() < 0) {
        sys_utils::logMsg("ERR", "TTF_Init falhou: %s", TTF_GetError());
        SDL_Quit();
        return false;
    }

    window_ = SDL_CreateWindow("FNS DVR",
                               SDL_WINDOWPOS_CENTERED,
                               SDL_WINDOWPOS_CENTERED,
                               kScreenW, kScreenH, 0);
    if (!window_) {
        sys_utils::logMsg("ERR", "SDL_CreateWindow falhou: %s", SDL_GetError());
        return false;
    }

    renderer_ = SDL_CreateRenderer(window_, -1,
                                   SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    if (!renderer_) {
        renderer_ = SDL_CreateRenderer(window_, -1, SDL_RENDERER_SOFTWARE);
    }
    if (!renderer_) {
        sys_utils::logMsg("ERR", "SDL_CreateRenderer falhou: %s", SDL_GetError());
        return false;
    }
    SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);

    PlFontData stdFont{};
    if (R_SUCCEEDED(plGetSharedFontByType(&stdFont, PlSharedFontType_Standard))) {
        fontTitle_ = TTF_OpenFontRW(SDL_RWFromConstMem(stdFont.address, static_cast<int>(stdFont.size)), 1, 26);
        fontMed_   = TTF_OpenFontRW(SDL_RWFromConstMem(stdFont.address, static_cast<int>(stdFont.size)), 1, 19);
        fontSmall_ = TTF_OpenFontRW(SDL_RWFromConstMem(stdFont.address, static_cast<int>(stdFont.size)), 1, 15);
    }

    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    padInitializeDefault(&pad_);
    hidInitializeTouchScreen();

    startPtzWorker();

    config_store::load(settings_, cameras_);
    updateLocalIp();

    int readyCount = 0;
    for (const auto& c : cameras_) {
        if (!c.mainRtspUrl.empty() || !c.subRtspUrl.empty()) ++readyCount;
    }

    // Schedule auto-open on frame 2 (after EGL/SDL renders cleanly)
    if (readyCount > 0 && settings_.autoOpenOnStart) {
        pendingAutoOpen_ = true;
    } else if (cameras_.empty() && wifiConnected_) {
        showToast("Configurando cameras automaticamente na rede local...", false, 4500);
        startOnvifScan(true);
    } else if (cameras_.empty()) {
        showToast("Conecte o Wi-Fi e pressione [Y] para configuracao automatica.", true, 5000);
    }

    // Check GitHub Releases automatically if repository is configured
    if (wifiConnected_ && !settings_.githubRepo.empty()) {
        startUpdateCheck(settings_.autoUpdateOnStart, true);
    }

    initialized_ = true;
    sys_utils::logMsg("INFO", "UiApp::init concluido (%zu cameras, wifi=%d, repo='%s')",
                      cameras_.size(), wifiConnected_ ? 1 : 0, settings_.githubRepo.c_str());
    return true;
}

void UiApp::shutdown() {
    if (!initialized_ && !window_ && !renderer_) return;
    initialized_ = false;

    scanCancel_.store(true);
    scanThread_.join();

    updateCancel_.store(true);
    updateThread_.join();

    stopPtzWorker();
    stopAllStreams();
    clearTextCache();

    if (fontTitle_) { TTF_CloseFont(fontTitle_); fontTitle_ = nullptr; }
    if (fontMed_)   { TTF_CloseFont(fontMed_);   fontMed_ = nullptr; }
    if (fontSmall_) { TTF_CloseFont(fontSmall_); fontSmall_ = nullptr; }

    if (renderer_) { SDL_DestroyRenderer(renderer_); renderer_ = nullptr; }
    if (window_)   { SDL_DestroyWindow(window_);     window_ = nullptr; }

    TTF_Quit();
    SDL_Quit();
}

void UiApp::startPtzWorker() {
    ptzWorkerExit_ = false;
    ptzHasPending_ = false;
    ptzWorker_.start(512 * 1024, [this]() {
        while (true) {
            PtzCommand cmd;
            {
                std::unique_lock<std::mutex> lk(ptzMutex_);
                ptzCv_.wait(lk, [this]() { return ptzWorkerExit_ || ptzHasPending_; });
                if (ptzWorkerExit_) break;
                cmd = ptzPendingCmd_;
                ptzHasPending_ = false;
            }

            if (cmd.ptzXaddr.empty() || cmd.profileToken.empty()) continue;

            if (cmd.type == PtzCmdType::Stop) {
                onvif::ptzStop(cmd.ptzXaddr, cmd.profileToken, cmd.username, cmd.password);
            } else if (cmd.type == PtzCmdType::Home) {
                onvif::ptzGotoHome(cmd.ptzXaddr, cmd.profileToken, cmd.username, cmd.password);
            } else if (cmd.type == PtzCmdType::Move) {
                if (cmd.useRelative) {
                    onvif::ptzRelativeMove(cmd.ptzXaddr, cmd.profileToken,
                                           cmd.username, cmd.password,
                                           cmd.pan * 0.12f, cmd.tilt * 0.12f, cmd.zoom * 0.08f);
                } else {
                    auto r = onvif::ptzContinuousMove(cmd.ptzXaddr, cmd.profileToken,
                                                      cmd.username, cmd.password,
                                                      cmd.pan, cmd.tilt, cmd.zoom);
                    if (r == onvif::PtzResult::NotSupported) {
                        ptzMarkRelativeCamIdx_.store(cmd.cameraIndex);
                        onvif::ptzRelativeMove(cmd.ptzXaddr, cmd.profileToken,
                                               cmd.username, cmd.password,
                                               cmd.pan * 0.12f, cmd.tilt * 0.12f, cmd.zoom * 0.08f);
                    }
                }
            }
        }
    });
}

void UiApp::stopPtzWorker() {
    {
        std::lock_guard<std::mutex> lk(ptzMutex_);
        ptzWorkerExit_ = true;
    }
    ptzCv_.notify_all();
    ptzWorker_.join();
}

bool UiApp::activeCameraHasPtz() const {
    if (activeCamIndex_ < 0 || activeCamIndex_ >= static_cast<int>(cameras_.size())) return false;
    const auto& cam = cameras_[activeCamIndex_];
    return (cam.ptzSupported || !cam.ptzXaddr.empty()) && !cam.ptzXaddr.empty() && !cam.ptzProfileToken.empty();
}

void UiApp::enqueuePtzCommand(PtzCmdType type, float pan, float tilt, float zoom) {
    if (!activeCameraHasPtz()) return;
    const auto& cam = cameras_[activeCamIndex_];

    PtzCommand cmd;
    cmd.type = type;
    cmd.cameraIndex = activeCamIndex_;
    cmd.ptzXaddr = cam.ptzXaddr;
    cmd.profileToken = cam.ptzProfileToken;
    cmd.username = cam.username.empty() ? settings_.defaultUser : cam.username;
    cmd.password = cam.password.empty() ? settings_.defaultPass : cam.password;
    cmd.useRelative = cam.ptzUseRelative;
    cmd.pan = pan;
    cmd.tilt = tilt;
    cmd.zoom = zoom;

    {
        std::lock_guard<std::mutex> lk(ptzMutex_);
        ptzPendingCmd_ = std::move(cmd);
        ptzHasPending_ = true;
    }
    ptzCv_.notify_one();
}

void UiApp::clearTextCache() {
    for (auto& kv : textCache_) {
        if (kv.second.tex) {
            SDL_DestroyTexture(kv.second.tex);
        }
    }
    textCache_.clear();
}

void UiApp::drawRect(int x, int y, int w, int h, SDL_Color c) {
    SDL_SetRenderDrawColor(renderer_, c.r, c.g, c.b, c.a);
    SDL_Rect r{x, y, w, h};
    SDL_RenderFillRect(renderer_, &r);
}

void UiApp::drawOutline(int x, int y, int w, int h, SDL_Color c, int thickness) {
    SDL_SetRenderDrawColor(renderer_, c.r, c.g, c.b, c.a);
    for (int i = 0; i < thickness; ++i) {
        SDL_Rect r{x + i, y + i, w - 2 * i, h - 2 * i};
        SDL_RenderDrawRect(renderer_, &r);
    }
}

void UiApp::drawText(TTF_Font* font, const std::string& text, int x, int y, SDL_Color color, int maxWidth) {
    if (!font || text.empty()) return;

    if (textCache_.size() > 240) {
        clearTextCache();
    }

    char keyPrefix[64];
    std::snprintf(keyPrefix, sizeof(keyPrefix), "%p|%u,%u,%u|",
                  static_cast<void*>(font), color.r, color.g, color.b);
    std::string key = std::string(keyPrefix) + text;

    CachedText entry;
    auto it = textCache_.find(key);
    if (it != textCache_.end()) {
        entry = it->second;
    } else {
        SDL_Surface* surf = TTF_RenderUTF8_Blended(font, text.c_str(), color);
        if (!surf) return;
        entry.tex = SDL_CreateTextureFromSurface(renderer_, surf);
        entry.w = surf->w;
        entry.h = surf->h;
        SDL_FreeSurface(surf);
        if (!entry.tex) return;
        textCache_[key] = entry;
    }

    SDL_Rect src{0, 0, entry.w, entry.h};
    SDL_Rect dst{x, y, entry.w, entry.h};
    if (maxWidth > 0 && dst.w > maxWidth) {
        src.w = maxWidth;
        dst.w = maxWidth;
    }
    SDL_RenderCopy(renderer_, entry.tex, &src, &dst);
}

int UiApp::measureTextWidth(TTF_Font* font, const std::string& text) {
    if (!font || text.empty()) return 0;
    int w = 0, h = 0;
    TTF_SizeUTF8(font, text.c_str(), &w, &h);
    return w;
}

void UiApp::showToast(const std::string& msg, bool isError, int durationMs) {
    toastMsg_ = msg;
    toastError_ = isError;
    toastUntilMs_ = nowMs() + durationMs;
}

void UiApp::updateLocalIp() {
    u32 ip = 0;
    Result rc = nifmGetCurrentIpAddress(&ip);
    if (R_SUCCEEDED(rc) && ip != 0) {
        struct in_addr addr{};
        addr.s_addr = ip;
        char buf[INET_ADDRSTRLEN] = {};
        inet_ntop(AF_INET, &addr, buf, sizeof(buf));
        localIpStr_ = std::string(buf);
        wifiConnected_ = true;
    } else {
        localIpStr_ = "Sem Wi-Fi";
        wifiConnected_ = false;
    }
    lastIpCheckMs_ = nowMs();
}

void UiApp::renderVideoSurface(VideoSurface& surf, const SDL_Rect& dstArea, bool stretchToFill) {
    if (!surf.player) return;

    int fw = 0, fh = 0;
    if (surf.player->acquireLatestFrame(surf.lastSeq, fw, fh, surf.yBuf, surf.uBuf, surf.vBuf)) {
        if (fw >= 16 && fh >= 16 && (fw % 2 == 0) && (fh % 2 == 0)) {
            if (!surf.texture || surf.texW != fw || surf.texH != fh) {
                if (surf.texture) {
                    SDL_DestroyTexture(surf.texture);
                    surf.texture = nullptr;
                }
                surf.texture = SDL_CreateTexture(renderer_,
                                                 SDL_PIXELFORMAT_IYUV,
                                                 SDL_TEXTUREACCESS_STREAMING,
                                                 fw, fh);
                if (!surf.texture) {
                    sys_utils::logMsg("ERR", "SDL_CreateTexture(IYUV %dx%d) falhou: %s", fw, fh, SDL_GetError());
                    surf.texW = 0;
                    surf.texH = 0;
                } else {
                    surf.texW = fw;
                    surf.texH = fh;
                }
            }
            const std::size_t needY = static_cast<std::size_t>(fw) * static_cast<std::size_t>(fh);
            const std::size_t needUV = static_cast<std::size_t>(fw / 2) * static_cast<std::size_t>(fh / 2);
            if (surf.texture && surf.yBuf.size() >= needY && surf.uBuf.size() >= needUV && surf.vBuf.size() >= needUV) {
                SDL_UpdateYUVTexture(surf.texture, nullptr,
                                     surf.yBuf.data(), fw,
                                     surf.uBuf.data(), fw / 2,
                                     surf.vBuf.data(), fw / 2);
            }
        }
    }

    if (surf.texture && surf.texW > 0 && surf.texH > 0) {
        SDL_Rect dst = dstArea;
        if (!stretchToFill) {
            double scaleX = static_cast<double>(dstArea.w) / static_cast<double>(surf.texW);
            double scaleY = static_cast<double>(dstArea.h) / static_cast<double>(surf.texH);
            double scale = std::min(scaleX, scaleY);
            dst.w = static_cast<int>(surf.texW * scale);
            dst.h = static_cast<int>(surf.texH * scale);
            dst.x = dstArea.x + (dstArea.w - dst.w) / 2;
            dst.y = dstArea.y + (dstArea.h - dst.h) / 2;
        }
        SDL_RenderCopy(renderer_, surf.texture, nullptr, &dst);
    }
}

void UiApp::renderPtzIndicator() {
    if (!activeCameraHasPtz()) return;
    if (!ptzMoving_ && nowMs() > ptzHudUntilMs_) return;

    const int boxW = 148;
    const int boxH = 118;
    const int x = kScreenW - boxW - 22;
    const int y = kScreenH - boxH - 64;

    drawRect(x, y, boxW, boxH, kColOverlay);
    drawOutline(x, y, boxW, boxH, ptzMoving_ ? kColCyan : kColBorder, 2);

    drawText(fontSmall_, "PTZ ANALOGICO", x + 18, y + 8, kColCyan);

    SDL_Color colUp    = (ptzLastTilt_ > 0.15f)  ? kColCyan : kColMuted;
    SDL_Color colDown  = (ptzLastTilt_ < -0.15f) ? kColCyan : kColMuted;
    SDL_Color colLeft  = (ptzLastPan_ < -0.15f)  ? kColCyan : kColMuted;
    SDL_Color colRight = (ptzLastPan_ > 0.15f)   ? kColCyan : kColMuted;

    drawText(fontMed_, "^", x + 68, y + 28, colUp);
    drawText(fontMed_, "v", x + 68, y + 66, colDown);
    drawText(fontMed_, "<", x + 36, y + 47, colLeft);
    drawText(fontMed_, ">", x + 98, y + 47, colRight);
    drawRect(x + 67, y + 54, 14, 14, ptzMoving_ ? kColGreen : kColBorder);

    if (ptzLastZoom_ > 0.1f) {
        drawText(fontSmall_, "ZOOM +", x + 46, y + 92, kColGreen);
    } else if (ptzLastZoom_ < -0.1f) {
        drawText(fontSmall_, "ZOOM -", x + 46, y + 92, kColAmber);
    } else {
        drawText(fontSmall_, "[R3] Centro", x + 32, y + 92, kColMuted);
    }
}

void UiApp::renderUpdateOverlay() {
    if (!updateDownloading_.load()) return;

    const int boxW = 680;
    const int boxH = 160;
    const int x = (kScreenW - boxW) / 2;
    const int y = (kScreenH - boxH) / 2;

    drawRect(0, 0, kScreenW, kScreenH, {0, 0, 0, 170});
    drawRect(x, y, boxW, boxH, kColOverlay);
    drawOutline(x, y, boxW, boxH, kColCyan, 2);

    drawText(fontTitle_, "Atualizando FNS DVR via GitHub", x + 28, y + 20, kColCyan);

    std::string status;
    {
        std::lock_guard<std::mutex> lk(updateMutex_);
        status = updateStatusText_;
    }
    drawText(fontMed_, status, x + 28, y + 64, kColWhite, boxW - 56);

    int pct = std::max(0, std::min(100, updateProgressPct_.load()));
    int barX = x + 28;
    int barY = y + 106;
    int barW = boxW - 56;
    int barH = 22;
    drawRect(barX, barY, barW, barH, kColCard);
    drawOutline(barX, barY, barW, barH, kColBorder, 1);
    if (pct > 0) {
        drawRect(barX + 2, barY + 2, (barW - 4) * pct / 100, barH - 4, kColGreen);
    }
}

void UiApp::stopAllStreams() {
    singleSurface_.stopAndReset();
    for (auto& tile : quadSurfaces_) {
        tile.stopAndReset();
    }
    activeCamIndex_ = -1;
}

void UiApp::autoOpenReadyCameras() {
    int firstReady = -1;
    int readyCount = 0;
    for (int i = 0; i < static_cast<int>(cameras_.size()); ++i) {
        if (!cameras_[i].mainRtspUrl.empty() || !cameras_[i].subRtspUrl.empty()) {
            if (firstReady < 0) firstReady = i;
            ++readyCount;
        }
    }
    if (readyCount == 1 && firstReady >= 0) {
        selectedIndex_ = firstReady;
        openFullscreen(firstReady);
    } else if (readyCount >= 2) {
        // In Applet mode with limited RAM, open first camera fullscreen safely instead of 4 concurrent streams
        if (isAppletMode_) {
            selectedIndex_ = firstReady;
            openFullscreen(firstReady);
        } else {
            openQuadGrid(0);
        }
    }
}

void UiApp::openFullscreen(int camIndex) {
    if (camIndex < 0 || camIndex >= static_cast<int>(cameras_.size())) return;

    const auto& cam = cameras_[camIndex];
    if (cam.mainRtspUrl.empty() && cam.subRtspUrl.empty() && !cam.xaddr.empty()) {
        resolveCameraCredentialsAndOpen(camIndex);
        return;
    }

    sys_utils::logMsg("UI", "Abrindo Fullscreen camIndex=%d (%s)", camIndex, cam.name.c_str());

    stopAllStreams();
    activeCamIndex_ = camIndex;
    activeSubStream_ = false;
    mode_ = ViewMode::Fullscreen;
    hudVisibleUntilMs_ = nowMs() + 5000;
    ptzMoving_ = false;
    ptzLastPan_ = 0.0f;
    ptzLastTilt_ = 0.0f;
    ptzLastZoom_ = 0.0f;
    if (activeCameraHasPtz()) {
        ptzHudUntilMs_ = nowMs() + 4500;
    }
    restartActiveFullscreenStream();
}

void UiApp::restartActiveFullscreenStream() {
    if (activeCamIndex_ < 0 || activeCamIndex_ >= static_cast<int>(cameras_.size())) return;

    const auto& cam = cameras_[activeCamIndex_];
    std::string url = cam.activeUrl(activeSubStream_);
    if (url.empty()) {
        showToast("URL RTSP vazia para esta camera.", true);
        return;
    }

    singleSurface_.stopAndReset();
    singleSurface_.cameraIndex = activeCamIndex_;
    singleSurface_.player = std::make_unique<RtspPlayer>();
    singleSurface_.player->start(url,
                                 settings_.transport,
                                 settings_.decoderMode,
                                 kScreenW, kScreenH,
                                 settings_.autoReconnect,
                                 1);
}

void UiApp::openQuadGrid(int startPage) {
    if (cameras_.empty()) {
        showToast("Adicione ou busque cameras antes de abrir a Grade 2x2.", true);
        return;
    }

    int totalPages = (static_cast<int>(cameras_.size()) + 3) / 4;
    if (startPage < 0) startPage = 0;
    if (startPage >= totalPages) startPage = totalPages - 1;

    stopAllStreams();
    quadPage_ = startPage;
    quadSelectedTile_ = 0;
    mode_ = ViewMode::QuadGrid;

    int tileMaxW = isAppletMode_ ? 480 : (kScreenW / 2);
    int tileMaxH = isAppletMode_ ? 270 : (kScreenH / 2);

    int baseIdx = quadPage_ * 4;
    for (int i = 0; i < 4; ++i) {
        int idx = baseIdx + i;
        if (idx >= static_cast<int>(cameras_.size())) continue;
        const auto& cam = cameras_[idx];
        std::string url = cam.activeUrl(settings_.preferSubStreamInGrid || isAppletMode_);
        if (url.empty()) continue;

        quadSurfaces_[i].cameraIndex = idx;
        quadSurfaces_[i].player = std::make_unique<RtspPlayer>();
        quadSurfaces_[i].player->start(url,
                                       settings_.transport,
                                       settings_.decoderMode,
                                       tileMaxW, tileMaxH,
                                       settings_.autoReconnect,
                                       1);
    }
}

void UiApp::startOnvifScan(bool autoOpenWhenDone) {
    if (scanning_.load()) {
        showToast("Busca automatica ja em andamento...", false, 2000);
        return;
    }
    if (!wifiConnected_) {
        updateLocalIp();
        if (!wifiConnected_) {
            showToast("Sem conexao Wi-Fi no Switch. Conecte-se a rede local.", true);
            return;
        }
    }

    scanThread_.join();

    scanAutoOpen_ = autoOpenWhenDone;
    scanning_.store(true);
    scanCancel_.store(false);
    {
        std::lock_guard<std::mutex> lk(scanMutex_);
        scanProgressText_ = "Etapa 1/3: Buscando cameras ONVIF (WS-Discovery)...";
        scanDoneReady_ = false;
        scanResults_.clear();
        scanSummaryMsg_.clear();
    }

    std::string defUser = settings_.defaultUser;
    std::string defPass = settings_.defaultPass;
    std::string myIp = localIpStr_;

    bool started = scanThread_.start(512 * 1024, [this, defUser, defPass, myIp]() {
        auto devices = onvif::discoverDevices(2200, &scanCancel_);

        if (!scanCancel_.load() && !myIp.empty() && myIp != "Sem Wi-Fi") {
            auto extra = onvif::discoverSubnetDevices(
                myIp, devices, &scanCancel_,
                [this](const std::string& msg) {
                    std::lock_guard<std::mutex> lk(scanMutex_);
                    scanProgressText_ = "Etapa 2/3: " + msg;
                });
            for (auto& d : extra) {
                devices.push_back(std::move(d));
            }
        }

        std::vector<CameraEntry> discoveredEntries;
        int readyDevices = 0;
        int ptzCount = 0;
        int authPendingCount = 0;

        for (std::size_t i = 0; i < devices.size(); ++i) {
            if (scanCancel_.load()) break;
            const auto& dev = devices[i];
            {
                std::lock_guard<std::mutex> lk(scanMutex_);
                scanProgressText_ = "Etapa 3/3: Configurando (" + std::to_string(i + 1) + "/" +
                                    std::to_string(devices.size()) + "): " + dev.ip + "...";
            }

            auto res = onvif::autoResolveDevice(dev, defUser, defPass);
            if (!res.ok && !res.authFailed && dev.xaddr.empty()) {
                continue;
            }

            auto built = onvif::buildCameraEntries(dev, res);
            if (res.ok) {
                ++readyDevices;
                for (const auto& c : built) {
                    if (c.ptzSupported) ++ptzCount;
                }
            } else {
                ++authPendingCount;
            }

            for (auto& c : built) {
                discoveredEntries.push_back(std::move(c));
            }
        }

        std::lock_guard<std::mutex> lk(scanMutex_);
        scanResults_ = std::move(discoveredEntries);
        if (scanResults_.empty()) {
            scanSummaryMsg_ = "Nenhuma camera encontrada automaticamente. Use [X] DVR Intelbras ou [L] RTSP.";
        } else {
            scanSummaryMsg_ = "Configuradas " + std::to_string(scanResults_.size()) + " camera(s) (" +
                              std::to_string(readyDevices) + " pronta(s)";
            if (ptzCount > 0) {
                scanSummaryMsg_ += ", " + std::to_string(ptzCount) + " rotativa(s) PTZ";
            }
            if (authPendingCount > 0) {
                scanSummaryMsg_ += ", " + std::to_string(authPendingCount) + " aguardando senha";
            }
            scanSummaryMsg_ += ").";
        }
        scanDoneReady_ = true;
        scanning_.store(false);
    });

    if (!started) {
        scanning_.store(false);
        showToast("Falha ao iniciar busca ONVIF.", true);
    }
}

void UiApp::startUpdateCheck(bool autoInstallIfAvailable, bool silentIfUpToDate) {
    if (updateBusy_.load()) {
        if (!silentIfUpToDate) showToast("Verificacao de atualizacao ja em andamento...", false, 2000);
        return;
    }
    if (settings_.githubRepo.empty()) {
        if (!silentIfUpToDate) {
            showToast("Configure o repositorio GitHub em [-] Config/GitHub (ex: usuario/fns-dvr).", true, 4500);
        }
        return;
    }
    if (!wifiConnected_) {
        updateLocalIp();
        if (!wifiConnected_) {
            if (!silentIfUpToDate) showToast("Sem Wi-Fi para verificar atualizacoes no GitHub.", true);
            return;
        }
    }

    updateThread_.join();
    updateBusy_.store(true);
    updateCancel_.store(false);
    updateAutoInstall_ = autoInstallIfAvailable;
    updateSilentIfUpToDate_ = silentIfUpToDate;
    {
        std::lock_guard<std::mutex> lk(updateMutex_);
        updateCheckReady_ = false;
        updateInstallReady_ = false;
    }

    std::string repo = settings_.githubRepo;
    bool ok = updateThread_.start(512 * 1024, [this, repo]() {
        auto info = github_updater::checkLatestRelease(repo, APP_VERSION);
        {
            std::lock_guard<std::mutex> lk(updateMutex_);
            latestRelease_ = std::move(info);
            updateCheckReady_ = true;
        }
        updateBusy_.store(false);
    });

    if (!ok) {
        updateBusy_.store(false);
    }
}

void UiApp::startUpdateDownload(const std::string& downloadUrl, const std::string& versionTag) {
    if (updateBusy_.load() || downloadUrl.empty()) return;

    stopAllStreams();
    mode_ = ViewMode::Browser;

    updateThread_.join();
    updateBusy_.store(true);
    updateDownloading_.store(true);
    updateCancel_.store(false);
    updateProgressPct_.store(0);
    {
        std::lock_guard<std::mutex> lk(updateMutex_);
        updateStatusText_ = "Baixando versao " + versionTag + " do GitHub...";
        updateInstallReady_ = false;
        updateInstallSuccess_ = false;
        updateInstallMsg_.clear();
    }

    bool ok = updateThread_.start(512 * 1024, [this, downloadUrl, versionTag]() {
        std::string err;
        bool installed = github_updater::downloadAndInstall(
            downloadUrl,
            github_updater::kInstalledNroPath,
            err,
            [this, versionTag](int pct, int64_t dlNow, int64_t dlTotal) {
                updateProgressPct_.store(pct);
                char buf[160];
                if (dlTotal > 0) {
                    std::snprintf(buf, sizeof(buf), "Baixando %s: %d%% (%.1f / %.1f MB)",
                                  versionTag.c_str(), pct,
                                  static_cast<double>(dlNow) / (1024.0 * 1024.0),
                                  static_cast<double>(dlTotal) / (1024.0 * 1024.0));
                } else {
                    std::snprintf(buf, sizeof(buf), "Baixando %s: %.1f MB...",
                                  versionTag.c_str(),
                                  static_cast<double>(dlNow) / (1024.0 * 1024.0));
                }
                std::lock_guard<std::mutex> lk(updateMutex_);
                updateStatusText_ = buf;
            },
            &updateCancel_);

        {
            std::lock_guard<std::mutex> lk(updateMutex_);
            updateInstallSuccess_ = installed;
            updateInstallMsg_ = installed
                                    ? ("FNS DVR " + versionTag + " instalado! Reiniciando...")
                                    : ("Falha na atualizacao: " + err);
            updateInstallReady_ = true;
        }
        updateDownloading_.store(false);
        updateBusy_.store(false);
    });

    if (!ok) {
        updateDownloading_.store(false);
        updateBusy_.store(false);
        showToast("Falha ao iniciar download da atualizacao.", true);
    }
}

void UiApp::pollAsyncTasks() {
    int relIdx = ptzMarkRelativeCamIdx_.exchange(-1);
    if (relIdx >= 0 && relIdx < static_cast<int>(cameras_.size())) {
        if (!cameras_[relIdx].ptzUseRelative) {
            cameras_[relIdx].ptzUseRelative = true;
            config_store::save(settings_, cameras_);
        }
    }

    // 1. Poll ONVIF/Subnet scan results
    {
        bool hasResults = false;
        std::vector<CameraEntry> results;
        std::string summary;

        {
            std::lock_guard<std::mutex> lk(scanMutex_);
            if (scanDoneReady_) {
                hasResults = true;
                results = std::move(scanResults_);
                summary = scanSummaryMsg_;
                scanDoneReady_ = false;
            }
        }

        if (hasResults) {
            scanThread_.join();
            int addedOrUpdated = 0;
            int readyInScan = 0;
            for (const auto& entry : results) {
                if (!entry.mainRtspUrl.empty() || !entry.subRtspUrl.empty()) {
                    ++readyInScan;
                }
                auto it = std::find_if(cameras_.begin(), cameras_.end(), [&](const CameraEntry& c) {
                    return c.id == entry.id;
                });
                if (it != cameras_.end()) {
                    *it = entry;
                } else {
                    cameras_.push_back(entry);
                }
                ++addedOrUpdated;
            }
            if (addedOrUpdated > 0) {
                config_store::save(settings_, cameras_);
            }
            showToast(summary, results.empty(), 4500);

            if (scanAutoOpen_ && readyInScan > 0 && mode_ == ViewMode::Browser && !updateDownloading_.load()) {
                autoOpenReadyCameras();
            }
            scanAutoOpen_ = false;
        }
    }

    // 2. Poll GitHub Release check result
    {
        bool checkDone = false;
        github_updater::ReleaseInfo rel;
        {
            std::lock_guard<std::mutex> lk(updateMutex_);
            if (updateCheckReady_) {
                checkDone = true;
                rel = latestRelease_;
                updateCheckReady_ = false;
            }
        }

        if (checkDone) {
            updateThread_.join();
            if (!rel.ok) {
                if (!updateSilentIfUpToDate_) {
                    showToast(rel.errorMessage, true, 4000);
                }
            } else if (rel.updateAvailable) {
                if (updateAutoInstall_) {
                    showToast("Nova versao " + rel.latestVersion + " encontrada! Atualizando automaticamente...", false, 3000);
                    startUpdateDownload(rel.downloadUrl, rel.latestVersion);
                } else {
                    showToast("Nova versao " + rel.latestVersion + " disponivel! Pressione [R3] na lista para atualizar.", false, 6000);
                }
            } else if (!updateSilentIfUpToDate_) {
                showToast("FNS DVR ja esta na ultima versao (v" APP_VERSION ").", false, 3000);
            }
        }
    }

    // 3. Poll GitHub Update install result
    {
        bool installDone = false;
        bool success = false;
        std::string msg;
        {
            std::lock_guard<std::mutex> lk(updateMutex_);
            if (updateInstallReady_) {
                installDone = true;
                success = updateInstallSuccess_;
                msg = updateInstallMsg_;
                updateInstallReady_ = false;
            }
        }

        if (installDone) {
            updateThread_.join();
            showToast(msg, !success, 4000);
            if (success) {
                if (envHasNextLoad()) {
                    envSetNextLoad(github_updater::kInstalledNroPath,
                                   "\"sdmc:/switch/fns-dvr/fns-dvr.nro\"");
                }
                exitRequested_ = true;
            }
        }
    }
}

void UiApp::resolveCameraCredentialsAndOpen(int camIndex) {
    if (camIndex < 0 || camIndex >= static_cast<int>(cameras_.size())) return;
    CameraEntry camCopy = cameras_[camIndex];

    std::string user = camCopy.username.empty() ? settings_.defaultUser : camCopy.username;
    std::string pass = camCopy.password.empty() ? settings_.defaultPass : camCopy.password;

    if (!swkbd_helper::promptText("Usuario da Camera/DVR (" + camCopy.ip + ")",
                                  "Informe o usuario (sera salvo automaticamente)",
                                  user, user, false, false, 64)) {
        return;
    }
    if (!swkbd_helper::promptText("Senha da Camera/DVR (" + camCopy.ip + ")",
                                  "Informe a senha (aplicada automaticamente nas pendentes)",
                                  pass, pass, true, false, 64)) {
        return;
    }

    onvif::DiscoveredDevice dev;
    dev.ip = camCopy.ip;
    dev.port = camCopy.onvifPort;
    dev.rtspPort = camCopy.rtspPort;
    dev.hasRtspPort = true;
    dev.xaddr = camCopy.xaddr;
    dev.name = camCopy.name;

    auto res = onvif::autoResolveDevice(dev, user, pass);
    if (!res.ok || res.profiles.empty()) {
        showToast("Falha na autenticacao: " + res.errorMessage, true, 4500);
        return;
    }

    settings_.defaultUser = user;
    settings_.defaultPass = pass;

    auto built = onvif::buildCameraEntries(dev, res);
    if (!built.empty()) {
        cameras_[camIndex] = built.front();
        for (std::size_t k = 1; k < built.size(); ++k) {
            auto it = std::find_if(cameras_.begin(), cameras_.end(), [&](const CameraEntry& c) {
                return c.id == built[k].id;
            });
            if (it != cameras_.end()) *it = built[k];
            else cameras_.push_back(built[k]);
        }
    }

    for (std::size_t i = 0; i < cameras_.size(); ++i) {
        if (static_cast<int>(i) == camIndex) continue;
        if (!cameras_[i].onvifResolved && cameras_[i].mainRtspUrl.empty() && !cameras_[i].ip.empty()) {
            onvif::DiscoveredDevice d2;
            d2.ip = cameras_[i].ip;
            d2.port = cameras_[i].onvifPort;
            d2.rtspPort = cameras_[i].rtspPort;
            d2.hasRtspPort = true;
            d2.xaddr = cameras_[i].xaddr;
            d2.name = cameras_[i].name;
            auto r2 = onvif::autoResolveDevice(d2, user, pass);
            if (r2.ok && !r2.profiles.empty()) {
                auto b2 = onvif::buildCameraEntries(d2, r2);
                if (!b2.empty()) {
                    cameras_[i] = b2.front();
                }
            }
        }
    }

    config_store::save(settings_, cameras_);
    showToast("Camera configurada e salva automaticamente!", false, 2800);

    if (!cameras_[camIndex].mainRtspUrl.empty() || !cameras_[camIndex].subRtspUrl.empty()) {
        openFullscreen(camIndex);
    }
}

void UiApp::runIntelbrasWizard() {
    std::string dvrName = "DVR Intelbras";
    std::string ip = "192.168.1.100";
    std::string portStr = "554";
    std::string user = settings_.defaultUser;
    std::string pass = settings_.defaultPass;
    std::string chStr = "4";

    if (!swkbd_helper::promptText("DVR Intelbras - IP Local",
                                  "Ex: 192.168.1.100 (MHDX / NVD / Multi HD)",
                                  ip, ip, false, false, 64) || ip.empty()) {
        return;
    }
    if (!swkbd_helper::promptText("DVR Intelbras - Porta RTSP",
                                  "Padrao Intelbras: 554",
                                  portStr, portStr, false, true, 5)) {
        return;
    }
    if (!swkbd_helper::promptText("DVR Intelbras - Usuario",
                                  "Padrao: admin",
                                  user, user, false, false, 64)) {
        return;
    }
    if (!swkbd_helper::promptText("DVR Intelbras - Senha",
                                  "Senha de acesso RTSP do DVR",
                                  pass, pass, true, false, 64)) {
        return;
    }
    if (!swkbd_helper::promptText("DVR Intelbras - Qtd. de Canais",
                                  "Informe 4, 8, 16 ou 32 canais",
                                  chStr, chStr, false, true, 2)) {
        return;
    }
    if (!swkbd_helper::promptText("DVR Intelbras - Nome",
                                  "Apelido para exibir na lista",
                                  dvrName, dvrName, false, false, 48)) {
        return;
    }

    int port = std::atoi(portStr.c_str());
    if (port <= 0 || port > 65535) port = 554;
    int channels = std::atoi(chStr.c_str());
    if (channels < 1) channels = 1;
    if (channels > 32) channels = 32;

    auto newCams = intelbras::createDvrChannels(dvrName, ip, port, user, pass, channels);
    for (const auto& nc : newCams) {
        auto it = std::find_if(cameras_.begin(), cameras_.end(), [&](const CameraEntry& c) {
            return c.id == nc.id;
        });
        if (it != cameras_.end()) *it = nc;
        else cameras_.push_back(nc);
    }

    config_store::save(settings_, cameras_);
    showToast("Adicionados " + std::to_string(channels) + " canais do DVR Intelbras (" + ip + ")!", false, 4000);
}

void UiApp::runManualRtspWizard() {
    std::string url = "rtsp://admin:admin@192.168.1.100:554/cam/realmonitor?channel=1&subtype=0";
    std::string name = "Camera RTSP";

    if (!swkbd_helper::promptText("Adicionar Stream RTSP Manual",
                                  "Digite a URL rtsp:// completa",
                                  url, url, false, false, 255) || url.empty()) {
        return;
    }
    if (!swkbd_helper::promptText("Nome da Camera",
                                  "Apelido para exibir na lista",
                                  name, name, false, false, 64)) {
        return;
    }

    CameraEntry cam;
    cam.id = "manual_" + std::to_string(nowMs());
    cam.name = name.empty() ? "Camera RTSP" : name;
    cam.mainRtspUrl = url;
    cam.source = CameraSource::ManualRTSP;
    cam.onvifResolved = true;

    cameras_.push_back(std::move(cam));
    selectedIndex_ = static_cast<int>(cameras_.size()) - 1;
    config_store::save(settings_, cameras_);
    showToast("Stream RTSP salvo!", false, 3000);
}

void UiApp::runSettingsWizard() {
    std::string user = settings_.defaultUser;
    std::string pass = settings_.defaultPass;
    std::string repo = settings_.githubRepo;

    if (!swkbd_helper::promptText("Credenciais ONVIF Padrao - Usuario",
                                  "Usado automaticamente na busca da rede local",
                                  user, user, false, false, 64)) {
        return;
    }
    if (!swkbd_helper::promptText("Credenciais ONVIF Padrao - Senha",
                                  "Usada automaticamente na busca da rede local",
                                  pass, pass, true, false, 64)) {
        return;
    }
    swkbd_helper::promptText("Repositorio GitHub (Auto-Update)",
                             "Ex: seu-usuario/fns-dvr (deixe vazio para desativar)",
                             repo, repo, false, false, 128);

    settings_.defaultUser = user;
    settings_.defaultPass = pass;
    settings_.githubRepo = github_updater::normalizeRepo(repo);
    config_store::save(settings_, cameras_);

    if (!settings_.githubRepo.empty()) {
        showToast("Configuracoes salvas! Verificando GitHub (" + settings_.githubRepo + ")...", false, 3200);
        startUpdateCheck(true, false);
    } else {
        showToast("Credenciais salvas no SD!", false, 2800);
    }
}

void UiApp::deleteSelectedCamera() {
    if (cameras_.empty() || selectedIndex_ < 0 || selectedIndex_ >= static_cast<int>(cameras_.size())) {
        return;
    }
    std::string removedName = cameras_[selectedIndex_].name;
    cameras_.erase(cameras_.begin() + selectedIndex_);
    if (selectedIndex_ >= static_cast<int>(cameras_.size())) {
        selectedIndex_ = std::max(0, static_cast<int>(cameras_.size()) - 1);
    }
    config_store::save(settings_, cameras_);
    showToast("Removida: " + removedName, false, 2500);
}

void UiApp::renderBrowser() {
    SDL_SetRenderDrawColor(renderer_, 0, 0, 0, 255);
    SDL_RenderClear(renderer_);

    // Top Header Bar
    drawRect(0, 0, kScreenW, 64, kColPanel);
    drawRect(0, 63, kScreenW, 1, kColBorder);

    drawRect(22, 16, 6, 32, kColCyan);
    drawText(fontTitle_, "FNS DVR", 38, 15, kColWhite);
    drawText(fontSmall_, "v" APP_VERSION "  |  ONVIF / RTSP / PTZ", 168, 24, kColMuted);

    // Applet / Full RAM indicator
    SDL_Color memCol = isAppletMode_ ? kColAmber : kColGreen;
    drawRect(690, 16, 118, 32, kColCard);
    drawOutline(690, 16, 118, 32, memCol, 1);
    drawText(fontSmall_, isAppletMode_ ? "APPLET" : "FULL RAM", 708, 22, memCol);

    std::string ipBadge = wifiConnected_ ? ("Wi-Fi: " + localIpStr_) : "Sem Wi-Fi";
    SDL_Color ipCol = wifiConnected_ ? kColGreen : kColRed;
    drawRect(820, 16, 200, 32, kColCard);
    drawOutline(820, 16, 200, 32, ipCol, 1);
    drawText(fontSmall_, ipBadge, 834, 22, ipCol, 180);

    std::string modeBadge = std::string(settings_.transport == RtspTransport::TCP ? "TCP" : "UDP") +
                            " | " +
                            (settings_.decoderMode == DecoderMode::HardwareNVTegra ? "NVDEC" : "SW");
    drawRect(1032, 16, 118, 32, kColCard);
    drawOutline(1032, 16, 118, 32, kColBorder, 1);
    drawText(fontSmall_, modeBadge, 1046, 22, kColCyan);

    std::string countBadge = std::to_string(cameras_.size()) + " cams";
    drawRect(1160, 16, 98, 32, kColCard);
    drawOutline(1160, 16, 98, 32, kColBorder, 1);
    drawText(fontSmall_, countBadge, 1176, 22, kColWhite);

    int contentTop = 78;

    // Update available banner
    if (latestRelease_.ok && latestRelease_.updateAvailable && !updateDownloading_.load()) {
        drawRect(24, contentTop, kScreenW - 48, 40, {16, 48, 36, 255});
        drawOutline(24, contentTop, kScreenW - 48, 40, kColGreen, 2);
        std::string updBanner = "Atualizacao disponivel no GitHub: " + latestRelease_.latestVersion +
                                "  —  Pressione [R3] para baixar e instalar automaticamente!";
        drawText(fontMed_, updBanner, 42, contentTop + 8, kColGreen, kScreenW - 96);
        contentTop += 50;
    }

    if (scanning_.load()) {
        drawRect(24, contentTop, kScreenW - 48, 46, {10, 35, 48, 255});
        drawOutline(24, contentTop, kScreenW - 48, 46, kColCyan, 2);
        std::string progress;
        {
            std::lock_guard<std::mutex> lk(scanMutex_);
            progress = scanProgressText_;
        }
        int dots = static_cast<int>((nowMs() / 300) % 4);
        std::string anim(dots, '.');
        drawText(fontMed_, "AUTO-CONFIGURANDO" + anim + "  " + progress, 42, contentTop + 11, kColCyan, kScreenW - 96);
        contentTop += 58;
    }

    int contentBottom = kScreenH - 64;

    if (cameras_.empty()) {
        int boxW = 840;
        int boxH = 310;
        int boxX = (kScreenW - boxW) / 2;
        int boxY = contentTop + (contentBottom - contentTop - boxH) / 2;

        drawRect(boxX, boxY, boxW, boxH, kColPanel);
        drawOutline(boxX, boxY, boxW, boxH, scanning_.load() ? kColCyan : kColBorder, 2);

        if (scanning_.load()) {
            drawText(fontTitle_, "Procurando e configurando suas cameras...", boxX + 40, boxY + 38, kColCyan);
            drawText(fontMed_, "Aguarde alguns segundos. O FNS DVR detecta automaticamente:", boxX + 40, boxY + 90, kColWhite);
            drawText(fontMed_, "- Cameras ONVIF e rotativas (PTZ controlavel pelo analogico)", boxX + 54, boxY + 138, kColMuted);
            drawText(fontMed_, "- DVRs / NVRs Intelbras (MHDX, NVD) e streams RTSP na rede", boxX + 54, boxY + 174, kColMuted);
            drawText(fontMed_, "- Abre a visualizacao automaticamente assim que terminar!", boxX + 54, boxY + 210, kColGreen);
        } else {
            drawText(fontTitle_, "Nenhuma camera cadastrada ainda", boxX + 40, boxY + 34, kColWhite);
            drawText(fontMed_, "Escolha uma opcao ou refaca a busca automatica:", boxX + 40, boxY + 82, kColMuted);

            drawRect(boxX + 40, boxY + 126, boxW - 80, 44, kColCard);
            drawText(fontMed_, "[Y]  Auto-configurar cameras na rede local (ONVIF + Sub-rede)", boxX + 58, boxY + 136, kColCyan);

            drawRect(boxX + 40, boxY + 180, boxW - 80, 44, kColCard);
            drawText(fontMed_, "[X]  Adicionar DVR / NVR Intelbras (MHDX, NVD, Multi HD)", boxX + 58, boxY + 190, kColAmber);

            drawRect(boxX + 40, boxY + 234, boxW - 80, 44, kColCard);
            drawText(fontMed_, "[L]  URL RTSP manual   |   [-] Credenciais & GitHub Update", boxX + 58, boxY + 244, kColGreen);
        }
    } else {
        constexpr int cols = 2;
        constexpr int marginX = 24;
        constexpr int gapX = 18;
        constexpr int gapY = 14;
        constexpr int cardW = (kScreenW - 2 * marginX - gapX) / cols;
        constexpr int cardH = 122;
        int visibleRows = std::max(1, (contentBottom - contentTop) / (cardH + gapY));

        int selRow = selectedIndex_ / cols;
        if (selRow < browserScrollRow_) browserScrollRow_ = selRow;
        if (selRow >= browserScrollRow_ + visibleRows) browserScrollRow_ = selRow - visibleRows + 1;

        int startIdx = browserScrollRow_ * cols;
        int maxIdx = std::min(static_cast<int>(cameras_.size()), startIdx + visibleRows * cols);

        for (int i = startIdx; i < maxIdx; ++i) {
            int local = i - startIdx;
            int col = local % cols;
            int row = local / cols;
            int x = marginX + col * (cardW + gapX);
            int y = contentTop + row * (cardH + gapY);

            const auto& cam = cameras_[i];
            bool selected = (i == selectedIndex_);

            drawRect(x, y, cardW, cardH, selected ? kColCardSel : kColCard);
            drawOutline(x, y, cardW, cardH, selected ? kColCyan : kColBorder, selected ? 2 : 1);

            SDL_Color badgeCol = kColIndigo;
            std::string badgeTxt = "ONVIF";
            if (cam.source == CameraSource::IntelbrasDVR) {
                badgeCol = kColAmber;
                badgeTxt = "INTELBRAS";
            } else if (cam.source == CameraSource::ManualRTSP) {
                badgeCol = kColGreen;
                badgeTxt = "RTSP";
            }
            drawRect(x + 14, y + 14, 96, 24, badgeCol);
            drawText(fontSmall_, badgeTxt, x + 22, y + 17, kColBlack);

            int tagX = x + 120;
            if (!cam.subRtspUrl.empty()) {
                drawRect(tagX, y + 14, 92, 24, {16, 48, 42, 255});
                drawOutline(tagX, y + 14, 92, 24, kColGreen, 1);
                drawText(fontSmall_, "HD + SUB", tagX + 10, y + 17, kColGreen);
                tagX += 100;
            }
            if (cam.ptzSupported || !cam.ptzXaddr.empty()) {
                drawRect(tagX, y + 14, 114, 24, {18, 42, 66, 255});
                drawOutline(tagX, y + 14, 114, 24, kColCyan, 1);
                drawText(fontSmall_, "PTZ ROTATIVA", tagX + 8, y + 17, kColCyan);
                tagX += 122;
            }
            if (!cam.onvifResolved && cam.mainRtspUrl.empty()) {
                drawRect(tagX, y + 14, 128, 24, {65, 24, 24, 255});
                drawOutline(tagX, y + 14, 128, 24, kColRed, 1);
                drawText(fontSmall_, "REQUER SENHA", tagX + 8, y + 17, kColRed);
            }

            drawText(fontMed_, truncateWithEllipsis(cam.name, 42), x + 14, y + 46, kColWhite, cardW - 28);

            std::string meta;
            if (!cam.ip.empty()) meta += cam.ip;
            if (!cam.manufacturer.empty() || !cam.model.empty()) {
                if (!meta.empty()) meta += "  |  ";
                meta += cam.manufacturer;
                if (!cam.manufacturer.empty() && !cam.model.empty()) meta += " ";
                meta += cam.model;
            }
            if (meta.empty()) {
                meta = intelbras::maskRtspPassword(cam.mainRtspUrl);
            }
            drawText(fontSmall_, truncateWithEllipsis(meta, 62), x + 14, y + 74, kColMuted, cardW - 28);

            std::string uriPreview = !cam.mainRtspUrl.empty()
                                         ? intelbras::maskRtspPassword(cam.mainRtspUrl)
                                         : ("Pressione [A] para informar a senha (" + cam.ip + ")");
            drawText(fontSmall_, truncateWithEllipsis(uriPreview, 66), x + 14, y + 96, {100, 116, 139, 255}, cardW - 28);
        }

        int totalRows = (static_cast<int>(cameras_.size()) + cols - 1) / cols;
        if (totalRows > visibleRows) {
            int barTrackH = contentBottom - contentTop - 16;
            int barH = std::max(30, barTrackH * visibleRows / totalRows);
            int maxScroll = std::max(1, totalRows - visibleRows);
            int barY = contentTop + (barTrackH - barH) * browserScrollRow_ / maxScroll;
            drawRect(kScreenW - 10, contentTop, 4, barTrackH, {25, 32, 44, 255});
            drawRect(kScreenW - 10, barY, 4, barH, kColCyan);
        }
    }

    drawRect(0, kScreenH - 56, kScreenW, 56, kColPanel);
    drawRect(0, kScreenH - 56, kScreenW, 1, kColBorder);

    const char* footer =
        "[A] Abrir  [Y] Buscar  [X] +Intelbras  [L] +RTSP  [R] Grade 2x2  [-] Config/GitHub  [R3] Atualizar  [ZL] Excluir  [+] Sair";
    drawText(fontSmall_, footer, 18, kScreenH - 37, kColWhite, kScreenW - 36);

    renderUpdateOverlay();
    renderToast();
}

void UiApp::renderFullscreen() {
    SDL_SetRenderDrawColor(renderer_, 0, 0, 0, 255);
    SDL_RenderClear(renderer_);

    SDL_Rect fullRect{0, 0, kScreenW, kScreenH};
    renderVideoSurface(singleSurface_, fullRect, settings_.stretchToFill);

    StreamStats st = singleSurface_.player ? singleSurface_.player->getStats() : StreamStats{};
    bool showHud = (nowMs() < hudVisibleUntilMs_) || !st.connected;

    if (!st.connected) {
        int boxW = 660;
        int boxH = 148;
        int boxX = (kScreenW - boxW) / 2;
        int boxY = (kScreenH - boxH) / 2;
        drawRect(boxX, boxY, boxW, boxH, kColOverlay);
        drawOutline(boxX, boxY, boxW, boxH, st.errorText.empty() ? kColCyan : kColRed, 2);

        std::string camName = (activeCamIndex_ >= 0 && activeCamIndex_ < static_cast<int>(cameras_.size()))
                                  ? cameras_[activeCamIndex_].name
                                  : "Camera";
        drawText(fontMed_, camName, boxX + 24, boxY + 20, kColWhite, boxW - 48);
        drawText(fontMed_, st.statusText.empty() ? "Conectando..." : st.statusText,
                 boxX + 24, boxY + 56, st.errorText.empty() ? kColCyan : kColAmber, boxW - 48);
        if (!st.errorText.empty()) {
            drawText(fontSmall_, truncateWithEllipsis(st.errorText, 76), boxX + 24, boxY + 92, kColRed, boxW - 48);
        } else {
            drawText(fontSmall_, "Dica: Pressione [Y] para alternar TCP/UDP ou [X] para Sub-Stream",
                     boxX + 24, boxY + 96, kColMuted, boxW - 48);
        }
    }

    renderPtzIndicator();

    if (showHud && activeCamIndex_ >= 0 && activeCamIndex_ < static_cast<int>(cameras_.size())) {
        const auto& cam = cameras_[activeCamIndex_];

        drawRect(0, 0, kScreenW, 60, kColHudBg);

        bool pulse = ((nowMs() / 600) % 2) == 0;
        SDL_Color dotCol = st.connected ? (pulse ? kColRed : SDL_Color{150, 30, 30, 255}) : kColAmber;
        drawRect(22, 22, 14, 14, dotCol);

        std::string title = cam.name + "  (" + std::to_string(activeCamIndex_ + 1) + "/" +
                            std::to_string(cameras_.size()) + ")";
        drawText(fontMed_, truncateWithEllipsis(title, 40), 46, 17, kColWhite, 540);

        char tel[192];
        std::snprintf(tel, sizeof(tel), "%s | %dx%d | %.1f fps | %.0f kbps | %s | %s | %s",
                      st.codecName.empty() ? "---" : st.codecName.c_str(),
                      st.width, st.height,
                      st.fps, st.kbps,
                      activeSubStream_ ? "EXTRA" : "MAIN",
                      settings_.transport == RtspTransport::TCP ? "TCP" : "UDP",
                      st.usingHwAccel ? "NVDEC" : "SW");
        int tw = measureTextWidth(fontSmall_, tel);
        drawText(fontSmall_, tel, std::max(600, kScreenW - tw - 22), 20, kColCyan);

        drawRect(0, kScreenH - 48, kScreenW, 48, kColHudBg);
        std::string hints;
        if (activeCameraHasPtz()) {
            hints = "[Analogico] Girar PTZ   [ZL+Analog.] Zoom   [R3] Centro   [L/R] Cam   [X] HD/Sub   [Y] TCP/UDP   [B] Lista";
        } else {
            hints = "[L/R] Trocar Cam   [X] Main/Extra   [Y] TCP/UDP   [ZR] NVDEC/SW   [ZL] Tela   [B] Lista";
        }
        drawText(fontSmall_, hints, 22, kScreenH - 33, kColWhite, kScreenW - 44);
    }

    renderUpdateOverlay();
    renderToast();
}

void UiApp::renderQuadGrid() {
    SDL_SetRenderDrawColor(renderer_, 0, 0, 0, 255);
    SDL_RenderClear(renderer_);

    constexpr int topBarH = 42;
    constexpr int botBarH = 40;
    const int gridH = kScreenH - topBarH - botBarH;
    const int tileW = kScreenW / 2;
    const int tileH = gridH / 2;

    drawRect(0, 0, kScreenW, topBarH, kColPanel);
    int totalPages = std::max(1, (static_cast<int>(cameras_.size()) + 3) / 4);
    std::string header = "FNS DVR  -  Grade 2x2  -  Pagina " + std::to_string(quadPage_ + 1) + "/" + std::to_string(totalPages) +
                         "  (" + ((settings_.preferSubStreamInGrid || isAppletMode_) ? "Sub-Stream Leve" : "Stream Principal") + ")";
    drawText(fontMed_, header, 20, 9, kColWhite);

    for (int i = 0; i < 4; ++i) {
        int col = i % 2;
        int row = i / 2;
        SDL_Rect area{col * tileW + 2, topBarH + row * tileH + 2, tileW - 4, tileH - 4};

        drawRect(area.x, area.y, area.w, area.h, {8, 10, 14, 255});

        auto& surf = quadSurfaces_[i];
        if (surf.cameraIndex >= 0 && surf.cameraIndex < static_cast<int>(cameras_.size())) {
            renderVideoSurface(surf, area, settings_.stretchToFill);
            StreamStats st = surf.player ? surf.player->getStats() : StreamStats{};

            drawRect(area.x, area.y, area.w, 26, {0, 0, 0, 175});
            const auto& cam = cameras_[surf.cameraIndex];
            std::string label = cam.name;
            if (cam.ptzSupported || !cam.ptzXaddr.empty()) label += " [PTZ]";
            drawText(fontSmall_, truncateWithEllipsis(label, 38), area.x + 10, area.y + 4, kColWhite, area.w - 130);

            char miniStat[48];
            if (st.connected) {
                std::snprintf(miniStat, sizeof(miniStat), "%.0f fps", st.fps);
                drawText(fontSmall_, miniStat, area.x + area.w - 72, area.y + 4, kColGreen);
            } else {
                drawText(fontSmall_, st.connecting ? "Conectando..." : "Offline",
                         area.x + area.w - 110, area.y + 4, st.connecting ? kColAmber : kColRed);
            }
        } else {
            drawText(fontSmall_, "Sem camera neste slot", area.x + area.w / 2 - 80, area.y + area.h / 2 - 8, kColMuted);
        }

        if (i == quadSelectedTile_) {
            drawOutline(area.x, area.y, area.w, area.h, kColCyan, 3);
        } else {
            drawOutline(area.x, area.y, area.w, area.h, kColBorder, 1);
        }
    }

    drawRect(0, kScreenH - botBarH, kScreenW, botBarH, kColPanel);
    drawText(fontSmall_,
             "[D-Pad / Toque] Selecionar   [A] Tela Cheia + PTZ   [L/R] Pagina   [X] Sub/Main   [Y] TCP/UDP   [B] Lista",
             20, kScreenH - 29, kColWhite, kScreenW - 40);

    renderUpdateOverlay();
    renderToast();
}

void UiApp::renderToast() {
    if (toastMsg_.empty() || nowMs() > toastUntilMs_) return;

    int tw = measureTextWidth(fontSmall_, toastMsg_);
    int boxW = std::min(kScreenW - 60, tw + 44);
    int boxH = 40;
    int boxX = (kScreenW - boxW) / 2;
    int boxY = kScreenH - 108;

    drawRect(boxX, boxY, boxW, boxH, kColOverlay);
    drawOutline(boxX, boxY, boxW, boxH, toastError_ ? kColRed : kColCyan, 2);
    drawText(fontSmall_, toastMsg_, boxX + 22, boxY + 10, toastError_ ? kColRed : kColWhite, boxW - 44);
}

void UiApp::handleBrowserInput(u64 kDown, bool tapped, int tapX, int tapY) {
    if (updateDownloading_.load()) return;

    int count = static_cast<int>(cameras_.size());

    if (count > 0) {
        if (kDown & (HidNpadButton_Right | HidNpadButton_StickLRight)) {
            selectedIndex_ = (selectedIndex_ + 1) % count;
        } else if (kDown & (HidNpadButton_Left | HidNpadButton_StickLLeft)) {
            selectedIndex_ = (selectedIndex_ - 1 + count) % count;
        } else if (kDown & (HidNpadButton_Down | HidNpadButton_StickLDown)) {
            if (selectedIndex_ + 2 < count) selectedIndex_ += 2;
            else selectedIndex_ = count - 1;
        } else if (kDown & (HidNpadButton_Up | HidNpadButton_StickLUp)) {
            if (selectedIndex_ - 2 >= 0) selectedIndex_ -= 2;
            else selectedIndex_ = 0;
        }
    }

    if (kDown & HidNpadButton_A) {
        if (count > 0) openFullscreen(selectedIndex_);
    } else if (kDown & HidNpadButton_Y) {
        startOnvifScan(false);
    } else if (kDown & HidNpadButton_X) {
        runIntelbrasWizard();
    } else if (kDown & HidNpadButton_L) {
        runManualRtspWizard();
    } else if (kDown & HidNpadButton_R) {
        openQuadGrid(0);
    } else if (kDown & HidNpadButton_Minus) {
        runSettingsWizard();
    } else if (kDown & HidNpadButton_StickR) {
        if (latestRelease_.ok && latestRelease_.updateAvailable && !latestRelease_.downloadUrl.empty()) {
            startUpdateDownload(latestRelease_.downloadUrl, latestRelease_.latestVersion);
        } else {
            startUpdateCheck(true, false);
        }
    } else if (kDown & HidNpadButton_ZL) {
        deleteSelectedCamera();
    } else if (kDown & HidNpadButton_ZR) {
        settings_.transport = (settings_.transport == RtspTransport::TCP) ? RtspTransport::UDP : RtspTransport::TCP;
        config_store::save(settings_, cameras_);
        showToast(std::string("Transporte padrao: ") + (settings_.transport == RtspTransport::TCP ? "RTSP TCP" : "RTSP UDP"), false, 2200);
    }

    if (tapped && count > 0) {
        int contentTop = 78;
        if (latestRelease_.ok && latestRelease_.updateAvailable) contentTop += 50;
        if (scanning_.load()) contentTop += 58;
        int contentBottom = kScreenH - 64;
        constexpr int cols = 2;
        constexpr int marginX = 24;
        constexpr int gapX = 18;
        constexpr int gapY = 14;
        constexpr int cardW = (kScreenW - 2 * marginX - gapX) / cols;
        constexpr int cardH = 122;
        int visibleRows = std::max(1, (contentBottom - contentTop) / (cardH + gapY));
        int startIdx = browserScrollRow_ * cols;
        int maxIdx = std::min(count, startIdx + visibleRows * cols);

        for (int i = startIdx; i < maxIdx; ++i) {
            int local = i - startIdx;
            int col = local % cols;
            int row = local / cols;
            SDL_Rect r{marginX + col * (cardW + gapX), contentTop + row * (cardH + gapY), cardW, cardH};
            if (pointInRect(tapX, tapY, r)) {
                if (selectedIndex_ == i) {
                    openFullscreen(i);
                } else {
                    selectedIndex_ = i;
                }
                break;
            }
        }
    }
}

void UiApp::handleFullscreenInput(u64 kDown,
                                  u64 kHeld,
                                  const HidAnalogStickState& lStick,
                                  const HidAnalogStickState& rStick,
                                  bool tapped, int, int) {
    if (updateDownloading_.load()) return;

    if (kDown != 0 || tapped) {
        hudVisibleUntilMs_ = nowMs() + 4500;
    }

    if (kDown & HidNpadButton_B) {
        if (ptzMoving_) {
            enqueuePtzCommand(PtzCmdType::Stop);
            ptzMoving_ = false;
        }
        stopAllStreams();
        mode_ = ViewMode::Browser;
        return;
    }

    int count = static_cast<int>(cameras_.size());
    if (count > 1 && (kDown & (HidNpadButton_R | HidNpadButton_Right))) {
        if (ptzMoving_) {
            enqueuePtzCommand(PtzCmdType::Stop);
            ptzMoving_ = false;
        }
        int nextIdx = (activeCamIndex_ + 1) % count;
        selectedIndex_ = nextIdx;
        openFullscreen(nextIdx);
        return;
    }
    if (count > 1 && (kDown & (HidNpadButton_L | HidNpadButton_Left))) {
        if (ptzMoving_) {
            enqueuePtzCommand(PtzCmdType::Stop);
            ptzMoving_ = false;
        }
        int prevIdx = (activeCamIndex_ - 1 + count) % count;
        selectedIndex_ = prevIdx;
        openFullscreen(prevIdx);
        return;
    }

    if (kDown & HidNpadButton_X) {
        if (activeCamIndex_ >= 0 && activeCamIndex_ < count && !cameras_[activeCamIndex_].subRtspUrl.empty()) {
            activeSubStream_ = !activeSubStream_;
            showToast(activeSubStream_ ? "Alternado para Sub-Stream (Extra/Leve)" : "Alternado para Stream Principal (HD)", false, 2200);
            restartActiveFullscreenStream();
        } else {
            showToast("Esta camera nao possui Sub-Stream configurado.", false, 2200);
        }
    } else if (kDown & HidNpadButton_Y) {
        settings_.transport = (settings_.transport == RtspTransport::TCP) ? RtspTransport::UDP : RtspTransport::TCP;
        config_store::save(settings_, cameras_);
        showToast(std::string("Transporte RTSP: ") + (settings_.transport == RtspTransport::TCP ? "TCP" : "UDP"), false, 2200);
        restartActiveFullscreenStream();
    } else if (kDown & HidNpadButton_ZR) {
        settings_.decoderMode = (settings_.decoderMode == DecoderMode::Software)
                                    ? DecoderMode::HardwareNVTegra
                                    : DecoderMode::Software;
        config_store::save(settings_, cameras_);
        showToast(std::string("Decodificador: ") +
                      (settings_.decoderMode == DecoderMode::HardwareNVTegra ? "Hardware NVTEGRA (com fallback SW)" : "Software CPU (estavel)"),
                  false, 2500);
        restartActiveFullscreenStream();
    } else if (kDown & HidNpadButton_StickR) {
        if (activeCameraHasPtz()) {
            enqueuePtzCommand(PtzCmdType::Home);
            ptzHudUntilMs_ = nowMs() + 2500;
            showToast("PTZ: Retornando a posicao inicial (Home)", false, 2200);
        }
    } else if (kDown & (HidNpadButton_Up | HidNpadButton_Down)) {
        if (nowMs() < hudVisibleUntilMs_ - 4000) {
            hudVisibleUntilMs_ = 0;
        }
    }

    if (kDown & HidNpadButton_ZL) {
        zlUsedForZoom_ = false;
    }

    if (activeCameraHasPtz()) {
        float lx = static_cast<float>(lStick.x) / 32767.0f;
        float ly = static_cast<float>(lStick.y) / 32767.0f;
        float rx = static_cast<float>(rStick.x) / 32767.0f;
        float ry = static_cast<float>(rStick.y) / 32767.0f;

        float lMag = std::sqrt(lx * lx + ly * ly);
        float rMag = std::sqrt(rx * rx + ry * ry);

        float useX = (lMag >= rMag) ? lx : rx;
        float useY = (lMag >= rMag) ? ly : ry;

        float pan = 0.0f;
        float tilt = 0.0f;
        float zoom = 0.0f;

        bool zlHeld = (kHeld & HidNpadButton_ZL) != 0;
        if (zlHeld) {
            zoom = applyDeadzone(useY, 0.25f);
            if (std::fabs(zoom) > 0.01f) {
                zlUsedForZoom_ = true;
            }
        } else {
            pan = applyDeadzone(useX, 0.22f);
            tilt = applyDeadzone(useY, 0.22f);
        }

        bool wantMove = (std::fabs(pan) > 0.01f || std::fabs(tilt) > 0.01f || std::fabs(zoom) > 0.01f);
        int64_t t = nowMs();

        if (wantMove) {
            bool dirChanged = (std::fabs(pan - ptzLastPan_) > 0.20f) ||
                              (std::fabs(tilt - ptzLastTilt_) > 0.20f) ||
                              (std::fabs(zoom - ptzLastZoom_) > 0.20f);
            if (!ptzMoving_ || dirChanged || (t - lastPtzCmdMs_) > 380) {
                enqueuePtzCommand(PtzCmdType::Move, pan, tilt, zoom);
                ptzMoving_ = true;
                ptzLastPan_ = pan;
                ptzLastTilt_ = tilt;
                ptzLastZoom_ = zoom;
                lastPtzCmdMs_ = t;
            }
            ptzHudUntilMs_ = t + 1800;
        } else if (ptzMoving_) {
            enqueuePtzCommand(PtzCmdType::Stop);
            ptzMoving_ = false;
            ptzLastPan_ = 0.0f;
            ptzLastTilt_ = 0.0f;
            ptzLastZoom_ = 0.0f;
            ptzHudUntilMs_ = t + 1200;
        }
    }

    if ((kDown & HidNpadButton_ZL) && !activeCameraHasPtz()) {
        settings_.stretchToFill = !settings_.stretchToFill;
        config_store::save(settings_, cameras_);
        showToast(settings_.stretchToFill ? "Tela: Preencher (Esticar)" : "Tela: Proporcao Original", false, 2000);
    } else if (activeCameraHasPtz() && !(kHeld & HidNpadButton_ZL) && (padGetButtonsUp(&pad_) & HidNpadButton_ZL) && !zlUsedForZoom_) {
        settings_.stretchToFill = !settings_.stretchToFill;
        config_store::save(settings_, cameras_);
        showToast(settings_.stretchToFill ? "Tela: Preencher (Esticar)" : "Tela: Proporcao Original", false, 2000);
    }
}

void UiApp::handleQuadGridInput(u64 kDown, bool tapped, int tapX, int tapY) {
    if (updateDownloading_.load()) return;

    if (kDown & HidNpadButton_B) {
        stopAllStreams();
        mode_ = ViewMode::Browser;
        return;
    }

    if (kDown & (HidNpadButton_Right | HidNpadButton_StickLRight)) {
        quadSelectedTile_ = (quadSelectedTile_ % 2 == 0) ? (quadSelectedTile_ + 1) : (quadSelectedTile_ - 1);
    } else if (kDown & (HidNpadButton_Left | HidNpadButton_StickLLeft)) {
        quadSelectedTile_ = (quadSelectedTile_ % 2 == 1) ? (quadSelectedTile_ - 1) : (quadSelectedTile_ + 1);
    } else if (kDown & (HidNpadButton_Down | HidNpadButton_StickLDown | HidNpadButton_Up | HidNpadButton_StickLUp)) {
        quadSelectedTile_ = (quadSelectedTile_ + 2) % 4;
    }

    if (kDown & HidNpadButton_A) {
        int idx = quadSurfaces_[quadSelectedTile_].cameraIndex;
        if (idx >= 0) {
            selectedIndex_ = idx;
            openFullscreen(idx);
            return;
        }
    } else if (kDown & HidNpadButton_R) {
        int totalPages = std::max(1, (static_cast<int>(cameras_.size()) + 3) / 4);
        openQuadGrid((quadPage_ + 1) % totalPages);
        return;
    } else if (kDown & HidNpadButton_L) {
        int totalPages = std::max(1, (static_cast<int>(cameras_.size()) + 3) / 4);
        openQuadGrid((quadPage_ - 1 + totalPages) % totalPages);
        return;
    } else if (kDown & HidNpadButton_X) {
        settings_.preferSubStreamInGrid = !settings_.preferSubStreamInGrid;
        config_store::save(settings_, cameras_);
        openQuadGrid(quadPage_);
        return;
    } else if (kDown & HidNpadButton_Y) {
        settings_.transport = (settings_.transport == RtspTransport::TCP) ? RtspTransport::UDP : RtspTransport::TCP;
        config_store::save(settings_, cameras_);
        openQuadGrid(quadPage_);
        return;
    }

    if (tapped) {
        constexpr int topBarH = 42;
        constexpr int botBarH = 40;
        const int tileW = kScreenW / 2;
        const int tileH = (kScreenH - topBarH - botBarH) / 2;
        if (tapY >= topBarH && tapY <= kScreenH - botBarH) {
            int col = (tapX < tileW) ? 0 : 1;
            int row = ((tapY - topBarH) < tileH) ? 0 : 1;
            int tile = row * 2 + col;
            if (tile == quadSelectedTile_ && quadSurfaces_[tile].cameraIndex >= 0) {
                selectedIndex_ = quadSurfaces_[tile].cameraIndex;
                openFullscreen(selectedIndex_);
            } else {
                quadSelectedTile_ = tile;
            }
        }
    }
}

void UiApp::run() {
    while (appletMainLoop() && !exitRequested_) {
        ++frameCounter_;
        padUpdate(&pad_);
        u64 kDown = padGetButtonsDown(&pad_);
        u64 kHeld = padGetButtons(&pad_);
        HidAnalogStickState lStick = padGetStickPos(&pad_, 0);
        HidAnalogStickState rStick = padGetStickPos(&pad_, 1);

        if (mode_ == ViewMode::Browser && !updateDownloading_.load() && (kDown & HidNpadButton_Plus)) {
            break;
        }

        HidTouchScreenState touch{};
        bool tapped = false;
        int tapX = 0, tapY = 0;
        if (hidGetTouchScreenStates(&touch, 1) && touch.count > 0) {
            if (!prevTouchActive_) {
                tapped = true;
                tapX = static_cast<int>(touch.touches[0].x);
                tapY = static_cast<int>(touch.touches[0].y);
            }
            prevTouchActive_ = true;
            prevTouch_ = touch;
        } else {
            prevTouchActive_ = false;
        }

        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT) {
                return;
            }
        }

        if (mode_ == ViewMode::Browser && (nowMs() - lastIpCheckMs_) > 5000) {
            updateLocalIp();
        }

        // Safely trigger auto-open only after the first SDL/EGL frame has rendered
        if (pendingAutoOpen_ && frameCounter_ >= 3 && !updateDownloading_.load()) {
            pendingAutoOpen_ = false;
            autoOpenReadyCameras();
        }

        pollAsyncTasks();

        switch (mode_) {
            case ViewMode::Browser:
                handleBrowserInput(kDown, tapped, tapX, tapY);
                renderBrowser();
                break;
            case ViewMode::Fullscreen:
                handleFullscreenInput(kDown, kHeld, lStick, rStick, tapped, tapX, tapY);
                renderFullscreen();
                break;
            case ViewMode::QuadGrid:
                handleQuadGridInput(kDown, tapped, tapX, tapY);
                renderQuadGrid();
                break;
        }

        SDL_RenderPresent(renderer_);
    }
}
