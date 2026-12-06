#include "intelbras.hpp"

#include <cstdio>
#include <iomanip>
#include <sstream>

namespace intelbras {

std::string urlEncode(const std::string& input) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    out.reserve(input.size() * 2);
    for (unsigned char c : input) {
        if ((c >= 'A' && c <= 'Z') ||
            (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(hex[(c >> 4) & 0x0F]);
            out.push_back(hex[c & 0x0F]);
        }
    }
    return out;
}

std::string injectRtspCredentials(const std::string& rtspUri,
                                  const std::string& username,
                                  const std::string& password) {
    if (username.empty()) {
        return rtspUri;
    }

    const std::string scheme = "rtsp://";
    if (rtspUri.rfind(scheme, 0) != 0) {
        return rtspUri;
    }

    std::string rest = rtspUri.substr(scheme.size());
    std::size_t slashPos = rest.find('/');
    std::string authority = (slashPos == std::string::npos) ? rest : rest.substr(0, slashPos);

    // Already has userinfo?
    if (authority.find('@') != std::string::npos) {
        return rtspUri;
    }

    std::string creds = urlEncode(username);
    if (!password.empty()) {
        creds += ":" + urlEncode(password);
    }
    return scheme + creds + "@" + rest;
}

std::string maskRtspPassword(const std::string& rtspUri) {
    const std::string scheme = "rtsp://";
    if (rtspUri.rfind(scheme, 0) != 0) {
        return rtspUri;
    }
    std::size_t atPos = rtspUri.find('@', scheme.size());
    std::size_t slashPos = rtspUri.find('/', scheme.size());
    if (atPos == std::string::npos || (slashPos != std::string::npos && atPos > slashPos)) {
        return rtspUri;
    }
    std::size_t colonPos = rtspUri.find(':', scheme.size());
    if (colonPos == std::string::npos || colonPos > atPos) {
        return rtspUri;
    }
    return rtspUri.substr(0, colonPos + 1) + "****" + rtspUri.substr(atPos);
}

std::string buildRtspUrl(const std::string& ip,
                         int port,
                         const std::string& username,
                         const std::string& password,
                         int channel,
                         int subtype) {
    if (port <= 0) port = 554;
    if (channel < 1) channel = 1;
    if (subtype < 0 || subtype > 1) subtype = 0;

    std::ostringstream ss;
    ss << "rtsp://";
    if (!username.empty()) {
        ss << urlEncode(username);
        if (!password.empty()) {
            ss << ":" << urlEncode(password);
        }
        ss << "@";
    }
    ss << ip << ":" << port
       << "/cam/realmonitor?channel=" << channel
       << "&subtype=" << subtype;
    return ss.str();
}

std::vector<CameraEntry> createDvrChannels(const std::string& dvrName,
                                           const std::string& ip,
                                           int rtspPort,
                                           const std::string& username,
                                           const std::string& password,
                                           int channelCount) {
    std::vector<CameraEntry> result;
    if (channelCount < 1) channelCount = 1;
    if (channelCount > 32) channelCount = 32;

    std::string prefix = dvrName.empty() ? "DVR Intelbras" : dvrName;

    for (int ch = 1; ch <= channelCount; ++ch) {
        CameraEntry cam;
        char idBuf[96];
        std::snprintf(idBuf, sizeof(idBuf), "intelbras_%s_%d_ch%02d", ip.c_str(), rtspPort, ch);
        cam.id = idBuf;

        char nameBuf[128];
        std::snprintf(nameBuf, sizeof(nameBuf), "%s - Cam %02d", prefix.c_str(), ch);
        cam.name = nameBuf;

        cam.ip = ip;
        cam.rtspPort = (rtspPort > 0) ? rtspPort : 554;
        cam.onvifPort = 80;
        cam.xaddr = "http://" + ip + "/onvif/device_service";
        cam.username = username;
        cam.password = password;
        cam.manufacturer = "Intelbras";
        cam.model = "DVR/NVR RTSP";
        cam.channel = ch;
        cam.source = CameraSource::IntelbrasDVR;
        cam.mainRtspUrl = buildRtspUrl(ip, cam.rtspPort, username, password, ch, 0);
        cam.subRtspUrl  = buildRtspUrl(ip, cam.rtspPort, username, password, ch, 1);
        cam.onvifResolved = true;

        result.push_back(std::move(cam));
    }
    return result;
}

} // namespace intelbras
