#include "app.hpp"

#include "audio.hpp"
#include "displays.hpp"
#include "log.hpp"
#include "native_host.hpp"
#include "resource.h"
#include "router.hpp"
#include "settings.hpp"

#include <commctrl.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <tlhelp32.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <exception>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace dar {
namespace {

constexpr wchar_t kWindowClass[] = L"display-audio-router-window";
constexpr wchar_t kPipeName[] = L"\\\\.\\pipe\\display-audio-router";
constexpr UINT WM_APP_PIPE_MESSAGE = WM_APP + 1;
constexpr UINT WM_APP_EDGE_DISCONNECTED = WM_APP + 2;
constexpr UINT WM_APP_AUDIO_CHANGED = WM_APP + 3;
constexpr UINT WM_APP_EVALUATE = WM_APP + 4;
constexpr UINT WM_TRAYICON = WM_APP + 5;
constexpr UINT WM_APP_VOLUME_CHANGED = WM_APP + 6;
constexpr UINT_PTR TIMER_EVALUATE = 1;
constexpr UINT_PTR TIMER_DEBOUNCE = 2;
constexpr UINT_PTR TIMER_AUDIO_REFRESH = 3;
constexpr DWORD kStablePlaybackMs = 1200;

constexpr int IDC_STATUS = 1001;
constexpr int IDC_AUTO_SWITCH = 1002;
constexpr int IDC_AUTOSTART = 1003;
constexpr int IDC_CURRENT_DEVICE = 1004;
constexpr int IDC_VOLUME = 1005;
constexpr int IDC_VOLUME_LABEL = 1006;
constexpr int IDC_MUTE = 1007;
constexpr int IDC_SAVE = 1008;
constexpr int IDC_INSTALL = 1009;
constexpr int IDC_CLOSE = 1010;
constexpr int IDC_REFRESH = 1011;
constexpr int IDC_MESSAGE = 1012;
constexpr int IDC_DISPLAY_COMBO_BASE = 1100;

constexpr int IDM_SETTINGS = 2001;
constexpr int IDM_AUTO_SWITCH = 2002;
constexpr int IDM_VOLUME_UP = 2003;
constexpr int IDM_VOLUME_DOWN = 2004;
constexpr int IDM_MUTE = 2005;
constexpr int IDM_EXIT = 2006;
constexpr int IDM_OPEN_LOG_FOLDER = 2007;

struct WindowRecord {
    DWORD processId = 0;
    Rect bounds;
    bool foreground = false;
};

struct EnumWindowsData {
    std::vector<WindowRecord> windows;
    HWND foreground = nullptr;
    bool failed = false;
};

bool readExact(HANDLE handle, void* data, DWORD size, bool& cleanEnd) {
    cleanEnd = false;
    BYTE* bytes = static_cast<BYTE*>(data);
    DWORD total = 0;
    while (total < size) {
        DWORD read = 0;
        if (!ReadFile(handle, bytes + total, size - total, &read, nullptr)) {
            const DWORD error = GetLastError();
            if (error == ERROR_BROKEN_PIPE && total == 0) {
                cleanEnd = true;
            } else {
                logWindowsError("ReadFile from a pipe client", error);
            }
            return false;
        }
        if (read == 0) {
            cleanEnd = total == 0;
            if (!cleanEnd) {
                logError("pipe message was truncated");
            }
            return false;
        }
        total += read;
    }
    return true;
}

BOOL CALLBACK enumWindowsCallback(HWND window, LPARAM data) {
    auto* result = reinterpret_cast<EnumWindowsData*>(data);
    if (!IsWindowVisible(window)) {
        return TRUE;
    }
    SetLastError(ERROR_SUCCESS);
    const LONG_PTR exStyle = GetWindowLongPtrW(window, GWL_EXSTYLE);
    if (exStyle == 0 && GetLastError() != ERROR_SUCCESS) {
        logWindowsError("GetWindowLongPtrW for a window", GetLastError());
        return TRUE;
    }
    if ((exStyle & WS_EX_TOOLWINDOW) && window != result->foreground) {
        return TRUE;
    }
    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(window, DWMWA_CLOAKED, &cloaked,
                                        sizeof(cloaked))) &&
        cloaked != 0) {
        return TRUE;
    }

    RECT rect{};
    if (IsIconic(window)) {
        WINDOWPLACEMENT placement{};
        placement.length = sizeof(placement);
        if (!GetWindowPlacement(window, &placement)) {
            return TRUE;
        }
        rect = placement.rcNormalPosition;
    } else if (!GetWindowRect(window, &rect)) {
        return TRUE;
    }
    if (rect.right - rect.left < 40 || rect.bottom - rect.top < 40) {
        return TRUE;
    }

    DWORD processId = 0;
    GetWindowThreadProcessId(window, &processId);
    if (processId == 0) {
        return TRUE;
    }
    try {
        result->windows.push_back(
            {processId,
             {rect.left, rect.top, rect.right, rect.bottom},
             window == result->foreground});
    } catch (const std::exception& error) {
        logError(std::string("failed to record a window: ") + error.what());
        result->failed = true;
        return FALSE;
    } catch (...) {
        logError("failed to record a window with an unknown exception");
        result->failed = true;
        return FALSE;
    }
    return TRUE;
}

class App {
public:
    explicit App(HINSTANCE instance) : instance_(instance) {}

    int run(bool showSettingsInitially) {
        const HRESULT comResult =
            CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        if (FAILED(comResult)) {
            logHResult("CoInitializeEx", comResult);
            MessageBoxW(nullptr,
                        L"Windowsの音声機能を初期化できませんでした。"
                        L"ログを確認してください。",
                        L"display-audio-router", MB_OK | MB_ICONERROR);
            return 1;
        }

        if (logFilePath().empty() || !ensureDirectory(logDirectory())) {
            startupWarning_ =
                L"ログを保存できません。エラー時の記録が残らない場合があります。";
            showSettingsInitially = true;
        }

        const SettingsLoadResult loadResult = loadSettings(settings_);
        if (loadResult == SettingsLoadResult::Missing) {
            showSettingsInitially = true;
            if (!saveSettings(settings_)) {
                startupWarning_ =
                    L"初期設定を保存できませんでした。ログを確認してください。";
            } else if (!installIntegration(settings_.autostart)) {
                startupWarning_ =
                    L"Edge連携を登録できませんでした。ログを確認してください。";
            }
        } else if (loadResult == SettingsLoadResult::Error) {
            // Do not overwrite a settings file that could not be read or
            // parsed. Defaults are used in memory for this run only.
            showSettingsInitially = true;
            startupWarning_ =
                L"設定ファイルを読み取れないため、初期値で起動しました。"
                L"元のファイルは変更していません。ログを確認してください。";
        }

        taskbarCreatedMessage_ = RegisterWindowMessageW(L"TaskbarCreated");
        if (taskbarCreatedMessage_ == 0) {
            logWindowsError("RegisterWindowMessageW(TaskbarCreated)",
                            GetLastError());
        }

        if (!createWindow()) {
            CoUninitialize();
            MessageBoxW(nullptr,
                        L"メイン画面を作成できませんでした。"
                        L"ログを確認してください。",
                        L"display-audio-router", MB_OK | MB_ICONERROR);
            return 1;
        }
        if (!addTrayIcon()) {
            startupWarning_ =
                L"タスクトレイアイコンを追加できませんでした。"
                L"メイン画面を表示します。";
            showSettingsInitially = true;
        }
        if (!startPipeServer()) {
            startupWarning_ =
                L"Edge連携用の通信を開始できませんでした。"
                L"ログを確認してください。";
            showSettingsInitially = true;
        }
        installHooks();
        if (!startAudioNotifications(window_, WM_APP_AUDIO_CHANGED,
                                     WM_APP_VOLUME_CHANGED)) {
            logWarning("audio change notifications could not be started; "
                       "automatic switching may be delayed");
            if (startupWarning_.empty()) {
                startupWarning_ =
                    L"音声変更の通知を開始できませんでした。"
                    L"自動切り替えが遅れる場合があります。";
            }
        }
        refreshSettingsControls();
        refreshVolumeControls();
        evaluate();
        if (!startupWarning_.empty()) {
            setStatus(startupWarning_);
        }

        if (showSettingsInitially) {
            showSettings();
            if (!startupWarning_.empty()) {
                setStatus(startupWarning_);
            }
        }

        MSG message{};
        int exitCode = 0;
        for (;;) {
            const BOOL result = GetMessageW(&message, nullptr, 0, 0);
            if (result == 0) {
                exitCode = static_cast<int>(message.wParam);
                break;
            }
            if (result == -1) {
                logWindowsError("GetMessageW", GetLastError());
                exitCode = 1;
                break;
            }
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }

        stopAudioNotifications();
        removeHooks();
        removeTrayIcon();
        if (font_) {
            DeleteObject(font_);
            font_ = nullptr;
        }
        CoUninitialize();
        logInfo("resident app exiting with code " + std::to_string(exitCode));
        return exitCode;
    }

private:
    HINSTANCE instance_;
    HWND window_ = nullptr;
    HFONT font_ = nullptr;
    Settings settings_;
    std::vector<DisplayInfo> displays_;
    std::vector<AudioDeviceInfo> devices_;
    std::vector<AudioDeviceInfo> selectableDevices_;
    std::vector<HWND> displayLabels_;
    std::vector<HWND> displayCombos_;
    std::vector<std::vector<std::wstring>> comboDeviceIds_;
    std::vector<AudibleWindow> edgeWindows_;
    bool edgeConnected_ = false;
    std::wstring statusText_ = L"待機中です。";
    int pendingDisplay_ = -1;
    std::wstring pendingDeviceId_;
    ULONGLONG pendingSince_ = 0;
    HWINEVENTHOOK foregroundHook_ = nullptr;
    HWINEVENTHOOK locationHook_ = nullptr;
    bool refreshingVolume_ = false;
    bool trayIconAdded_ = false;
    UINT taskbarCreatedMessage_ = 0;
    std::wstring startupWarning_;
    std::wstring fxSoundOutputDeviceId_;
    std::wstring messageText_ = L"";
    bool settingsDirty_ = false;
    bool closeWithoutSaving_ = false;

