#pragma once

#include "github_updater.hpp"
#include "onvif_client.hpp"
#include "rtsp_player.hpp"
#include "sys_utils.hpp"
#include "types.hpp"

#include <SDL.h>
#include <SDL_ttf.h>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <switch.h>
#include <unordered_map>
#include <vector>

class UiApp {
public:
    UiApp() = default;
    ~UiApp();

    bool init();
    void run();
    void shutdown();

private:
    enum class ViewMode {
        Browser,
        Fullscreen,
        QuadGrid
    };

    struct CachedText {
        SDL_Texture* tex = nullptr;
        int w = 0;
        int h = 0;
    };

    struct VideoSurface {
        std::unique_ptr<RtspPlayer> player;
        SDL_Texture* texture = nullptr;
        int texW = 0;
        int texH = 0;
        uint64_t lastSeq = 0;
        std::vector<uint8_t> yBuf;
        std::vector<uint8_t> uBuf;
        std::vector<uint8_t> vBuf;
        int cameraIndex = -1;

        void resetTexture();
        void stopAndReset();
    };

    enum class PtzCmdType {
        None,
        Move,
        Stop,
        Home,
        LoadPresets,
        GotoPreset
    };

    struct PtzCommand {
        PtzCmdType type = PtzCmdType::None;
        int cameraIndex = -1;
        std::string ptzXaddr;
        std::string profileToken;
        std::string presetToken;
        std::string username;
        std::string password;
        int authMode = 0;
        bool useRelative = false;
        float pan = 0.0f;
        float tilt = 0.0f;
        float zoom = 0.0f;
    };

    // Rendering helpers
    void drawRect(int x, int y, int w, int h, SDL_Color c);
    void drawOutline(int x, int y, int w, int h, SDL_Color c, int thickness = 2);
    void drawText(TTF_Font* font, const std::string& text, int x, int y, SDL_Color color, int maxWidth = 0);
    int measureTextWidth(TTF_Font* font, const std::string& text);
    void clearTextCache();
    void renderVideoSurface(VideoSurface& surf,
                            const SDL_Rect& dstArea,
                            bool stretchToFill,
                            float digitalZoom = 1.0f,
                            float panX = 0.5f,
                            float panY = 0.5f);
    void renderPtzIndicator();
    void renderUpdateOverlay();

    // Views
    void renderBrowser();
    void renderFullscreen();
    void renderQuadGrid();
    void renderToast();

    // Input handling
    void handleBrowserInput(u64 kDown, bool tapped, int tapX, int tapY);
    void handleFullscreenInput(u64 kDown,
                               u64 kHeld,
                               const HidAnalogStickState& lStick,
                               const HidAnalogStickState& rStick,
                               bool tapped, int tapX, int tapY);
    void handleQuadGridInput(u64 kDown, bool tapped, int tapX, int tapY);

    // Actions
    void startOnvifScan(bool autoOpenWhenDone = false);
    void startAuthResolveAsync(int camIndex, const std::string& user, const std::string& pass, const std::string& customName, bool openOnSuccess);
    void startUpdateCheck(bool autoInstallIfAvailable, bool silentIfUpToDate);
    void startUpdateDownload(const std::string& downloadUrl, const std::string& versionTag);
    void pollAsyncTasks();
    void autoOpenReadyCameras();
    void openFullscreen(int camIndex);
    void openQuadGrid(int startPage);
    void restartActiveFullscreenStream();
    void stopAllStreams();
    void captureSnapshot();
    void stepAutoTour();
    void runIntelbrasWizard();
    void runManualRtspWizard();
    void runSettingsWizard();
    void editCameraCredentialsWizard(int camIndex, bool openOnSuccess);
    void deleteSelectedCamera();
    void updateSystemStatus();
    void setKeepAwake(bool keepAwake);
    void showToast(const std::string& msg, bool isError = false, int durationMs = 3500);

    // Dedicated PTZ worker (large stack + guaranteed Stop delivery + presets)
    void startPtzWorker();
    void stopPtzWorker();
    void enqueuePtzCommand(PtzCmdType type, float pan = 0.0f, float tilt = 0.0f, float zoom = 0.0f, const std::string& presetToken = "");
    bool activeCameraHasPtz() const;

    bool initialized_ = false;
    bool exitRequested_ = false;
    bool isAppletMode_ = false;
    bool keepAwakeActive_ = false;
    bool pendingAutoOpen_ = false;
    int frameCounter_ = 0;

