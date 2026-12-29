#pragma once

#include "common.hpp"

#include <map>

namespace dar {

struct Settings {
    bool autoSwitch = true;
    bool autostart = false;
    std::map<std::wstring, std::wstring> displayDevices;
};

enum class SettingsLoadResult {
    Loaded,
    Missing,
    Error,
};

SettingsLoadResult loadSettings(Settings& settings);
bool saveSettings(const Settings& settings);

bool installIntegration(bool autostart);
bool uninstallIntegration();

}  // namespace dar
