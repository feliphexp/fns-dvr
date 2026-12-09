#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace snapshot {

constexpr const char* kSnapshotDir = "sdmc:/switch/fns-dvr/snapshots";

// Saves a YUV420P frame as a high-quality JPEG image on the Switch SD card.
// Returns true on success and populates outPath with the saved file path.
bool saveYuv420pAsJpeg(int width,
                       int height,
                       const std::vector<uint8_t>& yBuf,
                       const std::vector<uint8_t>& uBuf,
                       const std::vector<uint8_t>& vBuf,
                       const std::string& cameraName,
                       std::string& outPath);

} // namespace snapshot
