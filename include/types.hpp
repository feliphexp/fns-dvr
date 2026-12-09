#pragma once

#include <cstdint>
#include <string>
#include <vector>

enum class CameraSource {
    ONVIF = 0,
    IntelbrasDVR = 1,
    ManualRTSP = 2
};

enum class RtspTransport {
    TCP = 0,
    UDP = 1
};

enum class DecoderMode {
    Software = 0,
    HardwareNVTegra = 1
};

struct OnvifProfile {
    std::string token;
    std::string name;
    std::string rtspUri;
    int width = 0;
    int height = 0;
    std::string encoding;
    bool hasPtz = false;
};

struct CameraEntry {
    std::string id;
    std::string name;
    std::string ip;
    int rtspPort = 554;
    int onvifPort = 80;
    std::string xaddr;          // ONVIF Device service URL
    std::string mediaXaddr;     // ONVIF Media service URL
    std::string ptzXaddr;       // ONVIF PTZ service URL (optional)
    std::string ptzProfileToken;
    std::string mainRtspUrl;    // High quality / Main stream
    std::string subRtspUrl;     // Lightweight / Sub stream (ideal for 2x2 grid or weak Wi-Fi)
    std::string username;
    std::string password;
    std::string manufacturer;
    std::string model;
    int channel = 1;            // For DVRs (Intelbras MHDX/NVD)
    CameraSource source = CameraSource::ManualRTSP;
    bool onvifResolved = false;
    bool ptzSupported = false;
    bool ptzUseRelative = false;
    bool favorite = false;
    int onvifAuthMode = 0; // 0=Auto/WSSE-Digest, 1=WSSE+HTTP-Digest, 2=WSSE-Text+Basic/Digest

    std::string activeUrl(bool preferSubStream) const {
        if (preferSubStream && !subRtspUrl.empty()) {
            return subRtspUrl;
        }
        if (!mainRtspUrl.empty()) {
            return mainRtspUrl;
        }
        return subRtspUrl;
    }
};

struct AppSettings {
    std::string defaultUser = "admin";
    std::string defaultPass = "admin";
    RtspTransport transport = RtspTransport::TCP;
    DecoderMode decoderMode = DecoderMode::Software;
    bool preferSubStreamInGrid = true;
    bool stretchToFill = false;
    bool autoReconnect = true;
    bool autoOpenOnStart = true;
    std::string githubRepo = "feliphexp/fns-dvr";
    bool autoUpdateOnStart = true;
    int tourIntervalSec = 10;
};

struct StreamStats {
    bool connected = false;
    bool connecting = false;
    bool usingHwAccel = false;
    int width = 0;
    int height = 0;
    float fps = 0.0f;
    float kbps = 0.0f;
    std::string codecName;
    std::string statusText;
    std::string errorText;
};