    static LRESULT CALLBACK windowProc(HWND window, UINT message,
                                       WPARAM wParam, LPARAM lParam) {
        App* app = reinterpret_cast<App*>(
            GetWindowLongPtrW(window, GWLP_USERDATA));
        if (message == WM_NCCREATE) {
            auto* create = reinterpret_cast<CREATESTRUCTW*>(lParam);
            app = static_cast<App*>(create->lpCreateParams);
            SetLastError(ERROR_SUCCESS);
            const LONG_PTR previous = SetWindowLongPtrW(
                window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
            if (previous == 0 && GetLastError() != ERROR_SUCCESS) {
                logWindowsError("SetWindowLongPtrW for settings window",
                                GetLastError());
                return FALSE;
            }
            app->window_ = window;
        }
        if (app) {
            try {
                return app->handleMessage(message, wParam, lParam);
            } catch (const std::exception& error) {
                logError(std::string("settings window message failed: ") +
                         error.what());
                return 0;
            } catch (...) {
                logError("settings window message failed with an unknown "
                         "exception");
                return 0;
            }
        }
        return DefWindowProcW(window, message, wParam, lParam);
    }

    static void CALLBACK winEventProc(HWINEVENTHOOK, DWORD event, HWND window,
                                      LONG objectId, LONG, DWORD, DWORD) {
        if (objectId != OBJID_WINDOW || !window) {
            return;
        }
        if (event == EVENT_OBJECT_LOCATIONCHANGE &&
            window != GetForegroundWindow()) {
            return;
        }
        HWND appWindow = FindWindowW(kWindowClass, nullptr);
        if (appWindow && !PostMessageW(appWindow, WM_APP_EVALUATE, 0, 0)) {
            logWindowsError("PostMessageW for a window change",
                            GetLastError());
        }
    }

    bool createWindow() {
        INITCOMMONCONTROLSEX controls{};
        controls.dwSize = sizeof(controls);
        controls.dwICC = ICC_BAR_CLASSES;
        if (!InitCommonControlsEx(&controls)) {
            logWindowsError("InitCommonControlsEx", GetLastError());
            return false;
        }

        WNDCLASSEXW windowClass{};
        windowClass.cbSize = sizeof(windowClass);
        windowClass.lpfnWndProc = windowProc;
        windowClass.hInstance = instance_;
        windowClass.hIcon = LoadIconW(instance_,
                                      MAKEINTRESOURCEW(IDI_APPICON));
        if (!windowClass.hIcon) {
            logWindowsError("LoadIconW", GetLastError());
            windowClass.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
        }
        windowClass.hIconSm = windowClass.hIcon;
        windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        if (!windowClass.hCursor) {
            logWindowsError("LoadCursorW", GetLastError());
        }
        windowClass.hbrBackground =
            reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
        windowClass.lpszClassName = kWindowClass;
        if (!RegisterClassExW(&windowClass)) {
            const DWORD error = GetLastError();
            if (error != ERROR_CLASS_ALREADY_EXISTS) {
                logWindowsError("RegisterClassExW", error);
                return false;
            }
        }

        window_ = CreateWindowExW(
            0, kWindowClass, L"display-audio-router",
            WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
            CW_USEDEFAULT, CW_USEDEFAULT, 720, 622, nullptr, nullptr,
            instance_, this);
        if (!window_) {
            logWindowsError("CreateWindowExW for settings", GetLastError());
            return false;
        }

        font_ = CreateFontW(-16, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                            CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                            DEFAULT_PITCH | FF_DONTCARE, L"Yu Gothic UI");
        if (!font_) {
            logWindowsError("CreateFontW", GetLastError());
        }
        if (!createControls()) {
            if (!DestroyWindow(window_)) {
                logWindowsError("DestroyWindow after control creation failure",
                                GetLastError());
            }
            window_ = nullptr;
            return false;
        }
        return true;
    }

    HWND createControl(const wchar_t* className, const wchar_t* text,
                       DWORD style, int x, int y, int width, int height,
                       int id) {
        HWND control = CreateWindowExW(
            0, className, text, WS_CHILD | WS_VISIBLE | style, x, y, width,
            height, window_,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), instance_,
            nullptr);
        if (!control) {
            logWindowsError("CreateWindowExW for a settings control",
                            GetLastError());
            return nullptr;
        }
        if (font_) {
            SendMessageW(control, WM_SETFONT,
                         reinterpret_cast<WPARAM>(font_), TRUE);
        }
        return control;
    }

