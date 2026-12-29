#include "displays.hpp"

#include "log.hpp"

#include <algorithm>
#include <map>
#include <set>

namespace dar {
namespace {

struct MonitorRecord {
    std::wstring gdiName;
    Rect bounds;
    bool primary = false;
};

BOOL CALLBACK monitorCallback(HMONITOR monitor, HDC, LPRECT, LPARAM data) {
    auto* records = reinterpret_cast<std::vector<MonitorRecord>*>(data);
    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    if (GetMonitorInfoW(monitor, &info)) {
        MonitorRecord record;
        record.gdiName = info.szDevice;
        record.bounds = {info.rcMonitor.left, info.rcMonitor.top,
                         info.rcMonitor.right, info.rcMonitor.bottom};
        record.primary = (info.dwFlags & MONITORINFOF_PRIMARY) != 0;
        if (record.bounds.width() <= 0 || record.bounds.height() <= 0) {
            logWarning("ignoring a display with invalid bounds");
        } else {
            records->push_back(record);
        }
    } else {
        logWindowsError("GetMonitorInfoW", GetLastError());
    }
    return TRUE;
}

struct DisplayConfigRecord {
    std::wstring friendlyName;
    std::wstring devicePath;
};

std::map<std::wstring, DisplayConfigRecord> displayConfigRecords() {
    std::map<std::wstring, DisplayConfigRecord> result;

    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    bool queried = false;
    for (int attempt = 0; attempt < 4; ++attempt) {
        UINT32 pathCount = 0;
        UINT32 modeCount = 0;
        const LONG sizesResult = GetDisplayConfigBufferSizes(
            QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount);
        if (sizesResult != ERROR_SUCCESS) {
            logWindowsError("GetDisplayConfigBufferSizes",
                            static_cast<DWORD>(sizesResult));
            return result;
        }
        paths.assign(pathCount, DISPLAYCONFIG_PATH_INFO{});
        modes.assign(modeCount, DISPLAYCONFIG_MODE_INFO{});
        const LONG queryResult = QueryDisplayConfig(
            QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount,
            modes.data(), nullptr);
        if (queryResult == ERROR_SUCCESS) {
            paths.resize(pathCount);
            queried = true;
            break;
        }
        if (queryResult != ERROR_INSUFFICIENT_BUFFER) {
            logWindowsError("QueryDisplayConfig",
                            static_cast<DWORD>(queryResult));
            return result;
        }
        // The display topology changed between sizing and querying.
    }
    if (!queried) {
        logWarning("QueryDisplayConfig kept reporting an insufficient buffer");
        return result;
    }

    for (const auto& path : paths) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
        source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        source.header.size = sizeof(source);
        source.header.adapterId = path.sourceInfo.adapterId;
        source.header.id = path.sourceInfo.id;
        const LONG sourceResult =
            DisplayConfigGetDeviceInfo(&source.header);
        if (sourceResult != ERROR_SUCCESS) {
            logWindowsError("DisplayConfigGetDeviceInfo source name",
                            static_cast<DWORD>(sourceResult));
            continue;
        }

        DISPLAYCONFIG_TARGET_DEVICE_NAME target{};
        target.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
        target.header.size = sizeof(target);
        target.header.adapterId = path.targetInfo.adapterId;
        target.header.id = path.targetInfo.id;

        DisplayConfigRecord record;
        const LONG targetResult =
            DisplayConfigGetDeviceInfo(&target.header);
        if (targetResult == ERROR_SUCCESS) {
            record.friendlyName = target.monitorFriendlyDeviceName;
            record.devicePath = target.monitorDevicePath;
        } else {
            logWindowsError("DisplayConfigGetDeviceInfo target name",
                            static_cast<DWORD>(targetResult));
        }
        if (!result.emplace(source.viewGdiDeviceName, record).second) {
            logWarning("duplicate display source name; keeping the first");
        }
    }
    return result;
}

}  // namespace

bool enumerateDisplays(std::vector<DisplayInfo>& displays) {
    displays.clear();
    std::vector<MonitorRecord> monitors;
    if (!EnumDisplayMonitors(nullptr, nullptr, monitorCallback,
                             reinterpret_cast<LPARAM>(&monitors))) {
        logWindowsError("EnumDisplayMonitors", GetLastError());
        return false;
    }
    if (monitors.empty()) {
        logError("EnumDisplayMonitors returned no displays");
        return false;
    }
    const auto config = displayConfigRecords();

    std::set<std::wstring> seenKeys;
    for (const auto& monitor : monitors) {
        DisplayInfo display;
        display.gdiName = monitor.gdiName;
        display.bounds = monitor.bounds;
        display.primary = monitor.primary;

        const auto found = config.find(monitor.gdiName);
        if (found != config.end()) {
            display.name = trim(found->second.friendlyName);
            display.key = trim(found->second.devicePath);
        }
        if (display.name.empty()) {
            display.name = monitor.gdiName;
        }
        if (display.key.empty()) {
            display.key = monitor.gdiName + L"|" +
                          std::to_wstring(monitor.bounds.left) + L"," +
                          std::to_wstring(monitor.bounds.top) + L"," +
                          std::to_wstring(monitor.bounds.width()) + L"x" +
                          std::to_wstring(monitor.bounds.height());
        }
        if (!seenKeys.insert(display.key).second) {
            logWarning("duplicate display identity; making the key unique");
            display.key += L"|" + monitor.gdiName + L"|" +
                           std::to_wstring(monitor.bounds.left) + L"," +
                           std::to_wstring(monitor.bounds.top);
            if (!seenKeys.insert(display.key).second) {
                logError("could not make a display identity unique");
                displays.clear();
                return false;
            }
        }
        displays.push_back(display);
    }

    std::sort(displays.begin(), displays.end(),
              [](const DisplayInfo& a, const DisplayInfo& b) {
                  if (a.primary != b.primary) {
                      return a.primary > b.primary;
                  }
                  if (a.bounds.left != b.bounds.left) {
                      return a.bounds.left < b.bounds.left;
                  }
                  return a.bounds.top < b.bounds.top;
              });
    return true;
}

int displayIndexForRect(const std::vector<DisplayInfo>& displays,
                        const Rect& rect) {
    long long bestArea = 0;
    int bestIndex = -1;
    for (size_t i = 0; i < displays.size(); ++i) {
        const Rect& bounds = displays[i].bounds;
        const long left = std::max(rect.left, bounds.left);
        const long top = std::max(rect.top, bounds.top);
        const long right = std::min(rect.right, bounds.right);
        const long bottom = std::min(rect.bottom, bounds.bottom);
        if (right <= left || bottom <= top) {
            continue;
        }
        const long long area = static_cast<long long>(right - left) *
                               static_cast<long long>(bottom - top);
        if (area > bestArea) {
            bestArea = area;
            bestIndex = static_cast<int>(i);
        }
    }
    return bestIndex;
}

}  // namespace dar
