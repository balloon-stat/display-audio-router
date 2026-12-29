#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>

#include <cstdint>
#include <string>
#include <vector>

#include "types.hpp"

namespace dar {

struct DisplayInfo {
    std::wstring key;
    std::wstring name;
    std::wstring gdiName;
    Rect bounds;
    bool primary = false;
};

struct AudioDeviceInfo {
    std::wstring id;
    std::wstring name;
    bool active = true;
};

bool tryUtf8ToWide(const std::string& value, std::wstring& result);
bool tryWideToUtf8(const std::wstring& value, std::string& result);
std::wstring utf8ToWide(const std::string& value);
std::string wideToUtf8(const std::wstring& value);
std::wstring trim(const std::wstring& value);
std::wstring toLower(std::wstring value);
std::wstring executablePath();
std::wstring appDataDirectory();
bool ensureDirectory(const std::wstring& path);
bool writeUtf8File(const std::wstring& path, const std::string& content);

enum class FileReadResult {
    Ok,
    NotFound,
    Error,
};

FileReadResult readUtf8FileDetailed(const std::wstring& path,
                                    std::string& content,
                                    size_t maxBytes = 1024 * 1024);
bool readUtf8File(const std::wstring& path, std::string& content);
std::wstring jsonEscape(const std::wstring& value);

}  // namespace dar