    bool createControls() {
        bool ok = true;
        ok = createControl(L"STATIC", L"", SS_LEFT, 24, 18, 640, 44,
                           IDC_STATUS) && ok;

        ok = createControl(L"BUTTON", L"自動切り替え", BS_AUTOCHECKBOX, 24,
                           400, 180, 28, IDC_AUTO_SWITCH) && ok;
        ok = createControl(L"BUTTON", L"Windows起動時に自動起動",
                           BS_AUTOCHECKBOX, 220, 400, 260, 28,
                           IDC_AUTOSTART) && ok;

        ok = createControl(L"STATIC", L"現在の再生デバイス", SS_LEFT, 24,
                           300, 180, 24, -1) && ok;
        ok = createControl(L"STATIC", L"", SS_LEFT, 210, 300, 430, 24,
                           IDC_CURRENT_DEVICE) && ok;
        ok = createControl(L"STATIC", L"音量", SS_LEFT, 24, 336, 60, 24,
                           -1) && ok;
        HWND volume = createControl(
            TRACKBAR_CLASSW, L"", TBS_HORZ | TBS_AUTOTICKS, 90, 330, 470, 36,
            IDC_VOLUME);
        ok = volume && ok;
        if (volume) {
            SendMessageW(volume, TBM_SETRANGE, TRUE, MAKELPARAM(0, 100));
            SendMessageW(volume, TBM_SETTICFREQ, 10, 0);
        }
        ok = createControl(L"STATIC", L"", SS_LEFT, 575, 336, 70, 24,
                           IDC_VOLUME_LABEL) && ok;
        ok = createControl(L"BUTTON", L"ミュート", BS_AUTOCHECKBOX, 24, 368,
                           120, 28, IDC_MUTE) && ok;

        ok = createControl(L"STATIC", L"", SS_LEFT, 24, 492, 640, 28,
                           IDC_MESSAGE) && ok;
        HWND refreshButton = createControl(
            L"BUTTON", L"デバイス一覧を更新", BS_PUSHBUTTON, 24, 528, 190,
            36, IDC_REFRESH);
        HWND installButton = createControl(
            L"BUTTON", L"Edge連携を再登録", BS_PUSHBUTTON, 226, 528, 190,
            36, IDC_INSTALL);
        HWND saveButton = createControl(L"BUTTON", L"設定を保存",
                                        BS_DEFPUSHBUTTON, 428, 528, 150, 36,
                                        IDC_SAVE);
        HWND closeButton = createControl(L"BUTTON", L"閉じる",
                                         BS_PUSHBUTTON, 590, 528, 110, 36,
                                         IDC_CLOSE);
        ok = refreshButton && installButton && saveButton && closeButton && ok;
        updateStatus();
        updateMessageLabel();
        updateSaveButton();
        return ok;
    }

    void updateStatus() {
        HWND status = GetDlgItem(window_, IDC_STATUS);
        if (status) {
            const std::wstring text =
                std::wstring(L"Edge拡張機能: ") +
                (edgeConnected_ ? L"接続中" : L"未接続") + L"\n" +
                statusText_;
            SetWindowTextW(status, text.c_str());
        }
    }

    void setStatus(const std::wstring& text) {
        statusText_ = text;
        updateStatus();
    }

    void updateMessageLabel() {
        HWND label = GetDlgItem(window_, IDC_MESSAGE);
        if (label) {
            SetWindowTextW(label, messageText_.c_str());
        }
    }

    void setMessage(const std::wstring& text) {
        SYSTEMTIME now{};
        GetLocalTime(&now);
        wchar_t time[16]{};
        swprintf_s(time, L"[%02d:%02d:%02d] ", now.wHour, now.wMinute,
                   now.wSecond);
        messageText_ = time + text;
        updateMessageLabel();
    }

    void updateSaveButton() {
        HWND button = GetDlgItem(window_, IDC_SAVE);
        if (button) {
            EnableWindow(button, settingsDirty_ ? TRUE : FALSE);
        }
    }

    void markSettingsDirty() {
        settingsDirty_ = true;
        closeWithoutSaving_ = false;
        updateSaveButton();
        setMessage(L"未保存の変更があります。「設定を保存」を押してください。");
    }

    bool refreshSettingsControls(bool preserveUnsaved = false) {
        std::map<std::wstring, std::wstring> unsavedDevices;
        bool unsavedAutoSwitch = settings_.autoSwitch;
        bool unsavedAutostart = settings_.autostart;
        if (preserveUnsaved) {
            const size_t rows = std::min(
                {displayCombos_.size(), displays_.size(),
                 comboDeviceIds_.size()});
            for (size_t i = 0; i < rows; ++i) {
                const LRESULT selected =
                    displayCombos_[i]
                        ? SendMessageW(displayCombos_[i], CB_GETCURSEL, 0, 0)
                        : CB_ERR;
                if (selected >= 0 &&
                    selected <
                        static_cast<LRESULT>(comboDeviceIds_[i].size())) {
                    unsavedDevices[displays_[i].key] =
                        comboDeviceIds_[i][static_cast<size_t>(selected)];
                }
            }
            unsavedAutoSwitch =
                IsDlgButtonChecked(window_, IDC_AUTO_SWITCH) == BST_CHECKED;
            unsavedAutostart =
                IsDlgButtonChecked(window_, IDC_AUTOSTART) == BST_CHECKED;
        }
        std::vector<DisplayInfo> displays;
        std::vector<AudioDeviceInfo> devices;
        if (!enumerateDisplays(displays)) {
            setStatus(L"ディスプレイを取得できませんでした。ログを確認してください。");
            return false;
        }
        if (!enumeratePlaybackDevices(devices)) {
            setStatus(L"再生デバイスを取得できませんでした。ログを確認してください。");
            return false;
        }
        std::vector<AudioDeviceInfo> selectableDevices;
        if (!enumeratePlaybackDevices(selectableDevices, true)) {
            logWarning("could not enumerate inactive playback devices; "
                       "showing active devices only");
            selectableDevices = devices;
        }
        displays_ = displays;
        devices_ = devices;
        selectableDevices_ = selectableDevices;

        for (HWND label : displayLabels_) {
            if (label && !DestroyWindow(label)) {
                logWindowsError("DestroyWindow for an old display label",
                                GetLastError());
            }
        }
        for (HWND combo : displayCombos_) {
            if (combo && !DestroyWindow(combo)) {
                logWindowsError("DestroyWindow for an old display combo box",
                                GetLastError());
            }
        }
        displayLabels_.clear();
        displayCombos_.clear();
        comboDeviceIds_.clear();

        bool ok = true;
        const size_t rows = std::min<size_t>(displays_.size(), 4);
        if (displays_.size() > rows) {
            logWarning("more than four displays were found; only the first "
                       "four can be configured in this settings window");
            setStatus(L"5台目以降のディスプレイはこの画面では設定できません。");
        }
        for (size_t i = 0; i < rows; ++i) {
            const int y = 74 + static_cast<int>(i) * 48;
            const auto& display = displays_[i];
            std::wstring label = display.name + L"（" +
                                 std::to_wstring(display.bounds.width()) +
                                 L"×" +
                                 std::to_wstring(display.bounds.height()) +
                                 L"）";
            if (display.primary) {
                label += L" メイン";
            }
            HWND labelWindow = createControl(
                L"STATIC", label.c_str(), SS_LEFT, 24, y + 5, 300, 28, -1);
            ok = labelWindow && ok;
            displayLabels_.push_back(labelWindow);

            HWND combo = createControl(
                L"COMBOBOX", L"",
                CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 334, y, 330, 240,
                IDC_DISPLAY_COMBO_BASE + static_cast<int>(i));
            ok = combo && ok;
            displayCombos_.push_back(combo);
            if (!combo) {
                comboDeviceIds_.push_back({});
                continue;
            }
            std::vector<std::wstring> comboDeviceIds;
            comboDeviceIds.push_back(L"");
            if (SendMessageW(combo, CB_ADDSTRING, 0,
                             reinterpret_cast<LPARAM>(L"切り替えない")) ==
                CB_ERR) {
                logError("failed to add an item to a display combo box");
                ok = false;
            }
            int selected = 0;
            const auto unsaved = unsavedDevices.find(display.key);
            const auto mapped = settings_.displayDevices.find(display.key);
            const bool hasDesired =
                unsaved != unsavedDevices.end() ||
                mapped != settings_.displayDevices.end();
            const std::wstring desiredDeviceId =
                unsaved != unsavedDevices.end()
                    ? unsaved->second
                    : (mapped != settings_.displayDevices.end()
                           ? mapped->second
                           : L"");
            for (const auto& device : selectableDevices_) {
                std::wstring label = device.name;
                if (!device.active) {
                    label += L"（未接続）";
                }
                if (SendMessageW(combo, CB_ADDSTRING, 0,
                                 reinterpret_cast<LPARAM>(label.c_str())) ==
                    CB_ERR) {
                    logError("failed to add a playback device to a combo box");
                    ok = false;
                }
                comboDeviceIds.push_back(device.id);
                if (hasDesired && desiredDeviceId == device.id) {
                    selected = static_cast<int>(comboDeviceIds.size()) - 1;
                }
            }
            if (hasDesired && !desiredDeviceId.empty() && selected == 0) {
                // Keep an unavailable configured device selectable so that
                // saving unrelated settings does not erase its mapping.
                // This covers Bluetooth devices that Windows does not
                // enumerate at all while they are disconnected.
                if (SendMessageW(
                        combo, CB_ADDSTRING, 0,
                        reinterpret_cast<LPARAM>(
                            L"設定済みデバイス（未接続）")) == CB_ERR) {
                    logError("failed to add an unavailable configured "
                             "playback device to a combo box");
                    ok = false;
                }
                comboDeviceIds.push_back(desiredDeviceId);
                selected = static_cast<int>(comboDeviceIds.size()) - 1;
                logWarning("a configured playback device is not currently "
                           "available");
            }
            comboDeviceIds_.push_back(comboDeviceIds);
            if (SendMessageW(combo, CB_SETCURSEL, selected, 0) == CB_ERR) {
                logError("failed to select a playback device in a combo box");
                ok = false;
            }
        }

        CheckDlgButton(window_, IDC_AUTO_SWITCH,
                       (preserveUnsaved ? unsavedAutoSwitch
                                        : settings_.autoSwitch)
                           ? BST_CHECKED
                           : BST_UNCHECKED);
        CheckDlgButton(window_, IDC_AUTOSTART,
                       (preserveUnsaved ? unsavedAutostart
                                        : settings_.autostart)
                           ? BST_CHECKED
                           : BST_UNCHECKED);
        if (!preserveUnsaved) {
            settingsDirty_ = false;
            closeWithoutSaving_ = false;
        }
        updateSaveButton();
        return ok;
    }

