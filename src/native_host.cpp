#include "native_host.hpp"

#include "common.hpp"
#include "log.hpp"

#include <fcntl.h>
#include <io.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>

namespace dar {
namespace {

constexpr wchar_t kPipeName[] = L"\\\\.\\pipe\\display-audio-router";
constexpr uint32_t kMaxMessageBytes = 1024 * 1024;

bool writeAll(HANDLE handle, const void* data, DWORD size) {
    const BYTE* bytes = static_cast<const BYTE*>(data);
    DWORD writtenTotal = 0;
    while (writtenTotal < size) {
        DWORD written = 0;
        if (!WriteFile(handle, bytes + writtenTotal, size - writtenTotal,
                       &written, nullptr)) {
            logWindowsError("WriteFile to resident app pipe", GetLastError());
            return false;
        }
        if (written == 0) {
            logError("WriteFile to resident app pipe wrote zero bytes");
            return false;
        }
        writtenTotal += written;
    }
    return true;
}

bool sendToPipe(HANDLE pipe, const std::string& json) {
    if (json.size() > kMaxMessageBytes) {
        logError("refusing to send an oversized pipe message");
        return false;
    }
    const uint32_t length = static_cast<uint32_t>(json.size());
    return writeAll(pipe, &length, sizeof(length)) &&
           (length == 0 || writeAll(pipe, json.data(), length));
}

HANDLE connectPipeOnce(DWORD* error = nullptr) {
    HANDLE pipe = CreateFileW(kPipeName, GENERIC_WRITE, 0, nullptr,
                              OPEN_EXISTING, 0, nullptr);
    if (pipe != INVALID_HANDLE_VALUE) {
        return pipe;
    }
    DWORD lastError = GetLastError();
    if (lastError == ERROR_PIPE_BUSY) {
        if (!WaitNamedPipeW(kPipeName, 1000)) {
            lastError = GetLastError();
        } else {
            pipe = CreateFileW(kPipeName, GENERIC_WRITE, 0, nullptr,
                               OPEN_EXISTING, 0, nullptr);
            if (pipe != INVALID_HANDLE_VALUE) {
                return pipe;
            }
            lastError = GetLastError();
        }
    }
    if (error) {
        *error = lastError;
    }
    return INVALID_HANDLE_VALUE;
}

bool startResidentApp(HANDLE& processHandle) {
    processHandle = nullptr;
    const std::wstring exe = executablePath();
    if (exe.empty()) {
        return false;
    }
    std::wstring command = L"\"" + exe + L"\" --tray";
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW, nullptr, nullptr, &startup,
                        &process)) {
        logWindowsError("CreateProcessW for resident app", GetLastError());
        return false;
    }
    if (!CloseHandle(process.hThread)) {
        logWindowsError("CloseHandle for resident app thread", GetLastError());
    }
    processHandle = process.hProcess;
    logInfo("started resident app");
    return true;
}

HANDLE connectPipeWithResidentStart() {
    DWORD error = ERROR_SUCCESS;
    HANDLE pipe = connectPipeOnce(&error);
    if (pipe != INVALID_HANDLE_VALUE) {
        return pipe;
    }
    // A busy pipe means the resident app is already running; starting
    // another copy would only make it ask for the settings through the
    // same busy pipe, spawning copies in a loop. Only start the
    // resident app when no pipe exists at all.
    if (error != ERROR_FILE_NOT_FOUND) {
        logWindowsError("connect to resident app pipe", error);
        return INVALID_HANDLE_VALUE;
    }

    HANDLE process = nullptr;
    if (!startResidentApp(process)) {
        return INVALID_HANDLE_VALUE;
    }
    for (int i = 0; i < 50; ++i) {
        Sleep(100);
        pipe = connectPipeOnce();
        if (pipe != INVALID_HANDLE_VALUE) {
            break;
        }
        if (process && WaitForSingleObject(process, 0) == WAIT_OBJECT_0) {
            DWORD exitCode = 0;
            if (GetExitCodeProcess(process, &exitCode)) {
                logError("resident app exited before opening its pipe; exit "
                         "code " +
                         std::to_string(exitCode));
            } else {
                logWindowsError("GetExitCodeProcess for resident app",
                                GetLastError());
            }
            break;
        }
    }
    if (process && !CloseHandle(process)) {
        logWindowsError("CloseHandle for resident app process", GetLastError());
    }
    if (pipe == INVALID_HANDLE_VALUE) {
        logError("resident app pipe did not become available");
    }
    return pipe;
}

