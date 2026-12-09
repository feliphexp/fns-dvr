#include "ui_app.hpp"
#include "config_store.hpp"
#include "intelbras.hpp"
#include "snapshot.hpp"
#include "swkbd_helper.hpp"
#include "ui_theme.hpp"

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

enum TouchActionId {
    kActOpen = 1,
    kActEditCreds = 2,
    kActScan = 3,
    kActIntelbras = 4,
    kActManualRtsp = 5,
    kActQuadGrid = 6,
    kActSettings = 7,
    kActUpdate = 8,
    kActDelete = 9
};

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
        fontTitle_ = TTF_OpenFontRW(SDL_RWFromConstMem(stdFont.address, static_cast<int>(stdFont.size)), 1, 25);
        fontMed_   = TTF_OpenFontRW(SDL_RWFromConstMem(stdFont.address, static_cast<int>(stdFont.size)), 1, 18);
        fontSmall_ = TTF_OpenFontRW(SDL_RWFromConstMem(stdFont.address, static_cast<int>(stdFont.size)), 1, 14);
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

    if (textCache_.size() > 260) {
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
        localIpStr_ = "Offline";
        wifiConnected_ = false;
    }

    u32 pct = 100;
    if (R_SUCCEEDED(psmGetBatteryChargePercentage(&pct))) {
        batteryPct_ = pct;
    }
    PsmChargerType ct = PsmChargerType_Unconnected;
    if (R_SUCCEEDED(psmGetChargerType(&ct))) {
        batteryCharging_ = (ct != PsmChargerType_Unconnected);
    }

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
    using namespace ui_theme;

    if (!activeCameraHasPtz()) {
        if (digitalZoom_ > 1.02f) {
            const int boxW = 152;
            const int boxH = 58;
            const int x = kScreenW - boxW - 22;
            const int y = kScreenH - boxH - 76;
            fillRoundedRect(renderer_, x, y, boxW, boxH, 14, kSurfaceGlass);
            drawRoundedOutline(renderer_, x, y, boxW, boxH, 14, kAccentCyan, 2);
            char zbuf[32];
            std::snprintf(zbuf, sizeof(zbuf), "ZOOM %.1fx", digitalZoom_);
            drawText(fontMed_, zbuf, x + 22, y + 8, kAccentCyan);
            drawText(fontSmall_, "[R3] Resetar", x + 28, y + 34, kTextSecondary);
        }
        return;
    }

    if (!ptzMoving_ && nowMs() > ptzHudUntilMs_) return;

    // Tactical Circular PTZ Compass Radar in bottom-right corner
    const int boxW = 160;
    const int boxH = 148;
    const int x = kScreenW - boxW - 22;
    const int y = kScreenH - boxH - 76;
    const int cx = x + boxW / 2;
    const int cy = y + 74;
    const int rad = 42;

    fillRoundedRect(renderer_, x, y, boxW, boxH, 18, kSurfaceGlass);
    drawRoundedOutline(renderer_, x, y, boxW, boxH, 18, ptzMoving_ ? kAccentCyan : kBorderGlass, ptzMoving_ ? 2 : 1);

    drawText(fontSmall_, "CONTROLE PTZ", x + 31, y + 8, kAccentCyan);

    // Radar dial rings + crosshairs
    fillCircle(renderer_, cx, cy, rad, {8, 14, 24, 220});
    drawCircleOutline(renderer_, cx, cy, rad, ptzMoving_ ? kAccentCyan : kBorderSubtle, 2);
    drawCircleOutline(renderer_, cx, cy, rad / 2, {42, 62, 88, 120}, 1);

    SDL_SetRenderDrawColor(renderer_, 52, 74, 104, 140);
    SDL_RenderDrawLine(renderer_, cx - rad + 4, cy, cx + rad - 4, cy);
    SDL_RenderDrawLine(renderer_, cx, cy - rad + 4, cx, cy + rad - 4);

    // Real-time analog stick vector dot!
    int dotX = cx + static_cast<int>(ptzLastPan_ * (rad - 10));
    int dotY = cy - static_cast<int>(ptzLastTilt_ * (rad - 10));
    if (ptzMoving_) {
        SDL_SetRenderDrawColor(renderer_, kAccentCyan.r, kAccentCyan.g, kAccentCyan.b, 200);
        SDL_RenderDrawLine(renderer_, cx, cy, dotX, dotY);
        fillCircle(renderer_, dotX, dotY, 10, {0, 212, 255, 85});
        fillCircle(renderer_, dotX, dotY, 6, kAccentCyan);
    } else {
        fillCircle(renderer_, cx, cy, 5, kAccentEmerald);
    }

    if (ptzLastZoom_ > 0.1f) {
        drawText(fontSmall_, "ZOOM IN (+)", x + 40, y + 122, kAccentEmerald);
    } else if (ptzLastZoom_ < -0.1f) {
        drawText(fontSmall_, "ZOOM OUT (-)", x + 36, y + 122, kAccentAmber);
    } else {
        drawText(fontSmall_, "[R3] Home  [L3] Preset", x + 12, y + 122, kTextSecondary, boxW - 24);
    }
}

