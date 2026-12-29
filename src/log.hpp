#pragma once

#include "common.hpp"

#include <string>

namespace dar {

// Initializes append-only logging under
// %LOCALAPPDATA%\display-audio-router. Logging is best-effort: a failure to
// write the log never changes the result of the operation being logged.
bool initializeLogging(const char* mode);
std::wstring logDirectory();
std::wstring logFilePath();

void logInfo(const std::string& message);
void logWarning(const std::string& message);
void logError(const std::string& message);
void logWindowsError(const std::string& operation, DWORD error);
void logHResult(const std::string& operation, HRESULT result);

}  // namespace dar
