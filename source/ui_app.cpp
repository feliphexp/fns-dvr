#include "ui_app.hpp"
#include "config_store.hpp"
#include "intelbras.hpp"
#include "snapshot.hpp"
#include "swkbd_helper.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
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

std::string replaceRtspUrlCredentials(const std::string& url,
                                      const std::string& user,
                                      const std::string& pass) {
    const std::string scheme = "rtsp://";
    if (url.rfind(scheme, 0) != 0) return url;
    std::string rest = url.substr(scheme.size());
    std::size_t slashPos = rest.find('/');
    std::string authority = (slashPos == std::string::npos) ? rest : rest.substr(0, slashPos);
    std::size_t atPos = authority.find('@');
    std::string hostAndPath = (atPos == std::string::npos) ? rest : rest.substr(atPos + 1);
    return intelbras::injectRtspCredentials(scheme + hostAndPath, user, pass);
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

void UiApp::setKeepAwake(bool keepAwake) {
    if (keepAwakeActive_ != keepAwake) {
        appletSetMediaPlaybackState(keepAwake);
        keepAwakeActive_ = keepAwake;
    }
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
    updateSystemStatus();

    int readyCount = 0;
    for (const auto& c : cameras_) {
        if (!c.mainRtspUrl.empty() || !c.subRtspUrl.empty()) ++readyCount;
    }

    if (readyCount > 0 && settings_.autoOpenOnStart) {
        pendingAutoOpen_ = true;
    } else if (cameras_.empty() && wifiConnected_) {
        showToast("Configurando cameras automaticamente na rede local...", false, 4500);
        startOnvifScan(true);
    } else if (cameras_.empty()) {
        showToast("Conecte o Wi-Fi e pressione [Y] para configuracao automatica.", true, 5000);
    }

    if (wifiConnected_ && !settings_.githubRepo.empty()) {
        startUpdateCheck(settings_.autoUpdateOnStart, true);
    }

    initialized_ = true;
    sys_utils::logMsg("INFO", "UiApp::init v%s concluido (%zu cameras, wifi=%d, repo='%s')",
                      APP_VERSION, cameras_.size(), wifiConnected_ ? 1 : 0, settings_.githubRepo.c_str());
    return true;
}

void UiApp::shutdown() {
    if (!initialized_ && !window_ && !renderer_) return;
    initialized_ = false;

    setKeepAwake(false);

    scanCancel_.store(true);
    scanThread_.join();

    authThread_.join();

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
                onvif::ptzStop(cmd.ptzXaddr, cmd.profileToken, cmd.username, cmd.password, cmd.authMode);
            } else if (cmd.type == PtzCmdType::Home) {
                onvif::ptzGotoHome(cmd.ptzXaddr, cmd.profileToken, cmd.username, cmd.password, cmd.authMode);
            } else if (cmd.type == PtzCmdType::LoadPresets) {
                auto presets = onvif::ptzGetPresets(cmd.ptzXaddr, cmd.profileToken, cmd.username, cmd.password, cmd.authMode);
                std::lock_guard<std::mutex> lk(ptzMutex_);
                activePtzPresets_ = std::move(presets);
                activePtzPresetIdx_ = -1;
            } else if (cmd.type == PtzCmdType::GotoPreset) {
                onvif::ptzGotoPreset(cmd.ptzXaddr, cmd.profileToken, cmd.presetToken, cmd.username, cmd.password, cmd.authMode);
            } else if (cmd.type == PtzCmdType::Move) {
                if (cmd.useRelative) {
                    onvif::ptzRelativeMove(cmd.ptzXaddr, cmd.profileToken,
                                           cmd.username, cmd.password,
                                           cmd.pan * 0.12f, cmd.tilt * 0.12f, cmd.zoom * 0.08f, cmd.authMode);
                } else {
                    auto r = onvif::ptzContinuousMove(cmd.ptzXaddr, cmd.profileToken,
                                                      cmd.username, cmd.password,
                                                      cmd.pan, cmd.tilt, cmd.zoom, cmd.authMode);
                    if (r == onvif::PtzResult::NotSupported) {
                        ptzMarkRelativeCamIdx_.store(cmd.cameraIndex);
                        onvif::ptzRelativeMove(cmd.ptzXaddr, cmd.profileToken,
                                               cmd.username, cmd.password,
                                               cmd.pan * 0.12f, cmd.tilt * 0.12f, cmd.zoom * 0.08f, cmd.authMode);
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

void UiApp::enqueuePtzCommand(PtzCmdType type, float pan, float tilt, float zoom, const std::string& presetToken) {
    if (!activeCameraHasPtz()) return;
    const auto& cam = cameras_[activeCamIndex_];

    PtzCommand cmd;
    cmd.type = type;
    cmd.cameraIndex = activeCamIndex_;
    cmd.ptzXaddr = cam.ptzXaddr;
    cmd.profileToken = cam.ptzProfileToken;
    cmd.presetToken = presetToken;
    cmd.username = cam.username.empty() ? settings_.defaultUser : cam.username;
    cmd.password = cam.password.empty() ? settings_.defaultPass : cam.password;
    cmd.authMode = cam.onvifAuthMode;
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

void UiApp::updateSystemStatus() {
    // Local Wi-Fi IP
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

    // Battery & Charger state
    u32 pct = 100;
    if (R_SUCCEEDED(psmGetBatteryChargePercentage(&pct))) {
        batteryPct_ = pct;
    }
    PsmChargerType ct = PsmChargerType_Unconnected;
    if (R_SUCCEEDED(psmGetChargerType(&ct))) {
        batteryCharging_ = (ct != PsmChargerType_Unconnected);
    }

    // Local Clock HH:MM
    std::time_t now = std::time(nullptr);
    std::tm t{};
    localtime_r(&now, &t);
    char tbuf[16];
    std::snprintf(tbuf, sizeof(tbuf), "%02d:%02d", t.tm_hour, t.tm_min);
    clockStr_ = tbuf;

    lastSysCheckMs_ = nowMs();
}

void UiApp::renderVideoSurface(VideoSurface& surf,
                               const SDL_Rect& dstArea,
                               bool stretchToFill,
                               float digitalZoom,
                               float panX,
                               float panY) {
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
        SDL_Rect src{0, 0, surf.texW, surf.texH};
        if (digitalZoom > 1.01f) {
            int cropW = std::max(32, static_cast<int>(surf.texW / digitalZoom));
            int cropH = std::max(32, static_cast<int>(surf.texH / digitalZoom));
            int maxX = std::max(0, surf.texW - cropW);
            int maxY = std::max(0, surf.texH - cropH);
            src.x = std::max(0, std::min(maxX, static_cast<int>(panX * maxX)));
            src.y = std::max(0, std::min(maxY, static_cast<int>(panY * maxY)));
            src.w = cropW;
            src.h = cropH;
        }

        SDL_Rect dst = dstArea;
        if (!stretchToFill) {
            double scaleX = static_cast<double>(dstArea.w) / static_cast<double>(src.w);
            double scaleY = static_cast<double>(dstArea.h) / static_cast<double>(src.h);
            double scale = std::min(scaleX, scaleY);
            dst.w = static_cast<int>(src.w * scale);
            dst.h = static_cast<int>(src.h * scale);
            dst.x = dstArea.x + (dstArea.w - dst.w) / 2;
            dst.y = dstArea.y + (dstArea.h - dst.h) / 2;
        }
        SDL_RenderCopy(renderer_, surf.texture, &src, &dst);
    }
}

void UiApp::renderPtzIndicator() {
    if (!activeCameraHasPtz()) {
        // Digital zoom indicator for fixed cameras
        if (digitalZoom_ > 1.02f) {
            const int boxW = 148;
            const int boxH = 54;
            const int x = kScreenW - boxW - 22;
            const int y = kScreenH - boxH - 64;
            drawRect(x, y, boxW, boxH, kColOverlay);
            drawOutline(x, y, boxW, boxH, kColCyan, 2);
            char zbuf[32];
            std::snprintf(zbuf, sizeof(zbuf), "ZOOM %.1fx", digitalZoom_);
            drawText(fontMed_, zbuf, x + 20, y + 8, kColCyan);
            drawText(fontSmall_, "[R3] Resetar", x + 22, y + 32, kColMuted);
        }
        return;
    }

    if (!ptzMoving_ && nowMs() > ptzHudUntilMs_) return;

    const int boxW = 156;
    const int boxH = 122;
    const int x = kScreenW - boxW - 22;
    const int y = kScreenH - boxH - 64;

    drawRect(x, y, boxW, boxH, kColOverlay);
    drawOutline(x, y, boxW, boxH, ptzMoving_ ? kColCyan : kColBorder, 2);

    drawText(fontSmall_, "PTZ ANALOGICO", x + 20, y + 8, kColCyan);

    SDL_Color colUp    = (ptzLastTilt_ > 0.15f)  ? kColCyan : kColMuted;
    SDL_Color colDown  = (ptzLastTilt_ < -0.15f) ? kColCyan : kColMuted;
    SDL_Color colLeft  = (ptzLastPan_ < -0.15f)  ? kColCyan : kColMuted;
    SDL_Color colRight = (ptzLastPan_ > 0.15f)   ? kColCyan : kColMuted;

    drawText(fontMed_, "^", x + 72, y + 28, colUp);
    drawText(fontMed_, "v", x + 72, y + 66, colDown);
    drawText(fontMed_, "<", x + 40, y + 47, colLeft);
    drawText(fontMed_, ">", x + 102, y + 47, colRight);
    drawRect(x + 71, y + 54, 14, 14, ptzMoving_ ? kColGreen : kColBorder);

    if (ptzLastZoom_ > 0.1f) {
        drawText(fontSmall_, "ZOOM +", x + 50, y + 94, kColGreen);
    } else if (ptzLastZoom_ < -0.1f) {
        drawText(fontSmall_, "ZOOM -", x + 50, y + 94, kColAmber);
    } else {
        drawText(fontSmall_, "[R3] Home  [L3] Preset", x + 8, y + 94, kColMuted, boxW - 16);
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
    tourActive_ = false;
    setKeepAwake(false);
}

void UiApp::captureSnapshot() {
    if (activeCamIndex_ < 0 || activeCamIndex_ >= static_cast<int>(cameras_.size())) return;
    if (singleSurface_.texW < 16 || singleSurface_.texH < 16 || singleSurface_.yBuf.empty()) {
        showToast("Aguarde o video carregar para capturar foto.", true, 2200);
        return;
    }
    std::string savedPath;
    bool ok = snapshot::saveYuv420pAsJpeg(singleSurface_.texW, singleSurface_.texH,
                                          singleSurface_.yBuf, singleSurface_.uBuf, singleSurface_.vBuf,
                                          cameras_[activeCamIndex_].name, savedPath);
    if (ok) {
        snapshotFlashUntilMs_ = nowMs() + 180;
        showToast("Foto salva: " + savedPath, false, 3200);
        sys_utils::logMsg("SNAP", "Snapshot salvo em %s", savedPath.c_str());
    } else {
        showToast("Falha ao salvar foto no cartao SD.", true, 2500);
    }
}

void UiApp::stepAutoTour() {
    if (!tourActive_ || mode_ != ViewMode::Fullscreen || cameras_.size() < 2) return;
    if (nowMs() < tourNextSwitchMs_) return;

    int count = static_cast<int>(cameras_.size());
    for (int step = 1; step <= count; ++step) {
        int nextIdx = (activeCamIndex_ + step) % count;
        if (!cameras_[nextIdx].mainRtspUrl.empty() || !cameras_[nextIdx].subRtspUrl.empty()) {
            selectedIndex_ = nextIdx;
            bool keepTour = tourActive_;
            openFullscreen(nextIdx);
            tourActive_ = keepTour;
            tourNextSwitchMs_ = nowMs() + settings_.tourIntervalSec * 1000;
            return;
        }
    }
    tourNextSwitchMs_ = nowMs() + settings_.tourIntervalSec * 1000;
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
    if (cam.mainRtspUrl.empty() && cam.subRtspUrl.empty()) {
        editCameraCredentialsWizard(camIndex, true);
        return;
    }

    sys_utils::logMsg("UI", "Abrindo Fullscreen camIndex=%d (%s)", camIndex, cam.name.c_str());

    bool wasTour = tourActive_;
    stopAllStreams();
    tourActive_ = wasTour;
    activeCamIndex_ = camIndex;
    activeSubStream_ = false;
    digitalZoom_ = 1.0f;
    digitalPanX_ = 0.5f;
    digitalPanY_ = 0.5f;
    mode_ = ViewMode::Fullscreen;
    hudVisibleUntilMs_ = nowMs() + 5000;
    ptzMoving_ = false;
    ptzLastPan_ = 0.0f;
    ptzLastTilt_ = 0.0f;
    ptzLastZoom_ = 0.0f;
    {
        std::lock_guard<std::mutex> lk(ptzMutex_);
        activePtzPresets_.clear();
        activePtzPresetIdx_ = -1;
    }

    setKeepAwake(true);

    if (activeCameraHasPtz()) {
        ptzHudUntilMs_ = nowMs() + 4500;
        enqueuePtzCommand(PtzCmdType::LoadPresets);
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
    setKeepAwake(true);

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
        updateSystemStatus();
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

            auto res = onvif::autoResolveDevice(dev, defUser, defPass, true);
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

void UiApp::startAuthResolveAsync(int camIndex,
                                  const std::string& user,
                                  const std::string& pass,
                                  const std::string& customName,
                                  bool openOnSuccess) {
    if (authBusy_.load() || camIndex < 0 || camIndex >= static_cast<int>(cameras_.size())) return;

    CameraEntry camCopy = cameras_[camIndex];
    authThread_.join();
    authBusy_.store(true);
    {
        std::lock_guard<std::mutex> lk(authMutex_);
        authProgressText_ = "Autenticando " + (camCopy.ip.empty() ? camCopy.name : camCopy.ip) + " (ONVIF + RTSP)...";
        authDoneReady_ = false;
        authSuccess_ = false;
        authOpenOnSuccess_ = openOnSuccess;
        authTargetCamIdx_ = camIndex;
        authUserUsed_ = user;
        authPassUsed_ = pass;
        authBuiltEntries_.clear();
        authResultMsg_.clear();
    }

    bool started = authThread_.start(512 * 1024, [this, camCopy, user, pass, customName]() {
        std::vector<CameraEntry> built;
        bool ok = false;
        std::string msg;

        // If the camera has an IP or ONVIF XAddr, run full multi-strategy ONVIF + RTSP Digest resolver
        if (!camCopy.xaddr.empty() || !camCopy.ip.empty()) {
            onvif::DiscoveredDevice dev;
            dev.ip = camCopy.ip;
            dev.port = camCopy.onvifPort;
            dev.rtspPort = camCopy.rtspPort > 0 ? camCopy.rtspPort : 554;
            dev.hasRtspPort = true;
            dev.xaddr = camCopy.xaddr;
            dev.name = !customName.empty() ? customName : camCopy.name;
            dev.hardware = camCopy.model;

            auto res = onvif::autoResolveDevice(dev, user, pass, false);
            if (res.ok && !res.profiles.empty()) {
                built = onvif::buildCameraEntries(dev, res);
                if (!customName.empty() && built.size() == 1) {
                    built.front().name = customName;
                }
                ok = true;
                msg = "Autenticado com sucesso! (" + std::to_string(built.size()) +
                      (built.size() > 1 ? " canais)" : " camera)");
            } else if (!camCopy.mainRtspUrl.empty()) {
                // Fallback: update credentials directly in existing RTSP URLs
                CameraEntry updated = camCopy;
                if (!customName.empty()) updated.name = customName;
                updated.username = user;
                updated.password = pass;
                updated.mainRtspUrl = replaceRtspUrlCredentials(camCopy.mainRtspUrl, user, pass);
                if (!camCopy.subRtspUrl.empty()) {
                    updated.subRtspUrl = replaceRtspUrlCredentials(camCopy.subRtspUrl, user, pass);
                }
                built.push_back(std::move(updated));
                ok = true;
                msg = "Credenciais atualizadas na URL RTSP!";
            } else {
                msg = res.errorMessage.empty()
                          ? "Falha na autenticacao. Verifique usuario e senha/chave de acesso."
                          : res.errorMessage;
            }
        } else {
            // Manual RTSP URL without IP field
            CameraEntry updated = camCopy;
            if (!customName.empty()) updated.name = customName;
            updated.username = user;
            updated.password = pass;
            updated.mainRtspUrl = replaceRtspUrlCredentials(camCopy.mainRtspUrl, user, pass);
            if (!camCopy.subRtspUrl.empty()) {
                updated.subRtspUrl = replaceRtspUrlCredentials(camCopy.subRtspUrl, user, pass);
            }
            built.push_back(std::move(updated));
            ok = true;
            msg = "Credenciais atualizadas!";
        }

        std::lock_guard<std::mutex> lk(authMutex_);
        authSuccess_ = ok;
        authBuiltEntries_ = std::move(built);
        authResultMsg_ = msg;
        authDoneReady_ = true;
        authBusy_.store(false);
    });

    if (!started) {
        authBusy_.store(false);
        showToast("Falha ao iniciar autenticacao.", true);
    }
}

void UiApp::startUpdateCheck(bool autoInstallIfAvailable, bool silentIfUpToDate) {
    if (updateBusy_.load()) {
        if (!silentIfUpToDate) showToast("Verificacao de atualizacao ja em andamento...", false, 2000);
        return;
    }
    if (settings_.githubRepo.empty()) {
        if (!silentIfUpToDate) {
            showToast("Configure o repositorio GitHub em [-] Config/GitHub (ex: feliphexp/fns-dvr).", true, 4500);
        }
        return;
    }
    if (!wifiConnected_) {
        updateSystemStatus();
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
                    return c.id == entry.id || (!entry.ip.empty() && c.ip == entry.ip && c.channel == entry.channel);
                });
                if (it != cameras_.end()) {
                    // Don't overwrite a previously resolved camera with an unresolved entry!
                    if (it->onvifResolved && !entry.onvifResolved) continue;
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

    // 2. Poll Async Single-Camera Auth result
    {
        bool authDone = false;
        bool ok = false;
        bool openAfter = false;
        int idx = -1;
        std::string userUsed, passUsed, msg;
        std::vector<CameraEntry> built;

        {
            std::lock_guard<std::mutex> lk(authMutex_);
            if (authDoneReady_) {
                authDone = true;
                ok = authSuccess_;
                openAfter = authOpenOnSuccess_;
                idx = authTargetCamIdx_;
                userUsed = authUserUsed_;
                passUsed = authPassUsed_;
                msg = authResultMsg_;
                built = std::move(authBuiltEntries_);
                authDoneReady_ = false;
            }
        }

        if (authDone) {
            authThread_.join();
            if (ok && !built.empty() && idx >= 0 && idx < static_cast<int>(cameras_.size())) {
                settings_.defaultUser = userUsed;
                settings_.defaultPass = passUsed;
                cameras_[idx] = built.front();
                for (std::size_t k = 1; k < built.size(); ++k) {
                    auto it = std::find_if(cameras_.begin(), cameras_.end(), [&](const CameraEntry& c) {
                        return c.id == built[k].id;
                    });
                    if (it != cameras_.end()) *it = built[k];
                    else cameras_.push_back(built[k]);
                }
                config_store::save(settings_, cameras_);
                showToast(msg, false, 3200);
                if (openAfter && (!cameras_[idx].mainRtspUrl.empty() || !cameras_[idx].subRtspUrl.empty())) {
                    openFullscreen(idx);
                }
            } else {
                showToast(msg, true, 5000);
            }
        }
    }

    // 3. Poll GitHub Release check result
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

    // 4. Poll GitHub Update install result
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

void UiApp::editCameraCredentialsWizard(int camIndex, bool openOnSuccess) {
    if (camIndex < 0 || camIndex >= static_cast<int>(cameras_.size())) return;
    if (authBusy_.load()) {
        showToast("Aguarde a autenticacao atual terminar...", false, 2000);
        return;
    }

    const CameraEntry& cam = cameras_[camIndex];
    std::string user = cam.username.empty() ? settings_.defaultUser : cam.username;
    std::string pass = cam.password.empty() ? settings_.defaultPass : cam.password;
    std::string name = cam.name;

    std::string label = cam.ip.empty() ? cam.name : (cam.name + " - " + cam.ip);
    if (!swkbd_helper::promptText("Usuario (" + label + ")",
                                  "Padrao: admin (texto visivel para conferir)",
                                  user, user, false, false, 64)) {
        return;
    }
    if (!swkbd_helper::promptText("Senha / Chave de Acesso (" + label + ")",
                                  "Em Intelbras Mibo use a Chave de Acesso da etiqueta (maiusculas/numeros)",
                                  pass, pass, false, false, 64)) {
        return;
    }
    if (!openOnSuccess) {
        swkbd_helper::promptText("Nome da Camera (Opcional)",
                                 "Apelido exibido na lista e no HUD",
                                 name, name, false, false, 48);
    }

    startAuthResolveAsync(camIndex, user, pass, name, openOnSuccess);
}

void UiApp::runIntelbrasWizard() {
    std::string dvrName = "DVR Intelbras";
    std::string ip = "192.168.1.100";
    std::string portStr = "554";
    std::string user = settings_.defaultUser;
    std::string pass = settings_.defaultPass;
    std::string chStr = "4";

    if (!swkbd_helper::promptText("DVR Intelbras - IP Local",
                                  "Ex: 192.168.68.100 (MHDX / NVD / Multi HD)",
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
                                  "Senha de acesso RTSP do DVR (visivel para conferir)",
                                  pass, pass, false, false, 64)) {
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
                                  pass, pass, false, false, 64)) {
        return;
    }
    swkbd_helper::promptText("Repositorio GitHub (Auto-Update)",
                             "Ex: feliphexp/fns-dvr (deixe vazio para desativar)",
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

    // Applet / Full RAM pill
    SDL_Color memCol = isAppletMode_ ? kColAmber : kColGreen;
    drawRect(568, 16, 108, 32, kColCard);
    drawOutline(568, 16, 108, 32, memCol, 1);
    drawText(fontSmall_, isAppletMode_ ? "APPLET" : "FULL RAM", 582, 22, memCol);

    // Wi-Fi IP pill
    std::string ipBadge = wifiConnected_ ? ("Wi-Fi: " + localIpStr_) : "Sem Wi-Fi";
    SDL_Color ipCol = wifiConnected_ ? kColGreen : kColRed;
    drawRect(686, 16, 194, 32, kColCard);
    drawOutline(686, 16, 194, 32, ipCol, 1);
    drawText(fontSmall_, ipBadge, 698, 22, ipCol, 174);

    // Transport | Decoder pill
    std::string modeBadge = std::string(settings_.transport == RtspTransport::TCP ? "TCP" : "UDP") +
                            " | " +
                            (settings_.decoderMode == DecoderMode::HardwareNVTegra ? "NVDEC" : "SW");
    drawRect(890, 16, 114, 32, kColCard);
    drawOutline(890, 16, 114, 32, kColBorder, 1);
    drawText(fontSmall_, modeBadge, 904, 22, kColCyan);

    // Battery & Clock pill
    char sysBuf[48];
    std::snprintf(sysBuf, sizeof(sysBuf), "%u%%%s  %s",
                  batteryPct_, batteryCharging_ ? "+" : "", clockStr_.c_str());
    SDL_Color batCol = (batteryPct_ <= 20 && !batteryCharging_) ? kColRed :
                       (batteryCharging_ ? kColGreen : kColWhite);
    drawRect(1014, 16, 134, 32, kColCard);
    drawOutline(1014, 16, 134, 32, kColBorder, 1);
    drawText(fontSmall_, sysBuf, 1026, 22, batCol);

    // Camera count pill
    std::string countBadge = std::to_string(cameras_.size()) + " cams";
    drawRect(1158, 16, 100, 32, kColCard);
    drawOutline(1158, 16, 100, 32, kColBorder, 1);
    drawText(fontSmall_, countBadge, 1174, 22, kColWhite);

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

    if (scanning_.load() || authBusy_.load()) {
        drawRect(24, contentTop, kScreenW - 48, 46, {10, 35, 48, 255});
        drawOutline(24, contentTop, kScreenW - 48, 46, kColCyan, 2);
        std::string progress;
        if (authBusy_.load()) {
            std::lock_guard<std::mutex> lk(authMutex_);
            progress = authProgressText_;
        } else {
            std::lock_guard<std::mutex> lk(scanMutex_);
            progress = scanProgressText_;
        }
        int dots = static_cast<int>((nowMs() / 300) % 4);
        std::string anim(dots, '.');
        std::string label = authBusy_.load() ? "AUTENTICANDO" : "AUTO-CONFIGURANDO";
        drawText(fontMed_, label + anim + "  " + progress, 42, contentTop + 11, kColCyan, kScreenW - 96);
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
            drawText(fontMed_, "- Cameras ONVIF (v1/v2) e rotativas PTZ (controle no analogico)", boxX + 54, boxY + 138, kColMuted);
            drawText(fontMed_, "- DVRs / NVRs Intelbras (MHDX, NVD, Mibo) e streams RTSP", boxX + 54, boxY + 174, kColMuted);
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
                                         : ("Pressione [A] ou [L3] para informar usuario/senha (" + cam.ip + ")");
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
        "[A] Abrir  [L3] Editar Senha  [Y] Buscar  [X] +Intelbras  [L] +RTSP  [R] Grade 2x2  [-] Config  [R3] Update  [ZL] Excluir  [+] Sair";
    drawText(fontSmall_, footer, 14, kScreenH - 37, kColWhite, kScreenW - 28);

    renderUpdateOverlay();
    renderToast();
}

void UiApp::renderFullscreen() {
    SDL_SetRenderDrawColor(renderer_, 0, 0, 0, 255);
    SDL_RenderClear(renderer_);

    SDL_Rect fullRect{0, 0, kScreenW, kScreenH};
    renderVideoSurface(singleSurface_, fullRect, settings_.stretchToFill,
                       activeCameraHasPtz() ? 1.0f : digitalZoom_,
                       digitalPanX_, digitalPanY_);

    // Subtle snapshot shutter flash
    if (nowMs() < snapshotFlashUntilMs_) {
        drawRect(0, 0, kScreenW, kScreenH, {255, 255, 255, 110});
    }

    // Auto-Tour countdown progress bar at very top (2px OLED-friendly line)
    if (tourActive_) {
        int64_t rem = std::max<int64_t>(0, tourNextSwitchMs_ - nowMs());
        int64_t total = std::max<int64_t>(1000, settings_.tourIntervalSec * 1000);
        int barW = static_cast<int>((kScreenW * (total - rem)) / total);
        drawRect(0, 0, kScreenW, 3, {20, 40, 34, 255});
        drawRect(0, 0, barW, 3, kColGreen);
    }

    StreamStats st = singleSurface_.player ? singleSurface_.player->getStats() : StreamStats{};
    bool showHud = (nowMs() < hudVisibleUntilMs_) || !st.connected;

    if (!st.connected) {
        int boxW = 680;
        int boxH = 154;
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
            drawText(fontSmall_, truncateWithEllipsis(st.errorText, 78), boxX + 24, boxY + 92, kColRed, boxW - 48);
            drawText(fontSmall_, "Dica: Volte com [B] e clique [L3] para editar a senha ou [Y] para TCP/UDP",
                     boxX + 24, boxY + 118, kColMuted, boxW - 48);
        } else {
            drawText(fontSmall_, "Dica: Pressione [Y] para alternar TCP/UDP ou [X] para Sub-Stream",
                     boxX + 24, boxY + 100, kColMuted, boxW - 48);
        }
    }

    renderPtzIndicator();

    if (showHud && activeCamIndex_ >= 0 && activeCamIndex_ < static_cast<int>(cameras_.size())) {
        const auto& cam = cameras_[activeCamIndex_];

        drawRect(0, 3, kScreenW, 57, kColHudBg);

        bool pulse = ((nowMs() / 600) % 2) == 0;
        SDL_Color dotCol = st.connected ? (pulse ? kColRed : SDL_Color{150, 30, 30, 255}) : kColAmber;
        drawRect(22, 23, 14, 14, dotCol);

        std::string title = cam.name + "  (" + std::to_string(activeCamIndex_ + 1) + "/" +
                            std::to_string(cameras_.size()) + ")";
        if (tourActive_) title += "  [PATRULHA]";
        drawText(fontMed_, truncateWithEllipsis(title, 42), 46, 18, kColWhite, 550);

        char tel[220];
        std::snprintf(tel, sizeof(tel), "%s | %dx%d | %.1f fps | %.0f kbps | %s | %s | %s | %s",
                      st.codecName.empty() ? "---" : st.codecName.c_str(),
                      st.width, st.height,
                      st.fps, st.kbps,
                      activeSubStream_ ? "EXTRA" : "MAIN",
                      settings_.transport == RtspTransport::TCP ? "TCP" : "UDP",
                      st.usingHwAccel ? "NVDEC" : "SW",
                      clockStr_.c_str());
        int tw = measureTextWidth(fontSmall_, tel);
        drawText(fontSmall_, tel, std::max(580, kScreenW - tw - 20), 21, kColCyan);

        drawRect(0, kScreenH - 48, kScreenW, 48, kColHudBg);
        std::string hints;
        if (activeCameraHasPtz()) {
            hints = "[Analogico] PTZ  [ZL+Anlg] Zoom  [L3] Presets  [R3] Home  [-] Foto  [+] Patrulha  [X] HD/Sub  [Y] TCP/UDP  [B] Lista";
        } else {
            hints = "[ZL+Anlg] Zoom Digital  [R3] Reset  [-] Foto  [+] Patrulha  [L/R] Cam  [X] HD/Sub  [Y] TCP/UDP  [ZR] NVDEC  [B] Lista";
        }
        drawText(fontSmall_, hints, 16, kScreenH - 33, kColWhite, kScreenW - 32);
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

    char rightInfo[48];
    std::snprintf(rightInfo, sizeof(rightInfo), "%u%%%s  |  %s",
                  batteryPct_, batteryCharging_ ? "+" : "", clockStr_.c_str());
    int rw = measureTextWidth(fontSmall_, rightInfo);
    drawText(fontSmall_, rightInfo, kScreenW - rw - 20, 12, kColMuted);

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
    } else if (kDown & HidNpadButton_StickL) {
        if (count > 0) editCameraCredentialsWizard(selectedIndex_, false);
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
        if (scanning_.load() || authBusy_.load()) contentTop += 58;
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
        if (tourActive_) tourNextSwitchMs_ = nowMs() + settings_.tourIntervalSec * 1000;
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
        if (tourActive_) tourNextSwitchMs_ = nowMs() + settings_.tourIntervalSec * 1000;
        return;
    }

    if (kDown & HidNpadButton_Minus) {
        captureSnapshot();
    } else if (kDown & HidNpadButton_Plus) {
        if (count < 2) {
            showToast("Cadastre 2+ cameras para usar o Modo Patrulha.", false, 2400);
        } else {
            tourActive_ = !tourActive_;
            tourNextSwitchMs_ = nowMs() + settings_.tourIntervalSec * 1000;
            showToast(tourActive_
                          ? ("Modo Patrulha ATIVO (troca a cada " + std::to_string(settings_.tourIntervalSec) + "s)")
                          : "Modo Patrulha desativado",
                      false, 2500);
        }
    } else if (kDown & HidNpadButton_X) {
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
        } else if (digitalZoom_ > 1.01f) {
            digitalZoom_ = 1.0f;
            digitalPanX_ = 0.5f;
            digitalPanY_ = 0.5f;
            showToast("Zoom Digital resetado (1.0x)", false, 1800);
        }
    } else if (kDown & HidNpadButton_StickL) {
        if (activeCameraHasPtz()) {
            std::string token, pname;
            {
                std::lock_guard<std::mutex> lk(ptzMutex_);
                if (!activePtzPresets_.empty()) {
                    activePtzPresetIdx_ = (activePtzPresetIdx_ + 1) % static_cast<int>(activePtzPresets_.size());
                    token = activePtzPresets_[activePtzPresetIdx_].token;
                    pname = activePtzPresets_[activePtzPresetIdx_].name;
                }
            }
            if (!token.empty()) {
                enqueuePtzCommand(PtzCmdType::GotoPreset, 0.0f, 0.0f, 0.0f, token);
                ptzHudUntilMs_ = nowMs() + 2500;
                showToast("PTZ Preset: " + pname, false, 2200);
            } else {
                showToast("Nenhum preset PTZ salvo nesta camera.", false, 2200);
            }
        }
    } else if (kDown & (HidNpadButton_Up | HidNpadButton_Down)) {
        if (nowMs() < hudVisibleUntilMs_ - 4000) {
            hudVisibleUntilMs_ = 0;
        }
    }

    if (kDown & HidNpadButton_ZL) {
        zlUsedForZoom_ = false;
    }

    float lx = static_cast<float>(lStick.x) / 32767.0f;
    float ly = static_cast<float>(lStick.y) / 32767.0f;
    float rx = static_cast<float>(rStick.x) / 32767.0f;
    float ry = static_cast<float>(rStick.y) / 32767.0f;

    float lMag = std::sqrt(lx * lx + ly * ly);
    float rMag = std::sqrt(rx * rx + ry * ry);
    float useX = (lMag >= rMag) ? lx : rx;
    float useY = (lMag >= rMag) ? ly : ry;
    bool zlHeld = (kHeld & HidNpadButton_ZL) != 0;

    if (activeCameraHasPtz()) {
        float pan = 0.0f, tilt = 0.0f, zoom = 0.0f;
        if (zlHeld) {
            zoom = applyDeadzone(useY, 0.25f);
            if (std::fabs(zoom) > 0.01f) zlUsedForZoom_ = true;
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
    } else {
        // Digital Zoom (ZL + Stick Y) & Pan (Stick X/Y when zoomed) for fixed cameras!
        if (zlHeld && std::fabs(useY) > 0.22f) {
            digitalZoom_ = std::max(1.0f, std::min(4.0f, digitalZoom_ + useY * 0.045f));
            zlUsedForZoom_ = true;
        } else if (digitalZoom_ > 1.02f) {
            if (std::fabs(useX) > 0.20f) {
                digitalPanX_ = std::max(0.0f, std::min(1.0f, digitalPanX_ + useX * 0.02f));
            }
            if (std::fabs(useY) > 0.20f) {
                digitalPanY_ = std::max(0.0f, std::min(1.0f, digitalPanY_ - useY * 0.02f));
            }
        }
    }

    // Short press on ZL (without zooming) toggles Aspect Ratio
    if (!(kHeld & HidNpadButton_ZL) && (padGetButtonsUp(&pad_) & HidNpadButton_ZL) && !zlUsedForZoom_) {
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

        if ((nowMs() - lastSysCheckMs_) > 5000) {
            updateSystemStatus();
        }

        if (pendingAutoOpen_ && frameCounter_ >= 3 && !updateDownloading_.load()) {
            pendingAutoOpen_ = false;
            autoOpenReadyCameras();
        }

        pollAsyncTasks();
        stepAutoTour();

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