void UiApp::renderUpdateOverlay() {
    if (!updateDownloading_.load()) return;
    using namespace ui_theme;

    const int boxW = 680;
    const int boxH = 176;
    const int x = (kScreenW - boxW) / 2;
    const int y = (kScreenH - boxH) / 2;

    drawRect(0, 0, kScreenW, kScreenH, {0, 0, 0, 185});
    drawElevatedCard(renderer_, x, y, boxW, boxH, 18, true, kAccentCyan);

    drawLensEmblem(renderer_, x + 46, y + 52, 22, kAccentCyan, true, false);
    drawText(fontTitle_, "Atualizando FNS DVR via GitHub", x + 82, y + 26, kTextPrimary);

    std::string status;
    {
        std::lock_guard<std::mutex> lk(updateMutex_);
        status = updateStatusText_;
    }
    drawText(fontMed_, status, x + 82, y + 62, kAccentCyan, boxW - 104);

    int pct = std::max(0, std::min(100, updateProgressPct_.load()));
    int barX = x + 32;
    int barY = y + 114;
    int barW = boxW - 64;
    int barH = 24;
    fillRoundedRect(renderer_, barX, barY, barW, barH, 12, kSurfacePill);
    drawRoundedOutline(renderer_, barX, barY, barW, barH, 12, kBorderSubtle, 1);
    if (pct > 0) {
        int fw = std::max(16, (barW - 4) * pct / 100);
        fillGradientH(renderer_, barX + 2, barY + 2, fw, barH - 4, kAccentCyan, kAccentEmerald);
    }
    drawText(fontSmall_, "Validacao NRO0 automatica — nao desligue o console.", x + 32, y + 146, kTextDim);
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

        if (!scanCancel_.load() && !myIp.empty() && myIp != "Offline") {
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

    // 1. ONVIF/Subnet scan results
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

    // 2. Async Single-Camera Auth result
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

    // 3. GitHub Release check result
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

    // 4. GitHub Update install result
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
    using namespace ui_theme;

    auto drawTextCb = [this](TTF_Font* f, const std::string& s, int x, int y, SDL_Color c, int mw) {
        drawText(f, s, x, y, c, mw);
    };
    auto measureCb = [this](TTF_Font* f, const std::string& s) {
        return measureTextWidth(f, s);
    };

    browserTouchActions_.clear();

    // Obsidian Tactical OLED Gradient Backdrop
    fillGradientV(renderer_, 0, 0, kScreenW, kScreenH, kBgTop, kBgBottom);

    // Subtle top ambient sheen
    drawRect(0, 0, kScreenW, 68, kSurfaceBar);
    fillGradientH(renderer_, 0, 67, kScreenW, 2, kAccentCyan, kAccentEmerald);

    // Brand Lens Emblem + Title + Version Pill
    drawLensEmblem(renderer_, 42, 34, 18, kAccentCyan, true, false);
    drawText(fontTitle_, "FNS DVR", 72, 18, kTextPrimary);
    drawPillTag(renderer_, fontSmall_, drawTextCb, measureCb,
                192, 23, "v" APP_VERSION, {14, 34, 48, 255}, kAccentCyan, kAccentCyan);

    // Right-side status cluster (clean rounded pills with graphic icons)
    int rx = kScreenW - 20;

    // 1. Battery + Clock pill
    {
        char batTxt[32];
        std::snprintf(batTxt, sizeof(batTxt), "%u%%  %s", batteryPct_, clockStr_.c_str());
        int tw = measureTextWidth(fontSmall_, batTxt);
        int pw = tw + 50;
        rx -= pw;
        fillRoundedRect(renderer_, rx, 17, pw, 34, 17, kSurfacePill);
        drawRoundedOutline(renderer_, rx, 17, pw, 34, 17, kBorderSubtle, 1);
        drawBatteryIcon(renderer_, rx + 12, 26, static_cast<int>(batteryPct_), batteryCharging_);
        drawText(fontSmall_, batTxt, rx + 42, 25, kTextPrimary);
        rx -= 10;
    }

    // 2. Transport | Decoder pill
    {
        std::string modeStr = std::string(settings_.transport == RtspTransport::TCP ? "TCP" : "UDP") +
                              " • " +
                              (settings_.decoderMode == DecoderMode::HardwareNVTegra ? "NVDEC" : "SW");
        int pw = measureTextWidth(fontSmall_, modeStr) + 24;
        rx -= pw;
        fillRoundedRect(renderer_, rx, 17, pw, 34, 17, kSurfacePill);
        drawRoundedOutline(renderer_, rx, 17, pw, 34, 17, kBorderSubtle, 1);
        drawText(fontSmall_, modeStr, rx + 12, 25, kAccentCyan);
        rx -= 10;
    }

    // 3. Wi-Fi + IP pill
    {
        int pw = measureTextWidth(fontSmall_, localIpStr_) + 46;
        rx -= pw;
        fillRoundedRect(renderer_, rx, 17, pw, 34, 17, kSurfacePill);
        drawRoundedOutline(renderer_, rx, 17, pw, 34, 17, wifiConnected_ ? SDL_Color{22, 92, 68, 255} : kAccentRed, 1);
        drawWifiIcon(renderer_, rx + 12, 26, wifiConnected_);
        drawText(fontSmall_, localIpStr_, rx + 36, 25, wifiConnected_ ? kAccentEmerald : kAccentRed);
        rx -= 10;
    }

    // 4. Memory Mode pill (FULL RAM / APPLET)
    {
        std::string mTxt = isAppletMode_ ? "APPLET" : "FULL RAM";
        SDL_Color mCol = isAppletMode_ ? kAccentAmber : kAccentEmerald;
        int pw = measureTextWidth(fontSmall_, mTxt) + 22;
        rx -= pw;
        fillRoundedRect(renderer_, rx, 17, pw, 34, 17, kSurfacePill);
        drawRoundedOutline(renderer_, rx, 17, pw, 34, 17, mCol, 1);
        drawText(fontSmall_, mTxt, rx + 11, 25, mCol);
    }

    int contentTop = 84;

    // GitHub Update Banner
    if (latestRelease_.ok && latestRelease_.updateAvailable && !updateDownloading_.load()) {
        fillRoundedRect(renderer_, 26, contentTop, kScreenW - 52, 42, 12, {10, 44, 34, 255});
        drawRoundedOutline(renderer_, 26, contentTop, kScreenW - 52, 42, 12, kAccentEmerald, 1);
        std::string updBanner = "Nova versao disponivel no GitHub: " + latestRelease_.latestVersion +
                                "  —  Pressione [R3] ou toque aqui para atualizar automaticamente!";
        drawText(fontMed_, updBanner, 46, contentTop + 10, kAccentEmerald, kScreenW - 92);
        browserTouchActions_.push_back({SDL_Rect{26, contentTop, kScreenW - 52, 42}, kActUpdate});
        contentTop += 52;
    }

    // Animated Radar Banner during ONVIF scan / single-camera auth
    if (scanning_.load() || authBusy_.load()) {
        fillRoundedRect(renderer_, 26, contentTop, kScreenW - 52, 52, 14, {10, 32, 48, 255});
        drawRoundedOutline(renderer_, 26, contentTop, kScreenW - 52, 52, 14, kAccentCyan, 1);
        drawRadarSpinner(renderer_, 56, contentTop + 26, 17, nowMs(), kAccentCyan);

        std::string progress;
        if (authBusy_.load()) {
            std::lock_guard<std::mutex> lk(authMutex_);
            progress = authProgressText_;
        } else {
            std::lock_guard<std::mutex> lk(scanMutex_);
            progress = scanProgressText_;
        }
        std::string title = authBusy_.load() ? "AUTENTICANDO CAMERA" : "AUTO-CONFIGURACAO ATIVA";
        drawText(fontSmall_, title, 86, contentTop + 7, kAccentCyan);
        drawText(fontMed_, progress, 86, contentTop + 24, kTextPrimary, kScreenW - 130);
        contentTop += 64;
    }

    const int contentBottom = kScreenH - 68;

    if (cameras_.empty()) {
        // Studio-grade Empty / Onboarding Dashboard Card
        int boxW = 900;
        int boxH = 340;
        int boxX = (kScreenW - boxW) / 2;
        int boxY = contentTop + (contentBottom - contentTop - boxH) / 2;

        drawElevatedCard(renderer_, boxX, boxY, boxW, boxH, 20, scanning_.load(), kAccentCyan);

        // Left visual centerpiece
        if (scanning_.load()) {
            drawRadarSpinner(renderer_, boxX + 125, boxY + 170, 68, nowMs(), kAccentCyan);
        } else {
            drawLensEmblem(renderer_, boxX + 125, boxY + 170, 62, kAccentCyan, true, true);
        }

        int tx = boxX + 235;
        if (scanning_.load()) {
            drawText(fontTitle_, "Descobrindo suas cameras...", tx, boxY + 48, kAccentCyan);
            drawText(fontMed_, "Aguarde enquanto o FNS DVR configura tudo sozinho:", tx, boxY + 94, kTextPrimary);
            drawText(fontMed_, "• Cameras ONVIF v1/v2 e rotativas PTZ (controle analogico)", tx, boxY + 140, kTextSecondary);
            drawText(fontMed_, "• DVRs / NVRs Intelbras (MHDX, NVD, Mibo) na sub-rede", tx, boxY + 174, kTextSecondary);
            drawText(fontMed_, "• Abertura direta da visualizacao assim que finalizar", tx, boxY + 208, kAccentEmerald);
        } else {
            drawText(fontTitle_, "Bem-vindo ao FNS DVR", tx, boxY + 38, kTextPrimary);
            drawText(fontMed_, "Toque ou pressione um botao para conectar suas cameras:", tx, boxY + 78, kTextSecondary);

            struct QuickRow { const char* btn; const char* txt; SDL_Color col; int act; };
            const QuickRow rows[3] = {
                {"Y", "Auto-configurar cameras ONVIF / RTSP na rede local", kAccentCyan, kActScan},
                {"X", "Adicionar DVR / NVR Intelbras (4, 8, 16 ou 32 canais)", kAccentAmber, kActIntelbras},
                {"L", "Adicionar stream RTSP manual  |  [-] Credenciais & GitHub", kAccentEmerald, kActManualRtsp},
            };
            for (int r = 0; r < 3; ++r) {
                int ry = boxY + 126 + r * 58;
                SDL_Rect rowRect{tx, ry, boxW - 270, 46};
                fillRoundedRect(renderer_, rowRect.x, rowRect.y, rowRect.w, rowRect.h, 12, kSurfacePill);
                drawRoundedOutline(renderer_, rowRect.x, rowRect.y, rowRect.w, rowRect.h, 12, kBorderSubtle, 1);
                drawJoyConHint(renderer_, fontSmall_, drawTextCb, measureCb,
                               rowRect.x + 14, rowRect.y + 11, rows[r].btn, rows[r].txt, rows[r].col, kTextPrimary);
                browserTouchActions_.push_back({rowRect, rows[r].act});
            }
        }
    } else {
        // Section header bar above camera grid
        char secLabel[96];
        std::snprintf(secLabel, sizeof(secLabel), "DISPOSITIVOS NA REDE  (%zu)", cameras_.size());
        drawText(fontSmall_, secLabel, 30, contentTop - 2, kTextDim);

        int gridTop = contentTop + 22;
        constexpr int cols = 2;
        constexpr int marginX = 26;
        constexpr int gapX = 20;
        constexpr int gapY = 16;
        constexpr int cardW = (kScreenW - 2 * marginX - gapX) / cols;
        constexpr int cardH = 132;
        int visibleRows = std::max(1, (contentBottom - gridTop) / (cardH + gapY));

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
            int y = gridTop + row * (cardH + gapY);

            const auto& cam = cameras_[i];
            bool selected = (i == selectedIndex_);
            bool isPtz = (cam.ptzSupported || !cam.ptzXaddr.empty());
            bool needsPass = (!cam.onvifResolved && cam.mainRtspUrl.empty());

            SDL_Color cardAccent = needsPass ? kAccentRed :
                                   (cam.source == CameraSource::IntelbrasDVR ? kAccentAmber :
                                   (isPtz ? kAccentCyan : kAccentEmerald));

            drawElevatedCard(renderer_, x, y, cardW, cardH, 16, selected, cardAccent);

            // Left Visual Emblem (Camera Lens / PTZ Dome)
            drawLensEmblem(renderer_, x + 52, y + cardH / 2, 26, cardAccent, !needsPass, isPtz);

            // Top-right Capability Pills
            int tx = x + 98;
            int tagX = tx;
            std::string srcTxt = (cam.source == CameraSource::IntelbrasDVR) ? "INTELBRAS" :
                                 (cam.source == CameraSource::ManualRTSP ? "RTSP" : "ONVIF");
            SDL_Color srcCol = (cam.source == CameraSource::IntelbrasDVR) ? kAccentAmber :
                               (cam.source == CameraSource::ManualRTSP ? kAccentEmerald : kAccentIndigo);
            tagX += drawPillTag(renderer_, fontSmall_, drawTextCb, measureCb,
                                tagX, y + 14, srcTxt, {18, 26, 40, 255}, srcCol, srcCol) + 8;

            if (isPtz) {
                tagX += drawPillTag(renderer_, fontSmall_, drawTextCb, measureCb,
                                    tagX, y + 14, "PTZ 360", {10, 42, 58, 255}, kAccentCyan, kAccentCyan) + 8;
            }
            if (!cam.subRtspUrl.empty()) {
                tagX += drawPillTag(renderer_, fontSmall_, drawTextCb, measureCb,
                                    tagX, y + 14, "HD+SUB", {12, 44, 36, 255}, kAccentEmerald, kAccentEmerald) + 8;
            }
            if (needsPass) {
                drawPillTag(renderer_, fontSmall_, drawTextCb, measureCb,
                            tagX, y + 14, "REQUER SENHA", {62, 16, 26, 255}, kAccentRed, kAccentRed);
            }

            // Camera Title
            drawText(fontMed_, truncateWithEllipsis(cam.name, 36), tx, y + 46, kTextPrimary, cardW - 114);

            // Model & IP line
            std::string meta;
            if (!cam.ip.empty()) meta += cam.ip;
            if (!cam.manufacturer.empty() || !cam.model.empty()) {
                if (!meta.empty()) meta += "  •  ";
                if (!cam.manufacturer.empty() && cam.manufacturer != "H264") {
                    meta += cam.manufacturer;
                    if (!cam.model.empty()) meta += " ";
                }
                meta += cam.model;
            }
            if (meta.empty()) meta = intelbras::maskRtspPassword(cam.mainRtspUrl);
            drawText(fontSmall_, truncateWithEllipsis(meta, 52), tx, y + 75, kTextSecondary, cardW - 114);

            // Bottom Status Indicator
            if (needsPass) {
                fillCircle(renderer_, tx + 5, y + 109, 4, kAccentRed);
                drawText(fontSmall_, "Pressione [A] ou [L3] para informar usuario/senha", tx + 16, y + 100, kAccentRed, cardW - 128);
            } else {
                fillCircle(renderer_, tx + 5, y + 109, 4, kAccentEmerald);
                std::string stLine = selected ? "Pronta  •  [A] Assistir   [L3] Editar Senha"
                                              : truncateWithEllipsis(intelbras::maskRtspPassword(cam.mainRtspUrl), 52);
                drawText(fontSmall_, stLine, tx + 16, y + 100, selected ? kAccentCyan : kTextDim, cardW - 128);
            }
        }

        // Sleek vertical scrollbar
        int totalRows = (static_cast<int>(cameras_.size()) + cols - 1) / cols;
        if (totalRows > visibleRows) {
            int barTrackH = contentBottom - gridTop - 12;
            int barH = std::max(34, barTrackH * visibleRows / totalRows);
            int maxScroll = std::max(1, totalRows - visibleRows);
            int barY = gridTop + (barTrackH - barH) * browserScrollRow_ / maxScroll;
            fillRoundedRect(renderer_, kScreenW - 11, gridTop, 5, barTrackH, 2, {22, 30, 44, 255});
            fillRoundedRect(renderer_, kScreenW - 11, barY, 5, barH, 2, kAccentCyan);
        }
    }

    // Bottom Nintendo Switch Action Bar with Touchable Joy-Con Glyphs
    drawRect(0, kScreenH - 60, kScreenW, 60, kSurfaceBar);
    SDL_SetRenderDrawColor(renderer_, kBorderSubtle.r, kBorderSubtle.g, kBorderSubtle.b, 255);
    SDL_RenderDrawLine(renderer_, 0, kScreenH - 60, kScreenW, kScreenH - 60);

    struct BarItem { const char* btn; const char* lbl; SDL_Color col; int act; };
    const BarItem barItems[] = {
        {"A",  "Abrir",      kAccentCyan,    kActOpen},
        {"L3", "Senha",      kAccentIndigo,  kActEditCreds},
        {"Y",  "Buscar",     kAccentEmerald, kActScan},
        {"X",  "Intelbras",  kAccentAmber,   kActIntelbras},
        {"L",  "RTSP",       kTextPrimary,   kActManualRtsp},
        {"R",  "Grade 2x2",  kAccentCyan,    kActQuadGrid},
        {"-",  "Config",     kTextSecondary, kActSettings},
        {"R3", "Update",     kAccentEmerald, kActUpdate},
        {"ZL", "Excluir",    kAccentRed,     kActDelete},
    };

    int bx = 20;
    const int by = kScreenH - 42;
    for (const auto& it : barItems) {
        int w = drawJoyConHint(renderer_, fontSmall_, drawTextCb, measureCb,
                               bx, by, it.btn, it.lbl, it.col, kTextPrimary);
        browserTouchActions_.push_back({SDL_Rect{bx - 4, kScreenH - 54, w + 10, 48}, it.act});
        bx += w + 18;
    }

    renderUpdateOverlay();
    renderToast();
}

