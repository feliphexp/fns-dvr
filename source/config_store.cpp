#include "config_store.hpp"

#include <cstdlib>
#include <fstream>
#include <sstream>
#include <sys/stat.h>

namespace config_store {

namespace {

void ensureDirectories() {
    mkdir("sdmc:/switch", 0777);
    mkdir(kConfigDir, 0777);
}

std::string trim(const std::string& s) {
    std::size_t start = s.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) return "";
    std::size_t end = s.find_last_not_of(" \t\r\n");
    return s.substr(start, end - start + 1);
}

std::string sanitizeLine(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c != '\r' && c != '\n') out.push_back(c);
    }
    return out;
}

int parseIntSafe(const std::string& s, int fallback) {
    if (s.empty()) return fallback;
    char* end = nullptr;
    long v = std::strtol(s.c_str(), &end, 10);
    if (end == s.c_str()) return fallback;
    return static_cast<int>(v);
}

} // namespace

bool load(AppSettings& settings, std::vector<CameraEntry>& cameras) {
    std::ifstream in(kConfigPath);
    if (!in.is_open()) {
        return false;
    }

    cameras.clear();
    enum class Section { None, Settings, Camera };
    Section section = Section::None;
    CameraEntry current;
    bool hasCamera = false;

    auto flushCamera = [&]() {
        if (hasCamera && (!current.mainRtspUrl.empty() || !current.subRtspUrl.empty() || !current.xaddr.empty())) {
            if (current.name.empty()) {
                current.name = current.ip.empty() ? "Camera" : current.ip;
            }
            if (current.id.empty()) {
                current.id = "cam_" + std::to_string(cameras.size() + 1);
            }
            cameras.push_back(current);
        }
        current = CameraEntry{};
        hasCamera = false;
    };

    std::string line;
    while (std::getline(in, line)) {
        line = trim(line);
        if (line.empty() || line[0] == '#' || line[0] == ';') {
            continue;
        }
        if (line.front() == '[' && line.back() == ']') {
            flushCamera();
            std::string sec = line.substr(1, line.size() - 2);
            if (sec == "settings") {
                section = Section::Settings;
            } else if (sec == "camera") {
                section = Section::Camera;
                hasCamera = true;
            } else {
                section = Section::None;
            }
            continue;
        }

        std::size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = trim(line.substr(0, eq));
        std::string val = trim(line.substr(eq + 1));

        if (section == Section::Settings) {
            if (key == "default_user") settings.defaultUser = val;
            else if (key == "default_pass") settings.defaultPass = val;
            else if (key == "transport") settings.transport = (val == "udp") ? RtspTransport::UDP : RtspTransport::TCP;
            else if (key == "decoder") settings.decoderMode = (val == "nvtegra") ? DecoderMode::HardwareNVTegra : DecoderMode::Software;
            else if (key == "grid_substream") settings.preferSubStreamInGrid = (val != "0" && val != "false");
            else if (key == "stretch_fill") settings.stretchToFill = (val == "1" || val == "true");
            else if (key == "auto_reconnect") settings.autoReconnect = (val != "0" && val != "false");
            else if (key == "auto_open") settings.autoOpenOnStart = (val != "0" && val != "false");
            else if (key == "github_repo") { if (!val.empty()) settings.githubRepo = val; }
            else if (key == "auto_update") settings.autoUpdateOnStart = (val != "0" && val != "false");
            else if (key == "tour_interval") settings.tourIntervalSec = std::max(4, std::min(120, parseIntSafe(val, 10)));
        } else if (section == Section::Camera) {
            hasCamera = true;
            if (key == "id") current.id = val;
            else if (key == "name") current.name = val;
            else if (key == "ip") current.ip = val;
            else if (key == "rtsp_port") current.rtspPort = parseIntSafe(val, 554);
            else if (key == "onvif_port") current.onvifPort = parseIntSafe(val, 80);
            else if (key == "xaddr") current.xaddr = val;
            else if (key == "media_xaddr") current.mediaXaddr = val;
            else if (key == "ptz_xaddr") current.ptzXaddr = val;
            else if (key == "ptz_token") current.ptzProfileToken = val;
            else if (key == "main_rtsp") current.mainRtspUrl = val;
            else if (key == "sub_rtsp") current.subRtspUrl = val;
            else if (key == "username") current.username = val;
            else if (key == "password") current.password = val;
            else if (key == "manufacturer") current.manufacturer = val;
            else if (key == "model") current.model = val;
            else if (key == "channel") current.channel = parseIntSafe(val, 1);
            else if (key == "resolved") current.onvifResolved = (val == "1" || val == "true");
            else if (key == "ptz_supported") current.ptzSupported = (val == "1" || val == "true");
            else if (key == "ptz_relative") current.ptzUseRelative = (val == "1" || val == "true");
            else if (key == "favorite") current.favorite = (val == "1" || val == "true");
            else if (key == "auth_mode") current.onvifAuthMode = parseIntSafe(val, 0);
            else if (key == "source") {
                if (val == "onvif") current.source = CameraSource::ONVIF;
                else if (val == "intelbras") current.source = CameraSource::IntelbrasDVR;
                else current.source = CameraSource::ManualRTSP;
            }
        }
    }

    flushCamera();
    return true;
}

