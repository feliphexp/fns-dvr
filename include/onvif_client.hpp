#pragma once

#include "types.hpp"
#include <atomic>
#include <functional>
#include <string>
#include <vector>

namespace onvif {

struct DiscoveredDevice {
    std::string ip;
    int port = 80;
    int rtspPort = 554;
    bool hasRtspPort = false;
    std::string xaddr;
    std::string name;
    std::string hardware;
    std::string scopes;
};

struct ResolveResult {
    bool ok = false;
    bool authFailed = false;
    int httpCode = 0;
    std::string errorMessage;
    std::string manufacturer;
    std::string model;
    std::string mediaXaddr;
    std::string ptzXaddr;
    bool ptzSupported = false;
    std::string usedUsername;
    std::string usedPassword;
    std::vector<OnvifProfile> profiles;
};

enum class PtzResult {
    Ok = 0,
    NotSupported = 1,
    Failed = 2
};

// Broadcasts ONVIF WS-Discovery UDP multicast probes (239.255.255.250:3702)
// and collects responding cameras / DVRs on the local network.
std::vector<DiscoveredDevice> discoverDevices(int timeoutMs = 2400,
                                              const std::atomic<bool>* cancelFlag = nullptr);

// Active non-blocking TCP scanner on the Switch's local /24 subnet.
// Finds cameras/DVRs that block UDP multicast (e.g. Tapo, ICSEE, Intelbras behind Wi-Fi AP).
std::vector<DiscoveredDevice> discoverSubnetDevices(
    const std::string& localIp,
    const std::vector<DiscoveredDevice>& alreadyFound,
    const std::atomic<bool>* cancelFlag = nullptr,
    const std::function<void(const std::string&)>& progressCb = nullptr);

// Queries an ONVIF device via libcurl (SOAP 1.2 + WS-Security UsernameToken)
// to obtain device info, media/PTZ endpoints, profiles, and RTSP stream URIs.
ResolveResult resolveDevice(const std::string& deviceXaddr,
                            const std::string& username,
                            const std::string& password);

// Tries preferred credentials first, then common factory defaults automatically,
// and falls back to probing common RTSP endpoints if port 554 is open.
ResolveResult autoResolveDevice(const DiscoveredDevice& dev,
                                const std::string& preferredUser,
                                const std::string& preferredPass);

// Converts a DiscoveredDevice + ResolveResult into cleanly grouped CameraEntry list
// (automatically pairs Main + Sub streams per channel on DVRs/NVRs).
std::vector<CameraEntry> buildCameraEntries(const DiscoveredDevice& dev,
                                            const ResolveResult& res);

// Sends ONVIF PTZ ContinuousMove command via libcurl (panX, tiltY, zoom in [-1.0, 1.0])
PtzResult ptzContinuousMove(const std::string& ptzXaddr,
                            const std::string& profileToken,
                            const std::string& username,
                            const std::string& password,
                            float panX,
                            float tiltY,
                            float zoom = 0.0f);

// Fallback for motorized cameras that only implement RelativeMove
PtzResult ptzRelativeMove(const std::string& ptzXaddr,
                          const std::string& profileToken,
                          const std::string& username,
                          const std::string& password,
                          float panDelta,
                          float tiltDelta,
                          float zoomDelta = 0.0f);

// Sends ONVIF PTZ Stop command via libcurl
bool ptzStop(const std::string& ptzXaddr,
             const std::string& profileToken,
             const std::string& username,
             const std::string& password);

// Sends ONVIF PTZ GotoHomePosition command via libcurl
bool ptzGotoHome(const std::string& ptzXaddr,
                 const std::string& profileToken,
                 const std::string& username,
                 const std::string& password);

} // namespace onvif