    bool refreshVolumeControls() {
        float volume = 0.0f;
        bool muted = false;
        std::wstring name;
        if (!getDefaultVolume(volume, muted, name)) {
            SetDlgItemTextW(window_, IDC_CURRENT_DEVICE,
                            L"取得できませんでした");
            SetDlgItemTextW(window_, IDC_VOLUME_LABEL, L"");
            return false;
        }
        refreshingVolume_ = true;
        SetDlgItemTextW(window_, IDC_CURRENT_DEVICE, name.c_str());
        const int percent =
            static_cast<int>(std::lround(volume * 100.0f));
        SendDlgItemMessageW(window_, IDC_VOLUME, TBM_SETPOS, TRUE, percent);
        const std::wstring label = std::to_wstring(percent) + L"%";
        SetDlgItemTextW(window_, IDC_VOLUME_LABEL, label.c_str());
        CheckDlgButton(window_, IDC_MUTE,
                       muted ? BST_CHECKED : BST_UNCHECKED);
        refreshingVolume_ = false;
        return true;
    }

    void saveFromControls() {
        Settings candidate = settings_;
        candidate.autoSwitch =
            IsDlgButtonChecked(window_, IDC_AUTO_SWITCH) == BST_CHECKED;
        candidate.autostart =
            IsDlgButtonChecked(window_, IDC_AUTOSTART) == BST_CHECKED;

        const size_t rows = std::min(
            {displayCombos_.size(), displays_.size(), comboDeviceIds_.size()});
        for (size_t i = 0; i < rows; ++i) {
            if (!displayCombos_[i]) {
                setMessage(L"画面の一部を作成できていないため、"
                           L"保存できません。ログを確認してください。");
                return;
            }
            const LRESULT selected =
                SendMessageW(displayCombos_[i], CB_GETCURSEL, 0, 0);
            if (selected == CB_ERR) {
                logError("a display combo box has no valid selection");
                setMessage(L"再生デバイスの選択を読み取れませんでした。");
                return;
            }
            if (selected >= 0 &&
                selected <
                    static_cast<LRESULT>(comboDeviceIds_[i].size())) {
                const std::wstring& deviceId =
                    comboDeviceIds_[i][static_cast<size_t>(selected)];
                if (deviceId.empty()) {
                    candidate.displayDevices.erase(displays_[i].key);
                } else {
                    candidate.displayDevices[displays_[i].key] = deviceId;
                }
            } else {
                logError("a display combo box selection is out of range");
                setMessage(L"再生デバイスの選択が不正です。");
                return;
            }
        }

        if (!saveSettings(candidate)) {
            setMessage(L"設定を保存できませんでした。"
                       L"ログを確認してください。");
            return;
        }
        settings_ = candidate;
        if (!installIntegration(settings_.autostart)) {
            settingsDirty_ = false;
            closeWithoutSaving_ = false;
            updateSaveButton();
            setMessage(L"設定は保存しましたが、Edge連携または自動起動の"
                       L"登録を更新できませんでした。ログを確認してください。");
            return;
        }
        settingsDirty_ = false;
        closeWithoutSaving_ = false;
        updateSaveButton();
        setMessage(L"設定を保存しました。");
        evaluate();
    }

    void showSettings() {
        refreshSettingsControls();
        refreshVolumeControls();
        ShowWindow(window_, SW_SHOW);
        if (!SetForegroundWindow(window_)) {
            logWarning("could not bring the settings window to the foreground");
        }
    }

    bool addTrayIcon() {
        NOTIFYICONDATAW data{};
        data.cbSize = sizeof(data);
        data.hWnd = window_;
        data.uID = 1;
        data.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
        data.uCallbackMessage = WM_TRAYICON;
        data.hIcon = LoadIconW(instance_, MAKEINTRESOURCEW(IDI_APPICON));
        if (!data.hIcon) {
            logWindowsError("LoadIconW for tray icon", GetLastError());
            data.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
        }
        wcscpy_s(data.szTip, L"display-audio-router");
        trayIconAdded_ = Shell_NotifyIconW(NIM_ADD, &data) != FALSE;
        if (!trayIconAdded_) {
            logWindowsError("Shell_NotifyIconW(NIM_ADD)", GetLastError());
        }
        return trayIconAdded_;
    }

    void removeTrayIcon() {
        if (!trayIconAdded_) {
            return;
        }
        NOTIFYICONDATAW data{};
        data.cbSize = sizeof(data);
        data.hWnd = window_;
        data.uID = 1;
        if (!Shell_NotifyIconW(NIM_DELETE, &data)) {
            logWindowsError("Shell_NotifyIconW(NIM_DELETE)", GetLastError());
        }
        trayIconAdded_ = false;
    }

    void openLogFolder() {
        const std::wstring directory = logDirectory();
        if (directory.empty() || !ensureDirectory(directory)) {
            MessageBoxW(window_, L"ログフォルダーを開けませんでした。",
                        L"display-audio-router", MB_OK | MB_ICONERROR);
            return;
        }
        const HINSTANCE result = ShellExecuteW(
            window_, L"open", directory.c_str(), nullptr, nullptr,
            SW_SHOWNORMAL);
        if (reinterpret_cast<INT_PTR>(result) <= 32) {
            logError("ShellExecuteW could not open the log folder; result " +
                     std::to_string(
                         static_cast<long long>(
                             reinterpret_cast<INT_PTR>(result))));
            MessageBoxW(window_, L"ログフォルダーを開けませんでした。",
                        L"display-audio-router", MB_OK | MB_ICONERROR);
        }
    }