void UiApp::renderFullscreen() {
    using namespace ui_theme;

    auto drawTextCb = [this](TTF_Font* f, const std::string& s, int x, int y, SDL_Color c, int mw) {
        drawText(f, s, x, y, c, mw);
    };
    auto measureCb = [this](TTF_Font* f, const std::string& s) {
        return measureTextWidth(f, s);
    };

    // Pure OLED black canvas
    SDL_SetRenderDrawColor(renderer_, 0, 0, 0, 255);
    SDL_RenderClear(renderer_);

    SDL_Rect fullRect{0, 0, kScreenW, kScreenH};
    renderVideoSurface(singleSurface_, fullRect, settings_.stretchToFill,
                       activeCameraHasPtz() ? 1.0f : digitalZoom_,
                       digitalPanX_, digitalPanY_);

    if (nowMs() < snapshotFlashUntilMs_) {
        drawRect(0, 0, kScreenW, kScreenH, {255, 255, 255, 110});
    }

    // Auto-Tour progress accent line at top edge
    if (tourActive_) {
        int64_t rem = std::max<int64_t>(0, tourNextSwitchMs_ - nowMs());
        int64_t total = std::max<int64_t>(1000, settings_.tourIntervalSec * 1000);
        int barW = static_cast<int>((kScreenW * (total - rem)) / total);
        drawRect(0, 0, kScreenW, 3, {16, 36, 30, 255});
        fillGradientH(renderer_, 0, 0, barW, 3, kAccentCyan, kAccentEmerald);
    }

    StreamStats st = singleSurface_.player ? singleSurface_.player->getStats() : StreamStats{};
    bool showHud = (nowMs() < hudVisibleUntilMs_) || !st.connected;

    // Centered Glass Status Card while connecting / offline
    if (!st.connected) {
        int boxW = 660;
        int boxH = 160;
        int boxX = (kScreenW - boxW) / 2;
        int boxY = (kScreenH - boxH) / 2;
        drawElevatedCard(renderer_, boxX, boxY, boxW, boxH, 18, true, st.errorText.empty() ? kAccentCyan : kAccentRed);

        if (st.errorText.empty()) {
            drawRadarSpinner(renderer_, boxX + 58, boxY + boxH / 2, 26, nowMs(), kAccentCyan);
        } else {
            drawLensEmblem(renderer_, boxX + 58, boxY + boxH / 2, 26, kAccentRed, false, false);
        }

        std::string camName = (activeCamIndex_ >= 0 && activeCamIndex_ < static_cast<int>(cameras_.size()))
                                  ? cameras_[activeCamIndex_].name
                                  : "Camera";
        drawText(fontTitle_, truncateWithEllipsis(camName, 34), boxX + 104, boxY + 24, kTextPrimary, boxW - 124);
        drawText(fontMed_, st.statusText.empty() ? "Conectando..." : st.statusText,
                 boxX + 104, boxY + 62, st.errorText.empty() ? kAccentCyan : kAccentAmber, boxW - 124);
        if (!st.errorText.empty()) {
            drawText(fontSmall_, truncateWithEllipsis(st.errorText, 66), boxX + 104, boxY + 94, kAccentRed, boxW - 124);
            drawText(fontSmall_, "Volte com [B] e clique [L3] para editar a senha ou [Y] para TCP/UDP",
                     boxX + 104, boxY + 120, kTextSecondary, boxW - 124);
        } else {
            drawText(fontSmall_, "Dica: [Y] alterna TCP/UDP  •  [X] alterna Sub-Stream",
                     boxX + 104, boxY + 106, kTextSecondary, boxW - 124);
        }
    }

    renderPtzIndicator();

    // Floating Glassmorphism HUD Capsules
    if (showHud && activeCamIndex_ >= 0 && activeCamIndex_ < static_cast<int>(cameras_.size())) {
        const auto& cam = cameras_[activeCamIndex_];

        // 1. Top-Left Camera Identity Capsule
        std::string title = cam.name + "  (" + std::to_string(activeCamIndex_ + 1) + "/" +
                            std::to_string(cameras_.size()) + ")";
        if (tourActive_) title += "  •  PATRULHA";
        int leftW = std::min(560, measureTextWidth(fontMed_, title) + 64);
        fillRoundedRect(renderer_, 18, 16, leftW, 46, 23, kSurfaceGlass);
        drawRoundedOutline(renderer_, 18, 16, leftW, 46, 23, kBorderGlass, 1);

        bool pulse = ((nowMs() / 600) % 2) == 0;
        SDL_Color dotCol = st.connected ? kAccentRed : kAccentAmber;
        if (st.connected && pulse) {
            fillCircle(renderer_, 40, 39, 10, {244, 63, 94, 80});
        }
        fillCircle(renderer_, 40, 39, 5, dotCol);
        drawText(fontMed_, truncateWithEllipsis(title, 40), 56, 28, kTextPrimary, leftW - 72);

        // 2. Top-Right Telemetry + Battery/Clock Capsule
        char tel[220];
        std::snprintf(tel, sizeof(tel), "%s  •  %dx%d  •  %.1f fps  •  %.0f kbps  •  %s  •  %s  •  %s  •  %s",
                      st.codecName.empty() ? "---" : st.codecName.c_str(),
                      st.width, st.height,
                      st.fps, st.kbps,
                      activeSubStream_ ? "SUB" : "HD",
                      settings_.transport == RtspTransport::TCP ? "TCP" : "UDP",
                      st.usingHwAccel ? "NVDEC" : "SW",
                      clockStr_.c_str());
        int telW = measureTextWidth(fontSmall_, tel);
        int rightW = std::min(670, telW + 64);
        int rightX = kScreenW - rightW - 18;
        fillRoundedRect(renderer_, rightX, 16, rightW, 46, 23, kSurfaceGlass);
        drawRoundedOutline(renderer_, rightX, 16, rightW, 46, 23, kBorderGlass, 1);
        drawText(fontSmall_, tel, rightX + 18, 30, kAccentCyan, rightW - 60);
        drawBatteryIcon(renderer_, rightX + rightW - 38, 32, static_cast<int>(batteryPct_), batteryCharging_);

        // 3. Bottom Floating Action Dock
        const int dockW = kScreenW - 44;
        const int dockX = 22;
        const int dockY = kScreenH - 60;
        fillRoundedRect(renderer_, dockX, dockY, dockW, 44, 22, kSurfaceGlass);
        drawRoundedOutline(renderer_, dockX, dockY, dockW, 44, 22, kBorderGlass, 1);

        int hx = dockX + 18;
        const int hy = dockY + 10;
        if (activeCameraHasPtz()) {
            hx += drawJoyConHint(renderer_, fontSmall_, drawTextCb, measureCb, hx, hy, "L/R", "Cam", kTextPrimary) + 16;
            hx += drawJoyConHint(renderer_, fontSmall_, drawTextCb, measureCb, hx, hy, "L3", "Preset", kAccentCyan) + 16;
            hx += drawJoyConHint(renderer_, fontSmall_, drawTextCb, measureCb, hx, hy, "R3", "Home", kAccentCyan) + 16;
            hx += drawJoyConHint(renderer_, fontSmall_, drawTextCb, measureCb, hx, hy, "ZL", "Zoom/Tela", kAccentIndigo) + 16;
        } else {
            hx += drawJoyConHint(renderer_, fontSmall_, drawTextCb, measureCb, hx, hy, "L/R", "Cam", kTextPrimary) + 16;
            hx += drawJoyConHint(renderer_, fontSmall_, drawTextCb, measureCb, hx, hy, "ZL", "Zoom 4x", kAccentCyan) + 16;
            hx += drawJoyConHint(renderer_, fontSmall_, drawTextCb, measureCb, hx, hy, "R3", "Reset", kTextSecondary) + 16;
        }
        hx += drawJoyConHint(renderer_, fontSmall_, drawTextCb, measureCb, hx, hy, "-", "Foto", kAccentEmerald) + 16;
        hx += drawJoyConHint(renderer_, fontSmall_, drawTextCb, measureCb, hx, hy, "+", "Patrulha", kAccentAmber) + 16;
        hx += drawJoyConHint(renderer_, fontSmall_, drawTextCb, measureCb, hx, hy, "X", "HD/Sub", kAccentCyan) + 16;
        hx += drawJoyConHint(renderer_, fontSmall_, drawTextCb, measureCb, hx, hy, "Y", "TCP/UDP", kAccentIndigo) + 16;
        hx += drawJoyConHint(renderer_, fontSmall_, drawTextCb, measureCb, hx, hy, "ZR", "NVDEC", kTextSecondary) + 16;
        drawJoyConHint(renderer_, fontSmall_, drawTextCb, measureCb, hx, hy, "B", "Lista", kAccentRed);
    }

    renderUpdateOverlay();
    renderToast();
}

