#pragma once

#include "types.hpp"
#include <string>
#include <vector>

namespace intelbras {

// Percent-encodes username/password for safe embedding in RTSP URIs
std::string urlEncode(const std::string& input);

// Injects credentials into an rtsp:// URI if not already present
std::string injectRtspCredentials(const std::string& rtspUri,
                                  const std::string& username,
                                  const std::string& password);

// Masks password when displaying an RTSP URI on screen
std::string maskRtspPassword(const std::string& rtspUri);

// Builds standard Intelbras MHDX / NVD / Multi HD / VIP RTSP URL
// subtype: 0 = Main Stream (HD/Full HD), 1 = Sub Stream (Extra / Leve)
std::string buildRtspUrl(const std::string& ip,
                         int port,
                         const std::string& username,
                         const std::string& password,
                         int channel,
                         int subtype);

// Generates camera entries for a multi-channel Intelbras DVR/NVR
std::vector<CameraEntry> createDvrChannels(const std::string& dvrName,
                                           const std::string& ip,
                                           int rtspPort,
                                           const std::string& username,
                                           const std::string& password,
                                           int channelCount);

} // namespace intelbras
