#pragma once

#include "common.hpp"

#include <set>

namespace dar {

// These return false when Windows could not provide a complete answer.
// Callers must not treat a failure as "no device" or "nothing playing".
bool enumeratePlaybackDevices(std::vector<AudioDeviceInfo>& devices,
                              bool includeInactive = false);
bool defaultPlaybackDeviceId(std::wstring& deviceId);
bool defaultPlaybackDeviceInfo(std::wstring& deviceId,
                               std::wstring& deviceName);
bool setDefaultPlaybackDevice(const std::wstring& deviceId);
bool getDefaultVolume(float& volume, bool& muted, std::wstring& deviceName);
bool setDefaultVolume(float volume);
bool setDefaultMuted(bool muted);

// Returns process IDs with an active playback session, excluding Edge,
// FxSound, and this process. System sounds (PID 0) are also excluded.
bool activeNonEdgeAudioProcessIds(std::set<DWORD>& processIds);

// Posts `message` to `window` when audio sessions, devices, the default
// device, or the default volume changes.
bool startAudioNotifications(HWND window, UINT message, UINT volumeMessage);
bool refreshAudioNotifications();
void stopAudioNotifications();

}  // namespace dar
