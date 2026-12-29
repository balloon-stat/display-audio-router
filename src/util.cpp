#include "common.hpp"

#include "log.hpp"

#include <shlobj.h>

#include <algorithm>
#include <cwctype>
#include <limits>

namespace dar {

bool tryUtf8ToWide(const std::string& value, std::wstring& result) {
    result.clear();
    if (value.empty()) {
        return true;
    }
    if (value.size() >
        static_cast<size_t>(std::numeric_limits<int>::max())) {
        logError("UTF-8 to UTF-16 conversion input is too large");
        return false;
    }
    const int inputSize = static_cast<int>(value.size());
    const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                         value.data(), inputSize, nullptr, 0);
    if (size <= 0) {
        logWindowsError("MultiByteToWideChar size query", GetLastError());
        return false;
    }
    result.assign(static_cast<size_t>(size), L'\0');
    const int converted =
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
                            inputSize, result.data(), size);
    if (converted != size) {
        logWindowsError("MultiByteToWideChar conversion", GetLastError());
        result.clear();
        return false;
    }
    return true;
}

bool tryWideToUtf8(const std::wstring& value, std::string& result) {
    result.clear();
    if (value.empty()) {
        return true;
    }
    if (value.size() >
        static_cast<size_t>(std::numeric_limits<int>::max())) {
        logError("UTF-16 to UTF-8 conversion input is too large");
        return false;
    }
    const int inputSize = static_cast<int>(value.size());
    const int size =
        WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(),
                            inputSize, nullptr, 0, nullptr, nullptr);
    if (size <= 0) {
        logWindowsError("WideCharToMultiByte size query", GetLastError());
        return false;
    }
    result.assign(static_cast<size_t>(size), '\0');
    const int converted =
        WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(),
                            inputSize, result.data(), size, nullptr, nullptr);
    if (converted != size) {
        logWindowsError("WideCharToMultiByte conversion", GetLastError());
        result.clear();
        return false;
    }
    return true;
}

std::wstring utf8ToWide(const std::string& value) {
    std::wstring result;
    return tryUtf8ToWide(value, result) ? result : L"";
}

std::string wideToUtf8(const std::wstring& value) {
    std::string result;
    return tryWideToUtf8(value, result) ? result : "";
}

std::wstring trim(const std::wstring& value) {
    size_t first = 0;
    while (first < value.size() && std::iswspace(value[first])) {
        ++first;
    }
    size_t last = value.size();
    while (last > first && std::iswspace(value[last - 1])) {
        --last;
    }
    return value.substr(first, last - first);
}

std::wstring toLower(std::wstring value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](wchar_t ch) { return std::towlower(ch); });
    return value;
}

