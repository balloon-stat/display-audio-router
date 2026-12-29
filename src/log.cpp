#include "log.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <map>
#include <mutex>

namespace dar {
namespace {

constexpr DWORD64 kMaxLogBytes = 1024 * 1024;
constexpr ULONGLONG kDuplicateSuppressMs = 60 * 1000;

std::mutex g_logMutex;
std::map<std::string, ULONGLONG> g_lastLogByMessage;
std::string g_mode = "unknown";
wchar_t g_crashLogPath[32768] = {};
char g_crashMode[64] = "unknown";
bool g_loggingInitialized = false;

std::string timestamp() {
    SYSTEMTIME time{};
    GetLocalTime(&time);
    char buffer[64] = {};
    std::snprintf(buffer, sizeof(buffer),
                  "%04u-%02u-%02u %02u:%02u:%02u.%03u", time.wYear,
                  time.wMonth, time.wDay, time.wHour, time.wMinute,
                  time.wSecond, time.wMilliseconds);
    return buffer;
}

std::string oneLine(std::string value) {
    for (char& ch : value) {
        if (ch == '\r' || ch == '\n' || ch == '\t') {
            ch = ' ';
        }
    }
    return value;
}

bool writeAll(HANDLE file, const char* data, DWORD size) {
    DWORD total = 0;
    while (total < size) {
        DWORD written = 0;
        if (!WriteFile(file, data + total, size - total, &written, nullptr) ||
            written == 0) {
            return false;
        }
        total += written;
    }
    return true;
}

void rotateLogIfNeeded(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA attributes{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard,
                              &attributes)) {
        return;
    }
    const DWORD64 size =
        (static_cast<DWORD64>(attributes.nFileSizeHigh) << 32) |
        attributes.nFileSizeLow;
    if (size <= kMaxLogBytes) {
        return;
    }
    const std::wstring rotated = path + L".1";
    MoveFileExW(path.c_str(), rotated.c_str(),
                MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
}

bool appendLogLine(const char* level, const std::string& message,
                   bool flush) {
    const std::wstring path = logFilePath();
    if (path.empty() || !ensureDirectory(logDirectory())) {
        return false;
    }
    rotateLogIfNeeded(path);

    HANDLE file = CreateFileW(path.c_str(), FILE_APPEND_DATA,
                              FILE_SHARE_READ | FILE_SHARE_WRITE |
                                  FILE_SHARE_DELETE,
                              nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                              nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }

    std::string line = timestamp() + " [" + level + "] [" + g_mode +
                       "] [thread " +
                       std::to_string(GetCurrentThreadId()) + "] " +
                       oneLine(message) + "\r\n";
    const bool ok =
        writeAll(file, line.data(), static_cast<DWORD>(line.size())) &&
        (!flush || FlushFileBuffers(file));
    CloseHandle(file);
    return ok;
}

void logMessage(const char* level, const std::string& message, bool flush,
                bool suppressDuplicates) {
    try {
        std::lock_guard<std::mutex> lock(g_logMutex);
        if (suppressDuplicates) {
            const std::string key = std::string(level) + "\n" + message;
            const ULONGLONG now = GetTickCount64();
            const auto found = g_lastLogByMessage.find(key);
            if (found != g_lastLogByMessage.end() &&
                now - found->second < kDuplicateSuppressMs) {
                return;
            }
            g_lastLogByMessage[key] = now;
            if (g_lastLogByMessage.size() > 256) {
                g_lastLogByMessage.clear();
                g_lastLogByMessage[key] = now;
            }
        }
        appendLogLine(level, message, flush);
    } catch (...) {
        // Logging must never make the original failure worse.
    }
}

void writeCrashLine(const char* text) {
    if (g_crashLogPath[0] == L'\0') {
        return;
    }
    HANDLE file = CreateFileW(g_crashLogPath, FILE_APPEND_DATA,
                              FILE_SHARE_READ | FILE_SHARE_WRITE |
                                  FILE_SHARE_DELETE,
                              nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                              nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return;
    }
    DWORD written = 0;
    WriteFile(file, text, static_cast<DWORD>(std::strlen(text)), &written,
              nullptr);
    FlushFileBuffers(file);
    CloseHandle(file);
}

LONG WINAPI unhandledExceptionFilter(EXCEPTION_POINTERS* pointers) {
    SYSTEMTIME time{};
    GetLocalTime(&time);
    DWORD code = 0;
    DWORD flags = 0;
    void* address = nullptr;
    if (pointers && pointers->ExceptionRecord) {
        code = pointers->ExceptionRecord->ExceptionCode;
        flags = pointers->ExceptionRecord->ExceptionFlags;
        address = pointers->ExceptionRecord->ExceptionAddress;
    }
    HMODULE module = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       static_cast<LPCWSTR>(address), &module);
    const uintptr_t rva =
        module ? reinterpret_cast<uintptr_t>(address) -
                     reinterpret_cast<uintptr_t>(module)
               : 0;
    ULONG_PTR faultKind = 0;
    ULONG_PTR faultAddress = 0;
    if (pointers && pointers->ExceptionRecord &&
        pointers->ExceptionRecord->NumberParameters >= 2) {
        faultKind = pointers->ExceptionRecord->ExceptionInformation[0];
        faultAddress = pointers->ExceptionRecord->ExceptionInformation[1];
    }
    uintptr_t rip = 0;
    uintptr_t rsp = 0;
    if (pointers && pointers->ContextRecord) {
        rip = static_cast<uintptr_t>(pointers->ContextRecord->Rip);
        rsp = static_cast<uintptr_t>(pointers->ContextRecord->Rsp);
    }
    char buffer[1024] = {};
    std::snprintf(
        buffer, sizeof(buffer),
        "%04u-%02u-%02u %02u:%02u:%02u.%03u [FATAL] [%s] [thread %lu] "
        "unhandled exception code=0x%08lx flags=0x%08lx address=%p "
        "module=%p rva=0x%llx faultKind=%llu faultAddress=0x%llx "
        "rip=0x%llx rsp=0x%llx\r\n",
        time.wYear, time.wMonth, time.wDay, time.wHour, time.wMinute,
        time.wSecond, time.wMilliseconds, g_crashMode,
        static_cast<unsigned long>(GetCurrentThreadId()),
        static_cast<unsigned long>(code),
        static_cast<unsigned long>(flags), address,
        static_cast<void*>(module),
        static_cast<unsigned long long>(rva),
        static_cast<unsigned long long>(faultKind),
        static_cast<unsigned long long>(faultAddress),
        static_cast<unsigned long long>(rip),
        static_cast<unsigned long long>(rsp));
    writeCrashLine(buffer);
    void* frames[24] = {};
    const USHORT frameCount = CaptureStackBackTrace(0, 24, frames, nullptr);
    for (USHORT i = 0; i < frameCount; ++i) {
        HMODULE frameModule = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           static_cast<LPCWSTR>(frames[i]), &frameModule);
        const uintptr_t frameRva =
            frameModule ? reinterpret_cast<uintptr_t>(frames[i]) -
                              reinterpret_cast<uintptr_t>(frameModule)
                        : 0;
        char frameBuffer[256] = {};
        std::snprintf(frameBuffer, sizeof(frameBuffer),
                      "  frame %u address=%p module=%p rva=0x%llx\r\n",
                      static_cast<unsigned>(i), frames[i],
                      static_cast<void*>(frameModule),
                      static_cast<unsigned long long>(frameRva));
        writeCrashLine(frameBuffer);
    }
    // Let Windows Error Reporting and any debugger handle the crash normally.
    return EXCEPTION_CONTINUE_SEARCH;
}