enum class ReadResult {
    Ok,
    EndOfFile,
    Error,
};

ReadResult readExact(FILE* stream, void* data, size_t size) {
    const size_t read = std::fread(data, 1, size, stream);
    if (read == size) {
        return ReadResult::Ok;
    }
    if (std::feof(stream) && read == 0) {
        return ReadResult::EndOfFile;
    }
    if (std::ferror(stream)) {
        logError("reading a native messaging message failed; errno " +
                 std::to_string(errno));
    } else {
        logError("native messaging message was truncated");
    }
    return ReadResult::Error;
}

}  // namespace

bool sendPipeMessage(const char* json) {
    if (!json) {
        logError("refusing to send a null pipe message");
        return false;
    }
    HANDLE pipe = connectPipeWithResidentStart();
    if (pipe == INVALID_HANDLE_VALUE) {
        return false;
    }
    const bool ok = sendToPipe(pipe, json);
    if (!CloseHandle(pipe)) {
        logWindowsError("CloseHandle for resident app pipe", GetLastError());
        return false;
    }
    return ok;
}

int runNativeHost() {
    if (_setmode(_fileno(stdin), _O_BINARY) == -1 ||
        _setmode(_fileno(stdout), _O_BINARY) == -1) {
        logError("could not set native messaging streams to binary mode");
        return 1;
    }

    HANDLE pipe = INVALID_HANDLE_VALUE;
    int exitCode = 0;
    for (;;) {
        uint32_t length = 0;
        const ReadResult lengthResult =
            readExact(stdin, &length, sizeof(length));
        if (lengthResult == ReadResult::EndOfFile) {
            break;
        }
        if (lengthResult != ReadResult::Ok) {
            exitCode = 1;
            break;
        }
        if (length == 0 || length > kMaxMessageBytes) {
            logError("native messaging message has an invalid length: " +
                     std::to_string(length));
            exitCode = 1;
            break;
        }
        std::string json(length, '\0');
        if (readExact(stdin, json.data(), length) != ReadResult::Ok) {
            exitCode = 1;
            break;
        }

        bool sent = false;
        for (int attempt = 0; attempt < 2 && !sent; ++attempt) {
            if (pipe == INVALID_HANDLE_VALUE) {
                pipe = connectPipeWithResidentStart();
            }
            if (pipe != INVALID_HANDLE_VALUE && sendToPipe(pipe, json)) {
                sent = true;
                break;
            }
            if (pipe != INVALID_HANDLE_VALUE) {
                if (!CloseHandle(pipe)) {
                    logWindowsError("CloseHandle for failed resident pipe",
                                    GetLastError());
                }
                pipe = INVALID_HANDLE_VALUE;
            }
        }
        if (!sent) {
            // Exit instead of silently dropping messages. Edge then sees
            // the disconnect and the extension schedules a reconnect,
            // which also clears the resident app's stale Edge state.
            logError("could not deliver a native messaging message to the "
                     "resident app; exiting for reconnect");
            exitCode = 1;
            break;
        }
    }

    if (pipe != INVALID_HANDLE_VALUE && !CloseHandle(pipe)) {
        logWindowsError("CloseHandle for resident app pipe", GetLastError());
        exitCode = 1;
    }
    logInfo("native host exiting with code " + std::to_string(exitCode));
    return exitCode;
}

}  // namespace dar
