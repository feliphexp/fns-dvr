#pragma once

#include "types.hpp"
#include <string>
#include <vector>

namespace config_store {

constexpr const char* kConfigDir  = "sdmc:/switch/fns-dvr";
constexpr const char* kConfigPath = "sdmc:/switch/fns-dvr/cameras.ini";

bool load(AppSettings& settings, std::vector<CameraEntry>& cameras);
bool save(const AppSettings& settings, const std::vector<CameraEntry>& cameras);

} // namespace config_store