    SDL_Window* window_ = nullptr;
    SDL_Renderer* renderer_ = nullptr;
    TTF_Font* fontTitle_ = nullptr;
    TTF_Font* fontMed_ = nullptr;
    TTF_Font* fontSmall_ = nullptr;
    std::unordered_map<std::string, CachedText> textCache_;

    PadState pad_{};
    HidTouchScreenState prevTouch_{};
    bool prevTouchActive_ = false;

    AppSettings settings_;
    std::vector<CameraEntry> cameras_;
    ViewMode mode_ = ViewMode::Browser;

    int selectedIndex_ = 0;
    int browserScrollRow_ = 0;

    // Fullscreen state
    VideoSurface singleSurface_;
    int activeCamIndex_ = -1;
    bool activeSubStream_ = false;
    int64_t hudVisibleUntilMs_ = 0;
    bool zlUsedForZoom_ = false;

    // Digital Zoom & Pan (for non-PTZ cameras!)
    float digitalZoom_ = 1.0f;
    float digitalPanX_ = 0.5f;
    float digitalPanY_ = 0.5f;

    // Auto-Tour / Patrol Mode
    bool tourActive_ = false;
    int64_t tourNextSwitchMs_ = 0;

    // Snapshot flash feedback
    int64_t snapshotFlashUntilMs_ = 0;

    // PTZ worker, presets & visual feedback
    sys_utils::StackThread ptzWorker_;
    std::mutex ptzMutex_;
    std::condition_variable ptzCv_;
    bool ptzWorkerExit_ = false;
    bool ptzHasPending_ = false;
    PtzCommand ptzPendingCmd_;
    bool ptzMoving_ = false;
    int64_t lastPtzCmdMs_ = 0;
    float ptzLastPan_ = 0.0f;
    float ptzLastTilt_ = 0.0f;
    float ptzLastZoom_ = 0.0f;
    int64_t ptzHudUntilMs_ = 0;
    std::atomic<int> ptzMarkRelativeCamIdx_{-1};
    std::vector<onvif::PtzPreset> activePtzPresets_;
    int activePtzPresetIdx_ = -1;

    // Quad Grid state
    std::array<VideoSurface, 4> quadSurfaces_;
    int quadPage_ = 0;
    int quadSelectedTile_ = 0;

    // Async ONVIF + Subnet discovery state
    sys_utils::StackThread scanThread_;
    std::atomic<bool> scanning_{false};
    std::atomic<bool> scanCancel_{false};
    bool scanAutoOpen_ = false;
    std::mutex scanMutex_;
    std::string scanProgressText_;
    bool scanDoneReady_ = false;
    std::vector<CameraEntry> scanResults_;
    std::string scanSummaryMsg_;

    // Async Single-Camera Auth/Credential resolver
    sys_utils::StackThread authThread_;
    std::atomic<bool> authBusy_{false};
    std::mutex authMutex_;
    std::string authProgressText_;
    bool authDoneReady_ = false;
    bool authSuccess_ = false;
    bool authOpenOnSuccess_ = false;
    int authTargetCamIdx_ = -1;
    std::string authUserUsed_;
    std::string authPassUsed_;
    std::string authResultMsg_;
    std::vector<CameraEntry> authBuiltEntries_;

    // Async GitHub Releases Auto-Updater state
    sys_utils::StackThread updateThread_;
    std::atomic<bool> updateBusy_{false};
    std::atomic<bool> updateCancel_{false};
    std::atomic<bool> updateDownloading_{false};
    std::atomic<int> updateProgressPct_{0};
    std::mutex updateMutex_;
    std::string updateStatusText_;
    bool updateCheckReady_ = false;
    bool updateSilentIfUpToDate_ = false;
    bool updateAutoInstall_ = false;
    github_updater::ReleaseInfo latestRelease_;
    bool updateInstallReady_ = false;
    bool updateInstallSuccess_ = false;
    std::string updateInstallMsg_;

    // System status (Wi-Fi, Battery, Clock) & Toast
    std::string localIpStr_ = "Sem Wi-Fi";
    bool wifiConnected_ = false;
    u32 batteryPct_ = 100;
    bool batteryCharging_ = false;
    std::string clockStr_ = "--:--";
    int64_t lastSysCheckMs_ = 0;

    std::string toastMsg_;
    bool toastError_ = false;
    int64_t toastUntilMs_ = 0;

    struct TouchAction {
        SDL_Rect rect{};
        int actionId = 0;
    };
    std::vector<TouchAction> browserTouchActions_;
};
