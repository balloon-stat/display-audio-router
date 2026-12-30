# display-audio-router

Automatically switches the Windows playback device based on which display is playing audio.

display-audio-router is a Windows tray app for multi-display setups. Assign a playback device to each display, and the app selects the device for the display where audio is currently playing.

> **Status:** early development. The user interface is currently in Japanese.

## Features

- Detects audible Microsoft Edge tabs through a companion Edge extension.
- Detects other applications through their Windows audio sessions and window positions.
- Keeps the current device while audio is playing on multiple displays at the same time.
- Supports disconnected devices, such as Bluetooth speakers, in the device selection. Saved assignments are preserved while a device is disconnected.
- Changes only the default console and multimedia playback devices. The communications device is left unchanged.
- Provides volume and mute controls for the current playback device.
- Can switch the output device of FxSound instead of changing the Windows default device when FxSound is in use. This requires FxSound 1.2.10.0 or later.
- Optional start with Windows; disabled by default.
- Writes diagnostic logs without recording tab URLs or titles.

## Requirements

- 64-bit Windows
- Microsoft Edge, for detecting audible Edge tabs

The Edge extension is optional. Without it, audio playing in Edge is ignored, while other applications are still detected.

## Installation

1. Extract a release ZIP to a folder that will not be moved.
2. Run `display-audio-router.exe`. On first launch, the main window opens and the Edge native-messaging host is registered.
3. Open `edge://extensions` in Microsoft Edge.
4. Enable **Developer mode**.
5. Choose **Load unpacked** and select the extracted `extension` folder.
6. In display-audio-router, assign a playback device to each display and choose **設定を保存** (Save settings).

The extension ID is `nbnlddehcagnehoomdnafdmdlagaepoe`.

## Updating

Extract the new release ZIP to a different folder from the current installation, then run `update.bat` in the extracted folder. The updater copies the executable and extension to the current installation, stops the old process, and starts the new version. Finally, reload the extension from `edge://extensions`. After the updater window closes, the extracted source folder can be deleted.

## How it works

The Edge extension sends only the position, size, focus state, and update time of windows containing audible tabs to the Windows app through Native Messaging. It does not send tab URLs or titles.

For other applications, the app combines active Windows audio sessions with the positions of the corresponding application windows. If audio is playing on only one display, it selects that display's assigned playback device. If audio is playing on multiple displays, it leaves the current device unchanged.

Settings and logs are stored in:

```text
%LOCALAPPDATA%\display-audio-router
```

The log file is `display-audio-router.log`. It rotates to `display-audio-router.log.1` after exceeding 1 MB.

## Limitations

- Windows does not provide a public API for changing the default playback device, so this app uses the undocumented `IPolicyConfig` interface. A Windows update could break it.
- Applications that select their own output device may not follow changes to the Windows default device.
- The executable is not code-signed, so Windows SmartScreen may show a warning on first launch.
- The settings window can configure up to four displays.

## Development

The Windows app is written in C++17 with the Win32 and Core Audio APIs. The Edge extension is a Manifest V3 JavaScript service worker. There are no external library dependencies.

Build the Windows executable with MinGW-w64:

```sh
./build.sh
```

Run the routing-logic tests:

```sh
g++ -std=c++17 -Wall -Wextra -Wpedantic \
  tests/router_test.cpp src/router.cpp -o /tmp/router_test
/tmp/router_test
```

## License

MIT License. See [LICENSE](LICENSE).

Developed with Muse.

## 日本語

display-audio-routerは、音声を再生しているウィンドウがあるディスプレイに合わせて、Windowsの再生デバイスを自動で切り替えるタスクトレイ常駐アプリです。各ディスプレイに再生デバイスを割り当てて使います。

Edgeの再生タブは付属のEdge拡張機能で判定し、Edge以外のアプリはWindowsの音声セッションとウィンドウ位置から判定します。両方のディスプレイで同時に再生している間は、現在のデバイスを維持します。

インストールとアップデートの手順は、上記の **Installation** と **Updating** を参照してください。
