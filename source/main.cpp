#include "sys_utils.hpp"
#include "ui_app.hpp"

#include <curl/curl.h>
#include <switch.h>

extern "C" {
#include <libavformat/avformat.h>
#include <libavutil/log.h>
}

namespace {

// Balanced BSD socket buffers safe for both Applet Mode (Album) and Full RAM (Title Override)
SocketInitConfig makeStreamingSocketConfig() {
    SocketInitConfig cfg = *socketGetDefaultInitConfig();
    cfg.tcp_tx_buf_size     = 0x10000;
    cfg.tcp_rx_buf_size     = 0x20000;
    cfg.tcp_tx_buf_max_size = 0x20000;
    cfg.tcp_rx_buf_max_size = 0x40000;
    cfg.udp_tx_buf_size     = 0x10000;
    cfg.udp_rx_buf_size     = 0x20000;
    cfg.sb_efficiency       = 4;
    cfg.num_bsd_sessions    = 3;
    return cfg;
}

} // namespace

int main(int, char**) {
    sys_utils::logInit();

    SocketInitConfig sockCfg = makeStreamingSocketConfig();
    Result sockRc = socketInitialize(&sockCfg);
    if (R_FAILED(sockRc)) {
        sys_utils::logMsg("WARN", "socketInitialize custom falhou (0x%x), usando padrao", sockRc);
        socketInitializeDefault();
    }

    nifmInitialize(NifmServiceType_User);
    plInitialize(PlServiceType_User);
    psmInitialize();

    curl_global_init(CURL_GLOBAL_ALL);
    av_log_set_level(AV_LOG_QUIET);
    avformat_network_init();

    {
        UiApp app;
        if (app.init()) {
            app.run();
        } else {
            sys_utils::logMsg("ERR", "UiApp::init() falhou");
        }
        app.shutdown();
    }

    avformat_network_deinit();
    curl_global_cleanup();

    psmExit();
    plExit();
    nifmExit();
    socketExit();
    return 0;
}