void UiApp::renderQuadGrid() {
    using namespace ui_theme;

    auto drawTextCb = [this](TTF_Font* f, const std::string& s, int x, int y, SDL_Color c, int mw) {
        drawText(f, s, x, y, c, mw);
    };
    auto measureCb = [this](TTF_Font* f, const std::string& s) {
        return measureTextWidth(f, s);
    };

    SDL_SetRenderDrawColor(renderer_, 0, 0, 0, 255);
    SDL_RenderClear(renderer_);

    constexpr int topBarH = 48;
    constexpr int botBarH = 48;
    const int gridH = kScreenH - topBarH - botBarH;
    const int tileW = kScreenW / 2;
    const int tileH = gridH / 2;

    // Top bar
    drawRect(0, 0, kScreenW, topBarH, kSurfaceBar);
    fillGradientH(renderer_, 0, topBarH - 1, kScreenW, 1, kAccentCyan, kAccentEmerald);

    drawLensEmblem(renderer_, 26, 24, 12, kAccentCyan, true, false);
    int totalPages = std::max(1, (static_cast<int>(cameras_.size()) + 3) / 4);
    std::string header = "FNS DVR  •  Grade 2x2  •  Pagina " + std::to_string(quadPage_ + 1) + "/" + std::to_string(totalPages);
    drawText(fontMed_, header, 48, 12, kTextPrimary);

    drawPillTag(renderer_, fontSmall_, drawTextCb, measureCb,
                420, 13, (settings_.preferSubStreamInGrid || isAppletMode_) ? "SUB-STREAM LEVE" : "STREAM PRINCIPAL",
                kSurfacePill, kAccentCyan, kAccentCyan);

    // Battery + Clock right
    char rightInfo[48];
    std::snprintf(rightInfo, sizeof(rightInfo), "%u%%  %s", batteryPct_, clockStr_.c_str());
    int rw = measureTextWidth(fontSmall_, rightInfo);
    drawBatteryIcon(renderer_, kScreenW - rw - 54, 17, static_cast<int>(batteryPct_), batteryCharging_);
    drawText(fontSmall_, rightInfo, kScreenW - rw - 20, 16, kTextPrimary);

    for (int i = 0; i < 4; ++i) {
        int col = i % 2;
        int row = i / 2;
        SDL_Rect area{col * tileW + 6, topBarH + row * tileH + 6, tileW - 12, tileH - 12};

        fillRoundedRect(renderer_, area.x, area.y, area.w, area.h, 12, {8, 12, 20, 255});

        auto& surf = quadSurfaces_[i];
        if (surf.cameraIndex >= 0 && surf.cameraIndex < static_cast<int>(cameras_.size())) {
            SDL_Rect vidRect{area.x + 2, area.y + 2, area.w - 4, area.h - 4};
            renderVideoSurface(surf, vidRect, settings_.stretchToFill);
            StreamStats st = surf.player ? surf.player->getStats() : StreamStats{};

            if (!st.connected && st.connecting) {
                drawRadarSpinner(renderer_, area.x + area.w / 2, area.y + area.h / 2, 20, nowMs(), kAccentCyan);
            }

            // Glass pill overlay at top of each tile
            fillRoundedRect(renderer_, area.x + 10, area.y + 8, area.w - 20, 28, 14, {6, 10, 18, 190});
            const auto& cam = cameras_[surf.cameraIndex];
            fillCircle(renderer_, area.x + 24, area.y + 22, 4, st.connected ? kAccentEmerald : (st.connecting ? kAccentAmber : kAccentRed));
            std::string label = cam.name;
            if (cam.ptzSupported || !cam.ptzXaddr.empty()) label += "  [PTZ]";
            drawText(fontSmall_, truncateWithEllipsis(label, 38), area.x + 36, area.y + 13, kTextPrimary, area.w - 150);

            char miniStat[48];
            if (st.connected) {
                std::snprintf(miniStat, sizeof(miniStat), "%.0f fps", st.fps);
                drawText(fontSmall_, miniStat, area.x + area.w - 76, area.y + 13, kAccentEmerald);
            } else {
                drawText(fontSmall_, st.connecting ? "Conectando" : "Offline",
                         area.x + area.w - 102, area.y + 13, st.connecting ? kAccentAmber : kAccentRed);
            }
        } else {
            drawLensEmblem(renderer_, area.x + area.w / 2, area.y + area.h / 2 - 14, 18, kBorderSubtle, false, false);
            drawText(fontSmall_, "Slot disponivel", area.x + area.w / 2 - 52, area.y + area.h / 2 + 16, kTextDim);
        }

        if (i == quadSelectedTile_) {
            drawRoundedOutline(renderer_, area.x - 1, area.y - 1, area.w + 2, area.h + 2, 13, {0, 212, 255, 95}, 2);
            drawRoundedOutline(renderer_, area.x, area.y, area.w, area.h, 12, kAccentCyan, 2);
        } else {
            drawRoundedOutline(renderer_, area.x, area.y, area.w, area.h, 12, kBorderSubtle, 1);
        }
    }

    // Bottom bar with Joy-Con glyphs
    drawRect(0, kScreenH - botBarH, kScreenW, botBarH, kSurfaceBar);
    SDL_SetRenderDrawColor(renderer_, kBorderSubtle.r, kBorderSubtle.g, kBorderSubtle.b, 255);
    SDL_RenderDrawLine(renderer_, 0, kScreenH - botBarH, kScreenW, kScreenH - botBarH);

    int hx = 24;
    const int hy = kScreenH - 36;
    hx += drawJoyConHint(renderer_, fontSmall_, drawTextCb, measureCb, hx, hy, "A", "Tela Cheia + PTZ", kAccentCyan) + 22;
    hx += drawJoyConHint(renderer_, fontSmall_, drawTextCb, measureCb, hx, hy, "L/R", "Trocar Pagina", kTextPrimary) + 22;
    hx += drawJoyConHint(renderer_, fontSmall_, drawTextCb, measureCb, hx, hy, "X", "Sub / Principal", kAccentEmerald) + 22;
    hx += drawJoyConHint(renderer_, fontSmall_, drawTextCb, measureCb, hx, hy, "Y", "TCP / UDP", kAccentIndigo) + 22;
    drawJoyConHint(renderer_, fontSmall_, drawTextCb, measureCb, hx, hy, "B", "Lista", kAccentRed);

    renderUpdateOverlay();
    renderToast();
}

