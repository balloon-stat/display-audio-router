#include "app.hpp"
#include "log.hpp"
#include "native_host.hpp"
#include "settings.hpp"

#include <cwchar>
#include <exception>
#include <new>
#include <string>

namespace {

bool hasArgument(const std::wstring& command, const wchar_t* argument) {
    size_t pos = 0;
    while ((pos = command.find(argument, pos)) != std::wstring::npos) {
        const size_t end = pos + std::wcslen(argument);
        const bool startsAtBoundary =
            pos == 0 || command[pos - 1] == L' ' || command[pos - 1] == L'\t';
        const bool endsAtBoundary =
            end == command.size() || command[end] == L' ' ||
            command[end] == L'\t';
        if (startsAtBoundary && endsAtBoundary) {
            return true;
        }
        ++pos;
    }
    return false;
}

int runMain(HINSTANCE instance, const std::wstring& command) {
    const bool nativeHost =
        command.rfind(L"chrome-extension://", 0) == 0 ||
        command.find(L" chrome-extension://") != std::wstring::npos;
    dar::initializeLogging(nativeHost ? "native-host" : "app");

    if (nativeHost) {
        return dar::runNativeHost();
    }

    if (hasArgument(command, L"--install")) {
        dar::Settings settings;
        const dar::SettingsLoadResult loadResult =
            dar::loadSettings(settings);
        if (loadResult == dar::SettingsLoadResult::Error) {
            MessageBoxW(nullptr,
                        L"設定ファイルを読み取れないため、登録を中止しました。"
                        L"ログを確認してください。",
                        L"display-audio-router", MB_OK | MB_ICONERROR);
            return 1;
        }
        const bool ok = dar::installIntegration(settings.autostart);
        MessageBoxW(nullptr,
                    ok ? (settings.autostart
                              ? L"Edge連携と自動起動を登録しました。"
                              : L"Edge連携を登録しました。自動起動はオフです。")
                       : L"登録できませんでした。ログを確認してください。",
                    L"display-audio-router",
                    MB_OK | (ok ? MB_ICONINFORMATION : MB_ICONERROR));
        return ok ? 0 : 1;
    }

    if (hasArgument(command, L"--uninstall")) {
        const bool ok = dar::uninstallIntegration();
        MessageBoxW(nullptr,
                    ok ? L"Edge連携と自動起動の登録を解除しました。"
                       : L"登録を解除できませんでした。ログを確認してください。",
                    L"display-audio-router",
                    MB_OK | (ok ? MB_ICONINFORMATION : MB_ICONERROR));
        return ok ? 0 : 1;
    }

    const bool showSettings = hasArgument(command, L"--settings") ||
                              !hasArgument(command, L"--tray");
    return dar::runTrayApp(instance, showSettings);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR commandLine, int) {
    const std::wstring command = commandLine ? commandLine : L"";
    const bool nativeHost =
        command.rfind(L"chrome-extension://", 0) == 0 ||
        command.find(L" chrome-extension://") != std::wstring::npos;
    try {
        return runMain(instance, command);
    } catch (const std::bad_alloc&) {
        dar::initializeLogging(nativeHost ? "native-host" : "app");
        dar::logError("fatal out-of-memory exception");
    } catch (const std::exception& error) {
        dar::initializeLogging(nativeHost ? "native-host" : "app");
        dar::logError(std::string("fatal exception: ") + error.what());
    } catch (...) {
        dar::initializeLogging(nativeHost ? "native-host" : "app");
        dar::logError("fatal unknown exception");
    }
    if (!nativeHost) {
        MessageBoxW(nullptr,
                    L"予期しないエラーで終了します。ログを確認してください。",
                    L"display-audio-router", MB_OK | MB_ICONERROR);
    }
    return 1;
}