void terminateHandler() {
    logError("std::terminate was called; aborting the process");
    std::abort();
}

void invalidParameterHandler(const wchar_t*, const wchar_t*, const wchar_t*,
                             unsigned int, uintptr_t) {
    logError("invalid CRT parameter; aborting the process");
    std::abort();
}

void pureCallHandler() {
    logError("pure virtual function call; aborting the process");
    std::abort();
}

}  // namespace

std::wstring logDirectory() {
    return appDataDirectory();
}

std::wstring logFilePath() {
    const std::wstring directory = logDirectory();
    if (directory.empty()) {
        return L"";
    }
    return directory + L"\\display-audio-router.log";
}

bool initializeLogging(const char* mode) {
    try {
        std::lock_guard<std::mutex> lock(g_logMutex);
        g_mode = mode && mode[0] ? mode : "unknown";
        std::strncpy(g_crashMode, g_mode.c_str(), sizeof(g_crashMode) - 1);
        g_crashMode[sizeof(g_crashMode) - 1] = '\0';

        const std::wstring path = logFilePath();
        if (path.empty() || path.size() >=
                                sizeof(g_crashLogPath) / sizeof(wchar_t)) {
            return false;
        }
        std::wcsncpy(g_crashLogPath, path.c_str(),
                     sizeof(g_crashLogPath) / sizeof(wchar_t) - 1);
        g_crashLogPath[sizeof(g_crashLogPath) / sizeof(wchar_t) - 1] = L'\0';

        if (!g_loggingInitialized) {
            SetUnhandledExceptionFilter(unhandledExceptionFilter);
            std::set_terminate(terminateHandler);
            _set_invalid_parameter_handler(invalidParameterHandler);
            _set_purecall_handler(pureCallHandler);
            g_loggingInitialized = true;
        }
    } catch (...) {
        return false;
    }

    const bool directoryReady = ensureDirectory(logDirectory());
    logInfo(directoryReady ? "process started"
                           : "process started; log directory is unavailable");
    return directoryReady;
}

void logInfo(const std::string& message) {
    logMessage("INFO", message, false, false);
}

void logWarning(const std::string& message) {
    logMessage("WARN", message, false, true);
}

void logError(const std::string& message) {
    logMessage("ERROR", message, true, true);
}

void logWindowsError(const std::string& operation, DWORD error) {
    char buffer[32] = {};
    std::snprintf(buffer, sizeof(buffer), "0x%08lx",
                  static_cast<unsigned long>(error));
    logError(operation + " failed; Windows error " +
             std::to_string(error) + " (" + buffer + ")");
}

void logHResult(const std::string& operation, HRESULT result) {
    char buffer[32] = {};
    std::snprintf(buffer, sizeof(buffer), "0x%08lx",
                  static_cast<unsigned long>(
                      static_cast<DWORD>(result)));
    logError(operation + " failed; HRESULT " + buffer);
}

}  // namespace dar