void UiApp::renderToast() {
    if (toastMsg_.empty() || nowMs() > toastUntilMs_) return;
    using namespace ui_theme;

    int tw = measureTextWidth(fontSmall_, toastMsg_);
    int boxW = std::min(kScreenW - 64, tw + 56);
    int boxH = 42;
    int boxX = (kScreenW - boxW) / 2;
    int boxY = kScreenH - 116;

    SDL_Color accent = toastError_ ? kAccentRed : kAccentCyan;
    fillRoundedRect(renderer_, boxX + 2, boxY + 4, boxW, boxH, 21, {0, 0, 0, 140});
    fillRoundedRect(renderer_, boxX, boxY, boxW, boxH, 21, kSurfaceGlass);
    drawRoundedOutline(renderer_, boxX, boxY, boxW, boxH, 21, accent, 2);
    fillCircle(renderer_, boxX + 20, boxY + boxH / 2, 5, accent);
    drawText(fontSmall_, toastMsg_, boxX + 34, boxY + 12, toastError_ ? kAccentRed : kTextPrimary, boxW - 48);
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

    auto triggerAction = [&](int act) {
        switch (act) {
            case kActOpen:       if (count > 0) openFullscreen(selectedIndex_); break;
            case kActEditCreds:  if (count > 0) editCameraCredentialsWizard(selectedIndex_, false); break;
            case kActScan:       startOnvifScan(false); break;
            case kActIntelbras:  runIntelbrasWizard(); break;
            case kActManualRtsp: runManualRtspWizard(); break;
            case kActQuadGrid:   openQuadGrid(0); break;
            case kActSettings:   runSettingsWizard(); break;
            case kActDelete:     deleteSelectedCamera(); break;
            case kActUpdate:
                if (latestRelease_.ok && latestRelease_.updateAvailable && !latestRelease_.downloadUrl.empty()) {
                    startUpdateDownload(latestRelease_.downloadUrl, latestRelease_.latestVersion);
                } else {
                    startUpdateCheck(true, false);
                }
                break;
            default: break;
        }
    };

    if (kDown & HidNpadButton_A)          triggerAction(kActOpen);
    else if (kDown & HidNpadButton_StickL) triggerAction(kActEditCreds);
    else if (kDown & HidNpadButton_Y)      triggerAction(kActScan);
    else if (kDown & HidNpadButton_X)      triggerAction(kActIntelbras);
    else if (kDown & HidNpadButton_L)      triggerAction(kActManualRtsp);
    else if (kDown & HidNpadButton_R)      triggerAction(kActQuadGrid);
    else if (kDown & HidNpadButton_Minus)  triggerAction(kActSettings);
    else if (kDown & HidNpadButton_StickR) triggerAction(kActUpdate);
    else if (kDown & HidNpadButton_ZL)     triggerAction(kActDelete);
    else if (kDown & HidNpadButton_ZR) {
        settings_.transport = (settings_.transport == RtspTransport::TCP) ? RtspTransport::UDP : RtspTransport::TCP;
        config_store::save(settings_, cameras_);
        showToast(std::string("Transporte padrao: ") + (settings_.transport == RtspTransport::TCP ? "RTSP TCP" : "RTSP UDP"), false, 2200);
    }

    // Touch screen support: action bar, update banner, empty-state buttons, and camera cards
    if (tapped) {
        for (const auto& ta : browserTouchActions_) {
            if (pointInRect(tapX, tapY, ta.rect)) {
                triggerAction(ta.actionId);
                return;
            }
        }

        if (count > 0) {
            int contentTop = 84;
            if (latestRelease_.ok && latestRelease_.updateAvailable) contentTop += 52;
            if (scanning_.load() || authBusy_.load()) contentTop += 64;
            int gridTop = contentTop + 22;
            int contentBottom = kScreenH - 68;
            constexpr int cols = 2;
            constexpr int marginX = 26;
            constexpr int gapX = 20;
            constexpr int gapY = 16;
            constexpr int cardW = (kScreenW - 2 * marginX - gapX) / cols;
            constexpr int cardH = 132;
            int visibleRows = std::max(1, (contentBottom - gridTop) / (cardH + gapY));
            int startIdx = browserScrollRow_ * cols;
            int maxIdx = std::min(count, startIdx + visibleRows * cols);

            for (int i = startIdx; i < maxIdx; ++i) {
                int local = i - startIdx;
                int col = local % cols;
                int row = local / cols;
                SDL_Rect r{marginX + col * (cardW + gapX), gridTop + row * (cardH + gapY), cardW, cardH};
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
        constexpr int topBarH = 48;
        constexpr int botBarH = 48;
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