bool save(const AppSettings& settings, const std::vector<CameraEntry>& cameras) {
    ensureDirectories();

    std::ofstream out(kConfigPath, std::ios::trunc);
    if (!out.is_open()) {
        return false;
    }

    out << "# FNS DVR - Configuracao de Cameras ONVIF e DVR Intelbras\n";
    out << "# Voce pode editar este arquivo diretamente no cartao SD se desejar.\n\n";

    out << "[settings]\n";
    out << "default_user=" << sanitizeLine(settings.defaultUser) << "\n";
    out << "default_pass=" << sanitizeLine(settings.defaultPass) << "\n";
    out << "transport=" << (settings.transport == RtspTransport::UDP ? "udp" : "tcp") << "\n";
    out << "decoder=" << (settings.decoderMode == DecoderMode::HardwareNVTegra ? "nvtegra" : "software") << "\n";
    out << "grid_substream=" << (settings.preferSubStreamInGrid ? "1" : "0") << "\n";
    out << "stretch_fill=" << (settings.stretchToFill ? "1" : "0") << "\n";
    out << "auto_reconnect=" << (settings.autoReconnect ? "1" : "0") << "\n";
    out << "auto_open=" << (settings.autoOpenOnStart ? "1" : "0") << "\n";
    out << "github_repo=" << sanitizeLine(settings.githubRepo) << "\n";
    out << "auto_update=" << (settings.autoUpdateOnStart ? "1" : "0") << "\n";
    out << "tour_interval=" << settings.tourIntervalSec << "\n\n";

    for (const auto& cam : cameras) {
        out << "[camera]\n";
        out << "id=" << sanitizeLine(cam.id) << "\n";
        out << "name=" << sanitizeLine(cam.name) << "\n";
        out << "ip=" << sanitizeLine(cam.ip) << "\n";
        out << "rtsp_port=" << cam.rtspPort << "\n";
        out << "onvif_port=" << cam.onvifPort << "\n";
        out << "xaddr=" << sanitizeLine(cam.xaddr) << "\n";
        out << "media_xaddr=" << sanitizeLine(cam.mediaXaddr) << "\n";
        out << "ptz_xaddr=" << sanitizeLine(cam.ptzXaddr) << "\n";
        out << "ptz_token=" << sanitizeLine(cam.ptzProfileToken) << "\n";
        out << "main_rtsp=" << sanitizeLine(cam.mainRtspUrl) << "\n";
        out << "sub_rtsp=" << sanitizeLine(cam.subRtspUrl) << "\n";
        out << "username=" << sanitizeLine(cam.username) << "\n";
        out << "password=" << sanitizeLine(cam.password) << "\n";
        out << "manufacturer=" << sanitizeLine(cam.manufacturer) << "\n";
        out << "model=" << sanitizeLine(cam.model) << "\n";
        out << "channel=" << cam.channel << "\n";
        out << "resolved=" << (cam.onvifResolved ? "1" : "0") << "\n";
        out << "ptz_supported=" << ((cam.ptzSupported || !cam.ptzXaddr.empty()) ? "1" : "0") << "\n";
        out << "ptz_relative=" << (cam.ptzUseRelative ? "1" : "0") << "\n";
        out << "favorite=" << (cam.favorite ? "1" : "0") << "\n";
        out << "auth_mode=" << cam.onvifAuthMode << "\n";
        const char* srcStr = "manual";
        if (cam.source == CameraSource::ONVIF) srcStr = "onvif";
        else if (cam.source == CameraSource::IntelbrasDVR) srcStr = "intelbras";
        out << "source=" << srcStr << "\n\n";
    }

    out.flush();
    return out.good();
}

} // namespace config_store
