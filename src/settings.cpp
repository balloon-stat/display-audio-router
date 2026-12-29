#include "settings.hpp"

#include "log.hpp"

#include <set>
#include <sstream>

namespace dar {
namespace {

constexpr wchar_t kExtensionId[] = L"nbnlddehcagnehoomdnafdmdlagaepoe";
constexpr wchar_t kHostName[] = L"com.balloonstat.display_audio_router";
constexpr wchar_t kRunKey[] =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kRunValue[] = L"display-audio-router";
constexpr wchar_t kNativeHostKey[] =
    L"Software\\Microsoft\\Edge\\NativeMessagingHosts\\"
    L"com.balloonstat.display_audio_router";

bool setRegistryString(const wchar_t* keyPath, const wchar_t* valueName,
                       const std::wstring& value,
                       const std::string& operation) {
    HKEY key = nullptr;
    const LONG opened = RegCreateKeyExW(HKEY_CURRENT_USER, keyPath, 0, nullptr,
                                        0, KEY_SET_VALUE, nullptr, &key,
                                        nullptr);
    if (opened != ERROR_SUCCESS) {
        logWindowsError(operation + " (RegCreateKeyExW)",
                        static_cast<DWORD>(opened));
        return false;
    }
    const LONG written = RegSetValueExW(
        key, valueName, 0, REG_SZ,
        reinterpret_cast<const BYTE*>(value.c_str()),
        static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t)));
    const LONG closed = RegCloseKey(key);
    if (written != ERROR_SUCCESS) {
        logWindowsError(operation + " (RegSetValueExW)",
                        static_cast<DWORD>(written));
        return false;
    }
    if (closed != ERROR_SUCCESS) {
        logWindowsError(operation + " (RegCloseKey)",
                        static_cast<DWORD>(closed));
        return false;
    }
    return true;
}

bool deleteRegistryValue(const wchar_t* keyPath, const wchar_t* valueName,
                         const std::string& operation) {
    HKEY key = nullptr;
    const LONG opened =
        RegOpenKeyExW(HKEY_CURRENT_USER, keyPath, 0, KEY_SET_VALUE, &key);
    if (opened == ERROR_FILE_NOT_FOUND) {
        return true;
    }
    if (opened != ERROR_SUCCESS) {
        logWindowsError(operation + " (RegOpenKeyExW)",
                        static_cast<DWORD>(opened));
        return false;
    }
    const LONG deleted = RegDeleteValueW(key, valueName);
    const LONG closed = RegCloseKey(key);
    if (deleted != ERROR_SUCCESS && deleted != ERROR_FILE_NOT_FOUND) {
        logWindowsError(operation + " (RegDeleteValueW)",
                        static_cast<DWORD>(deleted));
        return false;
    }
    if (closed != ERROR_SUCCESS) {
        logWindowsError(operation + " (RegCloseKey)",
                        static_cast<DWORD>(closed));
        return false;
    }
    return true;
}

std::wstring settingsPath() {
    const std::wstring directory = appDataDirectory();
    if (directory.empty()) {
        return L"";
    }
    return directory + L"\\settings.tsv";
}

std::wstring nativeHostManifestPath() {
    const std::wstring directory = appDataDirectory();
    if (directory.empty()) {
        return L"";
    }
    return directory + L"\\native-host-manifest.json";
}

bool setAutostart(bool enabled) {
    if (!enabled) {
        return deleteRegistryValue(kRunKey, kRunValue,
                                   "remove autostart registration");
    }
    const std::wstring exe = executablePath();
    if (exe.empty()) {
        logError("cannot register autostart without the executable path");
        return false;
    }
    return setRegistryString(kRunKey, kRunValue,
                             L"\"" + exe + L"\" --tray",
                             "register autostart");
}

bool parseBooleanField(const std::wstring& value, bool& result) {
    if (value == L"0") {
        result = false;
        return true;
    }
    if (value == L"1") {
        result = true;
        return true;
    }
    return false;
}

bool containsSettingsDelimiter(const std::wstring& value) {
    return value.find_first_of(L"\t\r\n") != std::wstring::npos;
}

}  // namespace