std::wstring executablePath() {
    std::vector<wchar_t> buffer(1024);
    for (int attempt = 0; attempt < 16; ++attempt) {
        SetLastError(ERROR_SUCCESS);
        const DWORD length = GetModuleFileNameW(
            nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
        const DWORD error = GetLastError();
        if (length == 0) {
            logWindowsError("GetModuleFileNameW", error);
            return L"";
        }
        if (length < buffer.size() - 1 &&
            error != ERROR_INSUFFICIENT_BUFFER) {
            return std::wstring(buffer.data(), length);
        }
        buffer.resize(buffer.size() * 2);
    }
    logError("GetModuleFileNameW path is unexpectedly long");
    return L"";
}

std::wstring appDataDirectory() {
    PWSTR localAppData = nullptr;
    std::wstring base;
    const HRESULT result = SHGetKnownFolderPath(
        FOLDERID_LocalAppData, 0, nullptr, &localAppData);
    if (SUCCEEDED(result) && localAppData) {
        base = localAppData;
        CoTaskMemFree(localAppData);
    } else {
        if (localAppData) {
            CoTaskMemFree(localAppData);
        }
        DWORD required =
            GetEnvironmentVariableW(L"LOCALAPPDATA", nullptr, 0);
        if (required > 0) {
            std::vector<wchar_t> buffer(required);
            const DWORD length = GetEnvironmentVariableW(
                L"LOCALAPPDATA", buffer.data(), required);
            if (length > 0 && length < required) {
                base.assign(buffer.data(), length);
            }
        }
    }
    if (base.empty()) {
        return L"";
    }
    return base + L"\\display-audio-router";
}

bool ensureDirectory(const std::wstring& path) {
    if (path.empty()) {
        return false;
    }
    const DWORD attributes = GetFileAttributesW(path.c_str());
    if (attributes != INVALID_FILE_ATTRIBUTES) {
        if ((attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            return true;
        }
        logError("expected a directory but found a file in the app data path");
        return false;
    }

    const size_t slash = path.find_last_of(L"\\/");
    if (slash != std::wstring::npos && slash > 2) {
        if (!ensureDirectory(path.substr(0, slash))) {
            return false;
        }
    }
    if (CreateDirectoryW(path.c_str(), nullptr)) {
        return true;
    }
    const DWORD error = GetLastError();
    if (error == ERROR_ALREADY_EXISTS) {
        const DWORD createdAttributes = GetFileAttributesW(path.c_str());
        return createdAttributes != INVALID_FILE_ATTRIBUTES &&
               (createdAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    }
    logWindowsError("CreateDirectoryW for app data", error);
    return false;
}

bool writeUtf8File(const std::wstring& path, const std::string& content) {
    if (path.empty()) {
        logError("cannot write a file with an empty path");
        return false;
    }
    const size_t slash = path.find_last_of(L"\\/");
    if (slash != std::wstring::npos &&
        !ensureDirectory(path.substr(0, slash))) {
        return false;
    }

    const std::wstring temporaryPath =
        path + L".tmp." + std::to_wstring(GetCurrentProcessId()) + L"." +
        std::to_wstring(GetCurrentThreadId());
    HANDLE file = CreateFileW(temporaryPath.c_str(), GENERIC_WRITE, 0,
                              nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                              nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        logWindowsError("CreateFileW for temporary output file",
                        GetLastError());
        return false;
    }

    bool ok = true;
    size_t total = 0;
    while (ok && total < content.size()) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(
            content.size() - total, 1024 * 1024));
        DWORD written = 0;
        ok = WriteFile(file, content.data() + total, chunk, &written,
                       nullptr) &&
             written == chunk;
        if (!ok) {
            logWindowsError("WriteFile for temporary output file",
                            GetLastError());
        }
        total += written;
    }
    if (ok && !FlushFileBuffers(file)) {
        logWindowsError("FlushFileBuffers for temporary output file",
                        GetLastError());
        ok = false;
    }
    if (!CloseHandle(file)) {
        logWindowsError("CloseHandle for temporary output file",
                        GetLastError());
        ok = false;
    }

    if (ok && !MoveFileExW(temporaryPath.c_str(), path.c_str(),
                           MOVEFILE_REPLACE_EXISTING |
                               MOVEFILE_WRITE_THROUGH)) {
        logWindowsError("MoveFileExW for output file", GetLastError());
        ok = false;
    }
    if (!ok && !DeleteFileW(temporaryPath.c_str())) {
        const DWORD error = GetLastError();
        if (error != ERROR_FILE_NOT_FOUND) {
            logWindowsError("DeleteFileW for temporary output file", error);
        }
    }
    return ok;
}

FileReadResult readUtf8FileDetailed(const std::wstring& path,
                                    std::string& content, size_t maxBytes) {
    content.clear();
    if (path.empty()) {
        logError("cannot read a file with an empty path");
        return FileReadResult::Error;
    }
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                              nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) {
            return FileReadResult::NotFound;
        }
        logWindowsError("CreateFileW for input file", error);
        return FileReadResult::Error;
    }

    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file, &size) || size.QuadPart < 0 ||
        static_cast<unsigned long long>(size.QuadPart) > maxBytes) {
        logError("input file is unreadable or exceeds the size limit");
        if (!CloseHandle(file)) {
            logWindowsError("CloseHandle for input file", GetLastError());
        }
        return FileReadResult::Error;
    }

    content.assign(static_cast<size_t>(size.QuadPart), '\0');
    size_t total = 0;
    while (total < content.size()) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(
            content.size() - total, 1024 * 1024));
        DWORD read = 0;
        if (!ReadFile(file, content.data() + total, chunk, &read, nullptr) ||
            read == 0) {
            logWindowsError("ReadFile for input file", GetLastError());
            if (!CloseHandle(file)) {
                logWindowsError("CloseHandle for input file", GetLastError());
            }
            content.clear();
            return FileReadResult::Error;
        }
        total += read;
    }
    if (!CloseHandle(file)) {
        logWindowsError("CloseHandle for input file", GetLastError());
        content.clear();
        return FileReadResult::Error;
    }
    return FileReadResult::Ok;
}

bool readUtf8File(const std::wstring& path, std::string& content) {
    return readUtf8FileDetailed(path, content) == FileReadResult::Ok;
}

std::wstring jsonEscape(const std::wstring& value) {
    std::wstring result;
    result.reserve(value.size() + 8);
    for (wchar_t ch : value) {
        switch (ch) {
            case L'"': result += L"\\\""; break;
            case L'\\': result += L"\\\\"; break;
            case L'\b': result += L"\\b"; break;
            case L'\f': result += L"\\f"; break;
            case L'\n': result += L"\\n"; break;
            case L'\r': result += L"\\r"; break;
            case L'\t': result += L"\\t"; break;
            default:
                if (ch < 0x20) {
                    wchar_t buffer[8] = {};
                    wsprintfW(buffer, L"\\u%04x", static_cast<unsigned>(ch));
                    result += buffer;
                } else {
                    result += ch;
                }
                break;
        }
    }
    return result;
}

}  // namespace dar