    void showTrayMenu() {
        POINT point{};
        if (!GetCursorPos(&point)) {
            logWindowsError("GetCursorPos for tray menu", GetLastError());
            return;
        }
        HMENU menu = CreatePopupMenu();
        if (!menu) {
            logWindowsError("CreatePopupMenu", GetLastError());
            return;
        }
        bool ok = true;
        ok = AppendMenuW(menu, MF_STRING, IDM_SETTINGS, L"メイン画面を開く") && ok;
        ok = AppendMenuW(
                 menu,
                 MF_STRING | (settings_.autoSwitch ? MF_CHECKED : 0),
                 IDM_AUTO_SWITCH, L"自動切り替え") && ok;
        ok = AppendMenuW(menu, MF_SEPARATOR, 0, nullptr) && ok;
        ok = AppendMenuW(menu, MF_STRING, IDM_VOLUME_UP, L"音量を上げる") && ok;
        ok = AppendMenuW(menu, MF_STRING, IDM_VOLUME_DOWN, L"音量を下げる") && ok;
        ok = AppendMenuW(menu, MF_STRING, IDM_MUTE, L"ミュート切り替え") && ok;
        ok = AppendMenuW(menu, MF_SEPARATOR, 0, nullptr) && ok;
        ok = AppendMenuW(menu, MF_STRING, IDM_OPEN_LOG_FOLDER,
                         L"ログフォルダーを開く") && ok;
        ok = AppendMenuW(menu, MF_STRING, IDM_EXIT, L"終了") && ok;
        if (!ok) {
            logWindowsError("AppendMenuW for tray menu", GetLastError());
        }

        SetForegroundWindow(window_);
        if (!TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, point.x,
                            point.y, 0, window_, nullptr)) {
            logWindowsError("TrackPopupMenu for tray menu", GetLastError());
        }
        if (!DestroyMenu(menu)) {
            logWindowsError("DestroyMenu for tray menu", GetLastError());
        }
    }

    bool startPipeServer() {
        HWND window = window_;
        // The Edge native host keeps one connection open for as long as
        // Edge runs, so each connection needs its own thread. Otherwise
        // a second launch asking to show the settings could never get
        // through while Edge is connected.
        auto edgeConnections = std::make_shared<std::atomic<int>>(0);
        try {
            std::thread([window, edgeConnections]() {
                DWORD retryDelayMs = 1000;
                for (;;) {
                    HANDLE pipe = CreateNamedPipeW(
                        kPipeName, PIPE_ACCESS_INBOUND,
                        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
                        PIPE_UNLIMITED_INSTANCES, 65536, 65536, 0, nullptr);
                    if (pipe == INVALID_HANDLE_VALUE) {
                        logWindowsError("CreateNamedPipeW", GetLastError());
                        Sleep(retryDelayMs);
                        retryDelayMs = std::min<DWORD>(retryDelayMs * 2, 30000);
                        continue;
                    }
                    retryDelayMs = 1000;
                    const BOOL connected =
                        ConnectNamedPipe(pipe, nullptr) ||
                        GetLastError() == ERROR_PIPE_CONNECTED;
                    if (!connected) {
                        logWindowsError("ConnectNamedPipe", GetLastError());
                        if (!CloseHandle(pipe)) {
                            logWindowsError("CloseHandle for unconnected pipe",
                                            GetLastError());
                        }
                        Sleep(200);
                        continue;
                    }
                    try {
                        std::thread([window, edgeConnections, pipe]() {
                            bool countedAsEdge = false;
                            try {
                                for (;;) {
                                    uint32_t length = 0;
                                    bool cleanEnd = false;
                                    if (!readExact(pipe, &length,
                                                   sizeof(length), cleanEnd)) {
                                        break;
                                    }
                                    if (length == 0 ||
                                        length > 1024 * 1024) {
                                        logError(
                                            "pipe message has an invalid "
                                            "length: " +
                                            std::to_string(length));
                                        break;
                                    }
                                    auto json = std::make_unique<std::string>(
                                        length, '\0');
                                    if (!readExact(pipe, json->data(), length,
                                                   cleanEnd)) {
                                        break;
                                    }
                                    if (!countedAsEdge &&
                                        json->find("edge-audible-windows") !=
                                            std::string::npos) {
                                        countedAsEdge = true;
                                        edgeConnections->fetch_add(1);
                                    }
                                    std::string* rawJson = json.release();
                                    if (!PostMessageW(
                                            window, WM_APP_PIPE_MESSAGE, 0,
                                            reinterpret_cast<LPARAM>(
                                                rawJson))) {
                                        logWindowsError(
                                            "PostMessageW for a pipe message",
                                            GetLastError());
                                        delete rawJson;
                                        break;
                                    }
                                }
                            } catch (const std::exception& error) {
                                logError(std::string(
                                             "pipe connection failed: ") +
                                         error.what());
                            } catch (...) {
                                logError("pipe connection failed with an "
                                         "unknown exception");
                            }
                            if (!DisconnectNamedPipe(pipe)) {
                                const DWORD error = GetLastError();
                                if (error != ERROR_PIPE_NOT_CONNECTED) {
                                    logWindowsError("DisconnectNamedPipe",
                                                    error);
                                }
                            }
                            if (!CloseHandle(pipe)) {
                                logWindowsError("CloseHandle for pipe",
                                                GetLastError());
                            }
                            if (countedAsEdge &&
                                edgeConnections->fetch_sub(1) == 1 &&
                                IsWindow(window) &&
                                !PostMessageW(window,
                                              WM_APP_EDGE_DISCONNECTED, 0,
                                              0)) {
                                logWindowsError(
                                    "PostMessageW for Edge disconnect",
                                    GetLastError());
                            }
                        }).detach();
                    } catch (const std::exception& error) {
                        logError(std::string(
                                     "could not start a pipe connection "
                                     "thread: ") +
                                 error.what());
                        if (!DisconnectNamedPipe(pipe)) {
                            logWindowsError(
                                "DisconnectNamedPipe after thread failure",
                                GetLastError());
                        }
                        if (!CloseHandle(pipe)) {
                            logWindowsError(
                                "CloseHandle after pipe thread failure",
                                GetLastError());
                        }
                        Sleep(200);
                    }
                }
            }).detach();
        } catch (const std::exception& error) {
            logError(std::string("could not start the pipe server thread: ") +
                     error.what());
            return false;
        }
        return true;
    }

    void installHooks() {
        foregroundHook_ = SetWinEventHook(
            EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr,
            winEventProc, 0, 0, WINEVENT_OUTOFCONTEXT);
        if (!foregroundHook_) {
            logWindowsError("SetWinEventHook for foreground changes",
                            GetLastError());
        }
        locationHook_ = SetWinEventHook(
            EVENT_OBJECT_LOCATIONCHANGE, EVENT_OBJECT_LOCATIONCHANGE,
            nullptr, winEventProc, 0, 0, WINEVENT_OUTOFCONTEXT);
        if (!locationHook_) {
            logWindowsError("SetWinEventHook for location changes",
                            GetLastError());
        }
        if (!foregroundHook_ || !locationHook_) {
            logWarning("window change hooks are incomplete; automatic "
                       "switching may be delayed");
        }
    }

    void removeHooks() {
        if (foregroundHook_) {
            if (!UnhookWinEvent(foregroundHook_)) {
                logWindowsError("UnhookWinEvent for foreground hook",
                                GetLastError());
            }
            foregroundHook_ = nullptr;
        }
        if (locationHook_) {
            if (!UnhookWinEvent(locationHook_)) {
                logWindowsError("UnhookWinEvent for location hook",
                                GetLastError());
            }
            locationHook_ = nullptr;
        }
    }

    void scheduleEvaluate() {
        if (!SetTimer(window_, TIMER_DEBOUNCE, 200, nullptr)) {
            logWindowsError("SetTimer for delayed evaluation",
                            GetLastError());
            evaluate();
        }
    }

    bool collectAudibleDisplays(const std::vector<DisplayInfo>& displays,
                                std::set<int>& audible) {
        audible.clear();
        for (const auto& edgeWindow : edgeWindows_) {
            const int index = displayIndexForRect(displays, edgeWindow.bounds);
            if (index >= 0) {
                audible.insert(index);
            } else {
                logWarning("an audible Edge window is outside all displays");
            }
        }

        std::set<DWORD> processIds;
        if (!activeNonEdgeAudioProcessIds(processIds)) {
            return false;
        }
        if (processIds.empty()) {
            return true;
        }

        EnumWindowsData data;
        data.foreground = GetForegroundWindow();
        if (!EnumWindows(enumWindowsCallback,
                         reinterpret_cast<LPARAM>(&data)) &&
            !data.failed) {
            logWindowsError("EnumWindows", GetLastError());
            return false;
        }
        if (data.failed) {
            return false;
        }

        std::map<DWORD, std::vector<WindowRecord>> byProcess;
        for (const auto& record : data.windows) {
            if (processIds.count(record.processId)) {
                byProcess[record.processId].push_back(record);
            }
        }

        for (DWORD processId : processIds) {
            const auto found = byProcess.find(processId);
            if (found == byProcess.end()) {
                logWarning("an active non-Edge audio process has no visible "
                           "window; not switching based on incomplete data");
                return false;
            }
            std::set<int> processDisplays;
            int foregroundDisplay = -1;
            for (const auto& record : found->second) {
                const int index = displayIndexForRect(displays, record.bounds);
                if (index >= 0) {
                    processDisplays.insert(index);
                    if (record.foreground) {
                        foregroundDisplay = index;
                    }
                }
            }
            if (processDisplays.empty()) {
                logWarning("an active non-Edge audio window is outside all "
                           "displays; not switching");
                return false;
            }
            if (processDisplays.size() == 1) {
                audible.insert(*processDisplays.begin());
            } else if (foregroundDisplay >= 0) {
                audible.insert(foregroundDisplay);
            } else {
                audible.insert(processDisplays.begin(),
                               processDisplays.end());
            }
        }
        return true;
    }

    void clearPendingSwitch() {
        pendingDisplay_ = -1;
        pendingDeviceId_.clear();
        pendingSince_ = 0;
        KillTimer(window_, TIMER_EVALUATE);
    }


    static bool isFxSoundDeviceName(const std::wstring& name) {
        return toLower(name).find(L"fxsound") != std::wstring::npos;
    }

    static std::wstring quoteCommandArgument(const std::wstring& value) {
        std::wstring result = L"\"";
        size_t backslashes = 0;
        for (wchar_t ch : value) {
            if (ch == L'\\') {
                ++backslashes;
            } else if (ch == L'"') {
                result.append(backslashes * 2 + 1, L'\\');
                result += L'"';
                backslashes = 0;
            } else {
                result.append(backslashes, L'\\');
                backslashes = 0;
                result += ch;
            }
        }
        result.append(backslashes * 2, L'\\');
        result += L'"';
        return result;
    }

    static bool fileExists(const std::wstring& path) {
        const DWORD attributes = GetFileAttributesW(path.c_str());
        return attributes != INVALID_FILE_ATTRIBUTES &&
               (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
    }

    static std::wstring findFxSoundExecutable() {
        // Prefer the running instance's path.
        HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snapshot != INVALID_HANDLE_VALUE) {
            PROCESSENTRY32W entry{};
            entry.dwSize = sizeof(entry);
            if (Process32FirstW(snapshot, &entry)) {
                do {
                    if (toLower(entry.szExeFile) == L"fxsound.exe") {
                        HANDLE process = OpenProcess(
                            PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
                            entry.th32ProcessID);
                        if (process) {
                            wchar_t path[MAX_PATH * 4] = {};
                            DWORD size = static_cast<DWORD>(
                                sizeof(path) / sizeof(path[0]));
                            const bool ok = QueryFullProcessImageNameW(
                                                process, 0, path, &size) &&
                                            size > 0;
                            CloseHandle(process);
                            if (ok) {
                                CloseHandle(snapshot);
                                return std::wstring(path, size);
                            }
                        }
                    }
                } while (Process32NextW(snapshot, &entry));
            }
            CloseHandle(snapshot);
        }

        // App Paths registration.
        for (HKEY rootKey : {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE}) {
            HKEY key = nullptr;
            if (RegOpenKeyExW(
                    rootKey,
                    L"Software\\Microsoft\\Windows\\CurrentVersion\\App "
                    L"Paths\\FxSound.exe",
                    0, KEY_QUERY_VALUE, &key) == ERROR_SUCCESS) {
                wchar_t path[MAX_PATH * 4] = {};
                DWORD size = sizeof(path);
                DWORD type = 0;
                const LSTATUS result = RegQueryValueExW(
                    key, nullptr, nullptr, &type,
                    reinterpret_cast<BYTE*>(path), &size);
                RegCloseKey(key);
                if (result == ERROR_SUCCESS &&
                    (type == REG_SZ || type == REG_EXPAND_SZ) && path[0]) {
                    wchar_t expanded[MAX_PATH * 4] = {};
                    const DWORD length = ExpandEnvironmentStringsW(
                        path, expanded,
                        static_cast<DWORD>(sizeof(expanded) /
                                           sizeof(expanded[0])));
                    if (length > 0 &&
                        length <= sizeof(expanded) / sizeof(expanded[0]) &&
                        fileExists(expanded)) {
                        return expanded;
                    }
                    if (fileExists(path)) {
                        return path;
                    }
                }
            }
        }

        for (const wchar_t* variable :
             {L"ProgramFiles", L"ProgramFiles(x86)"}) {
            wchar_t directory[MAX_PATH * 4] = {};
            const DWORD length = GetEnvironmentVariableW(
                variable, directory,
                static_cast<DWORD>(sizeof(directory) / sizeof(directory[0])));
            if (length == 0 ||
                length >= sizeof(directory) / sizeof(directory[0])) {
                continue;
            }
            const std::wstring candidate =
                std::wstring(directory) +
                L"\\FxSound LLC\\FxSound\\FxSound.exe";
            if (fileExists(candidate)) {
                return candidate;
            }
        }
        return L"";
    }

    bool requestFxSoundOutput(const std::wstring& deviceName) {
        const std::wstring executable = findFxSoundExecutable();
        if (executable.empty()) {
            logError("could not find FxSound.exe");
            return false;
        }
        std::wstring command = quoteCommandArgument(executable) +
                               L" --output=" +
                               quoteCommandArgument(deviceName) +
                               L" --run_minimized";
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        PROCESS_INFORMATION process{};
        if (!CreateProcessW(executable.c_str(), command.data(), nullptr,
                            nullptr, FALSE, 0, nullptr, nullptr, &startup,
                            &process)) {
            logWindowsError("CreateProcessW for FxSound output switch",
                            GetLastError());
            return false;
        }
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
        logInfo("requested FxSound output switch");
        return true;
    }

    void evaluate() {
        if (!settings_.autoSwitch) {
            clearPendingSwitch();
            setStatus(L"自動切り替えはオフです。");
            return;
        }

        std::vector<DisplayInfo> displays;
        if (!enumerateDisplays(displays)) {
            clearPendingSwitch();
            setStatus(L"ディスプレイを取得できないため、切り替えません。");
            return;
        }
        std::set<int> audible;
        if (!collectAudibleDisplays(displays, audible)) {
            clearPendingSwitch();
            setStatus(L"再生状態を取得できないため、切り替えません。");
            return;
        }
        const int displayIndex = singleAudibleDisplay(audible);
        if (displayIndex < 0 ||
            displayIndex >= static_cast<int>(displays.size())) {
            clearPendingSwitch();
            if (audible.empty()) {
                setStatus(L"再生中のウィンドウはありません。");
            } else {
                setStatus(L"両方のディスプレイで再生中のため、切り替えません。");
            }
            return;
        }

        const DisplayInfo& display =
            displays[static_cast<size_t>(displayIndex)];
        const auto mapped = settings_.displayDevices.find(display.key);
        if (mapped == settings_.displayDevices.end()) {
            clearPendingSwitch();
            setStatus(display.name +
                      L"に再生デバイスが設定されていません。");
            return;
        }

        const std::wstring targetDeviceId = mapped->second;
        std::wstring currentDeviceId;
        std::wstring currentDeviceName;
        if (!defaultPlaybackDeviceInfo(currentDeviceId, currentDeviceName)) {
            clearPendingSwitch();
            setStatus(L"現在の再生デバイスを取得できないため、切り替えません。");
            return;
        }
        const bool fxSoundIsDefault = isFxSoundDeviceName(currentDeviceName);
        if (!fxSoundIsDefault) {
            fxSoundOutputDeviceId_.clear();
        }
        std::wstring targetDeviceName;
        if (currentDeviceId != targetDeviceId) {
            std::vector<AudioDeviceInfo> devices;
            if (!enumeratePlaybackDevices(devices)) {
                clearPendingSwitch();
                setStatus(L"再生デバイスを取得できないため、切り替えません。");
                return;
            }
            for (const auto& device : devices) {
                if (device.id == targetDeviceId) {
                    targetDeviceName = device.name;
                    break;
                }
            }
            if (targetDeviceName.empty()) {
                clearPendingSwitch();
                setStatus(display.name +
                          L"の再生デバイスは未接続です。");
                return;
            }
        }
        if (currentDeviceId == targetDeviceId) {
            clearPendingSwitch();
            setStatus(display.name + L"の再生デバイスを使用中です。");
            return;
        }
        if (fxSoundIsDefault &&
            fxSoundOutputDeviceId_ == targetDeviceId) {
            clearPendingSwitch();
            setStatus(L"FxSoundの出力先は" + display.name +
                      L"の再生デバイスです。");
            return;
        }

        const ULONGLONG now = GetTickCount64();
        if (pendingDisplay_ != displayIndex ||
            pendingDeviceId_ != targetDeviceId) {
            pendingDisplay_ = displayIndex;
            pendingDeviceId_ = targetDeviceId;
            pendingSince_ = now;
            if (!SetTimer(window_, TIMER_EVALUATE, kStablePlaybackMs + 50,
                          nullptr)) {
                logWindowsError("SetTimer for stable playback check",
                                GetLastError());
                clearPendingSwitch();
                setStatus(L"切り替え確認を開始できませんでした。");
                return;
            }
            setStatus(display.name + L"で再生中です。切り替えを確認しています。");
            return;
        }
        if (now - pendingSince_ < kStablePlaybackMs) {
            if (!SetTimer(window_, TIMER_EVALUATE,
                          static_cast<UINT>(kStablePlaybackMs -
                                            (now - pendingSince_) + 50),
                          nullptr)) {
                logWindowsError("SetTimer for stable playback recheck",
                                GetLastError());
                clearPendingSwitch();
                setStatus(L"切り替え確認を続けられませんでした。");
            }
            return;
        }

        clearPendingSwitch();
        if (fxSoundIsDefault) {
            if (targetDeviceName.empty() ||
                isFxSoundDeviceName(targetDeviceName)) {
                setStatus(L"FxSoundの出力先に設定する再生デバイスを"
                          L"特定できませんでした。");
                return;
            }
            logInfo("switching the FxSound output for display " +
                    std::to_string(displayIndex));
            if (requestFxSoundOutput(targetDeviceName)) {
                fxSoundOutputDeviceId_ = targetDeviceId;
                setStatus(L"FxSoundの出力先を" + display.name +
                          L"の再生デバイスへ切り替えました。");
            } else {
                setStatus(L"FxSoundの出力先を切り替えられませんでした。"
                          L"ログを確認してください。");
            }
            return;
        }
        logInfo("switching the default playback device for display " +
                std::to_string(displayIndex));
        if (setDefaultPlaybackDevice(targetDeviceId)) {
            logInfo("switched the default playback device");
            setStatus(display.name + L"の再生デバイスへ切り替えました。");
            refreshVolumeControls();
        } else {
            setStatus(L"再生デバイスを切り替えられませんでした。"
                      L"ログを確認してください。");
        }
    }

    void changeVolumeBy(float delta) {
        float volume = 0.0f;
        bool muted = false;
        std::wstring name;
        if (!getDefaultVolume(volume, muted, name)) {
            setStatus(L"音量を取得できませんでした。ログを確認してください。");
            return;
        }
        if (!setDefaultVolume(volume + delta)) {
            setStatus(L"音量を変更できませんでした。ログを確認してください。");
        }
        refreshVolumeControls();
    }

    void toggleMute() {
        float volume = 0.0f;
        bool muted = false;
        std::wstring name;
        if (!getDefaultVolume(volume, muted, name)) {
            setStatus(L"ミュート状態を取得できませんでした。ログを確認してください。");
            return;
        }
        if (!setDefaultMuted(!muted)) {
            setStatus(L"ミュートを変更できませんでした。ログを確認してください。");
        }
        refreshVolumeControls();
    }

    LRESULT handleMessage(UINT message, WPARAM wParam, LPARAM lParam) {
        if (taskbarCreatedMessage_ != 0 &&
            message == taskbarCreatedMessage_) {
            trayIconAdded_ = false;
            if (!addTrayIcon()) {
                setStatus(L"タスクトレイアイコンを復旧できませんでした。");
                showSettings();
            }
            return 0;
        }
        switch (message) {
            case WM_CLOSE:
                ShowWindow(window_, SW_HIDE);
                return 0;
            case WM_DESTROY:
                PostQuitMessage(0);
                return 0;
            case WM_DISPLAYCHANGE:
                refreshSettingsControls();
                scheduleEvaluate();
                return 0;
            case WM_TIMER:
                if (wParam == TIMER_AUDIO_REFRESH) {
                    KillTimer(window_, wParam);
                    if (!refreshAudioNotifications()) {
                        logWarning("audio change notifications are "
                                   "incomplete; automatic switching may "
                                   "be delayed");
                    }
                    refreshVolumeControls();
                    scheduleEvaluate();
                } else if (wParam == TIMER_EVALUATE ||
                           wParam == TIMER_DEBOUNCE) {
                    KillTimer(window_, wParam);
                    evaluate();
                }
                return 0;
            case WM_APP_EVALUATE:
                scheduleEvaluate();
                return 0;
            case WM_APP_AUDIO_CHANGED:
                // Coalesce bursts of device/session notifications. Refreshing
                // registrations for every callback can generate more
                // callbacks and destabilize the COM registrations.
                if (!SetTimer(window_, TIMER_AUDIO_REFRESH, 500, nullptr)) {
                    logWindowsError("SetTimer for audio notification refresh",
                                    GetLastError());
                    refreshVolumeControls();
                    scheduleEvaluate();
                }
                return 0;
            case WM_APP_VOLUME_CHANGED:
                refreshVolumeControls();
                scheduleEvaluate();
                return 0;
            case WM_APP_EDGE_DISCONNECTED:
                edgeConnected_ = false;
                edgeWindows_.clear();
                updateStatus();
                scheduleEvaluate();
                return 0;
            case WM_APP_PIPE_MESSAGE: {
                std::unique_ptr<std::string> json(
                    reinterpret_cast<std::string*>(lParam));
                if (json && json->find("\"show-settings\"") !=
                                std::string::npos) {
                    showSettings();
                } else if (json) {
                    std::vector<AudibleWindow> windows;
                    if (parseEdgeAudibleWindows(*json, windows)) {
                        edgeConnected_ = true;
                        edgeWindows_ = windows;
                        updateStatus();
                        scheduleEvaluate();
                    } else {
                        logWarning("ignored an invalid pipe message; "
                                   "clearing Edge playback state");
                        edgeConnected_ = false;
                        edgeWindows_.clear();
                        setStatus(L"Edge拡張機能から不正なデータを受け取りました。");
                        scheduleEvaluate();
                    }
                } else {
                    logError("received an empty pipe message pointer");
                }
                return 0;
            }
            case WM_TRAYICON:
                if (lParam == WM_LBUTTONUP || lParam == WM_LBUTTONDBLCLK) {
                    showSettings();
                } else if (lParam == WM_RBUTTONUP ||
                           lParam == WM_CONTEXTMENU) {
                    showTrayMenu();
                }
                return 0;
            case WM_HSCROLL:
                if (!refreshingVolume_ &&
                    reinterpret_cast<HWND>(lParam) ==
                        GetDlgItem(window_, IDC_VOLUME)) {
                    const LRESULT percent = SendDlgItemMessageW(
                        window_, IDC_VOLUME, TBM_GETPOS, 0, 0);
                    if (percent < 0 || percent > 100 ||
                        !setDefaultVolume(
                            static_cast<float>(percent) / 100.0f)) {
                        setStatus(L"音量を変更できませんでした。"
                                  L"ログを確認してください。");
                        refreshVolumeControls();
                    } else {
                        const std::wstring label =
                            std::to_wstring(percent) + L"%";
                        SetDlgItemTextW(window_, IDC_VOLUME_LABEL,
                                        label.c_str());
                    }
                }
                return 0;
            case WM_COMMAND: {
                const int id = LOWORD(wParam);
                const int notification = HIWORD(wParam);
                if (id == IDC_SAVE) {
                    saveFromControls();
                } else if (id == IDC_REFRESH) {
                    const bool refreshed = refreshSettingsControls(true);
                    refreshVolumeControls();
                    if (refreshed) {
                        setMessage(L"デバイス一覧を更新しました（" +
                                   std::to_wstring(devices_.size()) +
                                   L"台接続中）。" +
                                   (settingsDirty_
                                        ? L"未保存の変更は保持されています。"
                                        : L""));
                    } else {
                        setMessage(L"デバイス一覧を更新できませんでした。"
                                   L"ログを確認してください。");
                    }
                    evaluate();
                } else if (id == IDC_INSTALL) {
                    const int answer = MessageBoxW(
                        window_,
                        L"Edge拡張機能がこのアプリと通信できるよう、"
                        L"現在の実行ファイルの場所を登録し直します。\n\n"
                        L"フォルダーを移動したときだけ必要です。"
                        L"通常は押す必要はありません。\n\n"
                        L"再登録しますか？",
                        L"Edge連携を再登録",
                        MB_OKCANCEL | MB_ICONQUESTION | MB_DEFBUTTON2);
                    if (answer != IDOK) {
                        setMessage(L"Edge連携の再登録をキャンセルしました。");
                    } else if (installIntegration(settings_.autostart)) {
                        setMessage(L"Edge連携を再登録しました。"
                                   L"Edge拡張機能を再読み込みしてください。");
                    } else {
                        setMessage(L"Edge連携を再登録できませんでした。"
                                   L"ログを確認してください。");
                    }
                } else if (id == IDC_CLOSE) {
                    if (settingsDirty_ && !closeWithoutSaving_) {
                        closeWithoutSaving_ = true;
                        setMessage(L"未保存の変更があります。保存せず閉じる"
                                   L"場合は、もう一度「閉じる」を押して"
                                   L"ください。");
                    } else {
                        closeWithoutSaving_ = false;
                        ShowWindow(window_, SW_HIDE);
                    }
                } else if ((id == IDC_AUTO_SWITCH ||
                            id == IDC_AUTOSTART) &&
                           notification == BN_CLICKED) {
                    markSettingsDirty();
                } else if (id >= IDC_DISPLAY_COMBO_BASE &&
                           id < IDC_DISPLAY_COMBO_BASE + 4 &&
                           notification == CBN_SELCHANGE) {
                    markSettingsDirty();
                } else if (id == IDC_MUTE &&
                           notification == BN_CLICKED &&
                           !refreshingVolume_) {
                    if (!setDefaultMuted(
                            IsDlgButtonChecked(window_, IDC_MUTE) ==
                            BST_CHECKED)) {
                        setMessage(L"ミュートを変更できませんでした。"
                                   L"ログを確認してください。");
                        refreshVolumeControls();
                    } else {
                        setMessage(IsDlgButtonChecked(window_, IDC_MUTE) ==
                                           BST_CHECKED
                                       ? L"ミュートしました。"
                                       : L"ミュートを解除しました。");
                    }
                } else if (id == IDM_SETTINGS) {
                    showSettings();
                } else if (id == IDM_AUTO_SWITCH) {
                    Settings candidate = settings_;
                    candidate.autoSwitch = !candidate.autoSwitch;
                    if (!saveSettings(candidate)) {
                        setStatus(L"自動切り替え設定を保存できませんでした。"
                                  L"ログを確認してください。");
                        showSettings();
                    } else {
                        settings_ = candidate;
                        CheckDlgButton(window_, IDC_AUTO_SWITCH,
                                       settings_.autoSwitch ? BST_CHECKED
                                                            : BST_UNCHECKED);
                        evaluate();
                    }
                } else if (id == IDM_VOLUME_UP) {
                    changeVolumeBy(0.05f);
                } else if (id == IDM_VOLUME_DOWN) {
                    changeVolumeBy(-0.05f);
                } else if (id == IDM_MUTE) {
                    toggleMute();
                } else if (id == IDM_OPEN_LOG_FOLDER) {
                    openLogFolder();
                } else if (id == IDM_EXIT) {
                    if (!DestroyWindow(window_)) {
                        logWindowsError("DestroyWindow for exit",
                                        GetLastError());
                        PostQuitMessage(1);
                    }
                }
                return 0;
            }
            default:
                return DefWindowProcW(window_, message, wParam, lParam);
        }
    }
};

}  // namespace