SettingsLoadResult loadSettings(Settings& settings) {
    settings = Settings{};
    std::string content;
    const FileReadResult readResult =
        readUtf8FileDetailed(settingsPath(), content);
    if (readResult == FileReadResult::NotFound) {
        return SettingsLoadResult::Missing;
    }
    if (readResult != FileReadResult::Ok) {
        return SettingsLoadResult::Error;
    }
    if (content.size() >= 3 &&
        static_cast<unsigned char>(content[0]) == 0xef &&
        static_cast<unsigned char>(content[1]) == 0xbb &&
        static_cast<unsigned char>(content[2]) == 0xbf) {
        content.erase(0, 3);
    }
    if (content.empty()) {
        logError("settings file is empty; keeping it unchanged");
        return SettingsLoadResult::Error;
    }

    Settings loaded;
    std::set<std::wstring> seenKeys;
    std::istringstream stream(content);
    std::string line;
    size_t lineNumber = 0;
    while (std::getline(stream, line)) {
        ++lineNumber;
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.empty()) {
            continue;
        }

        std::vector<std::wstring> fields;
        size_t start = 0;
        while (true) {
            const size_t tab = line.find('\t', start);
            std::wstring field;
            if (!tryUtf8ToWide(
                    line.substr(start, tab == std::string::npos
                                           ? std::string::npos
                                           : tab - start),
                    field)) {
                logError("settings file contains invalid UTF-8 at line " +
                         std::to_string(lineNumber));
                return SettingsLoadResult::Error;
            }
            fields.push_back(field);
            if (tab == std::string::npos) {
                break;
            }
            start = tab + 1;
        }

        if (fields.size() == 2 &&
            (fields[0] == L"auto_switch" || fields[0] == L"autostart")) {
            if (!seenKeys.insert(fields[0]).second) {
                logError("settings file has a duplicate key at line " +
                         std::to_string(lineNumber));
                return SettingsLoadResult::Error;
            }
            bool value = false;
            if (!parseBooleanField(fields[1], value)) {
                logError("settings file has an invalid boolean at line " +
                         std::to_string(lineNumber));
                return SettingsLoadResult::Error;
            }
            if (fields[0] == L"auto_switch") {
                loaded.autoSwitch = value;
            } else {
                loaded.autostart = value;
            }
        } else if (fields.size() == 3 && fields[0] == L"display" &&
                   !fields[1].empty() && !fields[2].empty()) {
            if (!loaded.displayDevices.emplace(fields[1], fields[2]).second) {
                logError("settings file has a duplicate display at line " +
                         std::to_string(lineNumber));
                return SettingsLoadResult::Error;
            }
        } else if (!fields.empty() && fields[0] == L"display") {
            logError("settings file has an invalid display entry at line " +
                     std::to_string(lineNumber));
            return SettingsLoadResult::Error;
        } else {
            // Unknown keys are ignored for forward compatibility, but they
            // are not silently discarded without a trace.
            logWarning("ignoring an unknown settings entry at line " +
                       std::to_string(lineNumber));
        }
    }
    if (stream.bad()) {
        logError("failed while parsing the settings file");
        return SettingsLoadResult::Error;
    }

    settings = loaded;
    return SettingsLoadResult::Loaded;
}

bool saveSettings(const Settings& settings) {
    const std::wstring directory = appDataDirectory();
    if (!ensureDirectory(directory)) {
        return false;
    }

    std::ostringstream stream;
    stream << "auto_switch\t" << (settings.autoSwitch ? 1 : 0) << "\n";
    stream << "autostart\t" << (settings.autostart ? 1 : 0) << "\n";
    for (const auto& item : settings.displayDevices) {
        if (item.first.empty() || item.second.empty() ||
            containsSettingsDelimiter(item.first) ||
            containsSettingsDelimiter(item.second)) {
            logError("refusing to save an invalid display/device mapping");
            return false;
        }
        std::string displayKey;
        std::string deviceId;
        if (!tryWideToUtf8(item.first, displayKey) ||
            !tryWideToUtf8(item.second, deviceId)) {
            return false;
        }
        stream << "display\t" << displayKey << '\t' << deviceId << "\n";
    }
    if (!stream) {
        logError("failed to serialize settings");
        return false;
    }
    return writeUtf8File(settingsPath(), stream.str());
}

bool installIntegration(bool autostart) {
    const std::wstring directory = appDataDirectory();
    const std::wstring exe = executablePath();
    if (!ensureDirectory(directory) || exe.empty()) {
        logError("cannot install Edge integration without app data or the "
                 "executable path");
        return false;
    }

    std::string hostName;
    std::string exeJson;
    std::string extensionId;
    if (!tryWideToUtf8(kHostName, hostName) ||
        !tryWideToUtf8(jsonEscape(exe), exeJson) ||
        !tryWideToUtf8(kExtensionId, extensionId)) {
        return false;
    }

    std::ostringstream manifest;
    manifest << "{\n"
             << "  \"name\": \"" << hostName << "\",\n"
             << "  \"description\": \"display-audio-router native host\",\n"
             << "  \"path\": \"" << exeJson << "\",\n"
             << "  \"type\": \"stdio\",\n"
             << "  \"allowed_origins\": [\"chrome-extension://"
             << extensionId << "/\"]\n"
             << "}\n";
    if (!manifest) {
        logError("failed to serialize the native host manifest");
        return false;
    }

    const std::wstring manifestPath = nativeHostManifestPath();
    if (!writeUtf8File(manifestPath, manifest.str())) {
        return false;
    }
    if (!setRegistryString(kNativeHostKey, nullptr, manifestPath,
                           "register Edge native messaging host")) {
        logError("native host manifest was written, but its registry "
                 "registration failed");
        return false;
    }
    if (!setAutostart(autostart)) {
        logError("Edge integration was registered, but updating autostart "
                 "failed");
        return false;
    }
    return true;
}

bool uninstallIntegration() {
    bool ok = deleteRegistryValue(kNativeHostKey, nullptr,
                                  "remove Edge native messaging host value");
    const LONG deletedKey =
        RegDeleteKeyW(HKEY_CURRENT_USER, kNativeHostKey);
    if (deletedKey != ERROR_SUCCESS &&
        deletedKey != ERROR_FILE_NOT_FOUND) {
        logWindowsError("remove Edge native messaging host key",
                        static_cast<DWORD>(deletedKey));
        ok = false;
    }
    ok = setAutostart(false) && ok;
    return ok;
}

}  // namespace dar