int runTrayApp(HINSTANCE instance, bool showSettingsInitially) {
    SetLastError(ERROR_SUCCESS);
    HANDLE mutex = CreateMutexW(nullptr, TRUE,
                                L"Local\\display-audio-router-singleton");
    const DWORD mutexError = GetLastError();
    if (!mutex) {
        logWindowsError("CreateMutexW for singleton", mutexError);
        MessageBoxW(nullptr,
                    L"起動状態を確認できませんでした。ログを確認してください。",
                    L"display-audio-router", MB_OK | MB_ICONERROR);
        return 1;
    }
    if (mutexError == ERROR_ALREADY_EXISTS) {
        if (!sendPipeMessage("{\"type\":\"show-settings\"}")) {
            MessageBoxW(nullptr,
                        L"すでに起動していますが、メイン画面を開けませんでした。"
                        L"ログを確認してください。",
                        L"display-audio-router", MB_OK | MB_ICONERROR);
            if (!CloseHandle(mutex)) {
                logWindowsError("CloseHandle for singleton mutex",
                                GetLastError());
            }
            return 1;
        }
        if (!CloseHandle(mutex)) {
            logWindowsError("CloseHandle for singleton mutex", GetLastError());
        }
        return 0;
    }

    App app(instance);
    const int result = app.run(showSettingsInitially);
    if (!ReleaseMutex(mutex)) {
        logWindowsError("ReleaseMutex for singleton", GetLastError());
    }
    if (!CloseHandle(mutex)) {
        logWindowsError("CloseHandle for singleton mutex", GetLastError());
    }
    return result;
}

}  // namespace dar
