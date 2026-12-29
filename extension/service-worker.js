const HOST_NAME = "com.balloonstat.display_audio_router";
const RECONNECT_ALARM = "display-audio-router-reconnect";

let port = null;
let sendTimer = null;
let lastPayload = "";

function scheduleSend(delayMs = 80) {
  if (sendTimer !== null) {
    clearTimeout(sendTimer);
  }
  sendTimer = setTimeout(() => {
    sendTimer = null;
    sendAudibleWindows(true).catch((error) => {
      console.error("display-audio-router: failed to send audible windows", error);
      scheduleReconnect();
    });
  }, delayMs);
}

function scheduleReconnect() {
  chrome.alarms.create(RECONNECT_ALARM, { delayInMinutes: 0.5 }).catch((error) => {
    console.error("display-audio-router: failed to schedule reconnect", error);
  });
}

function disconnectForReconnect(reason, error) {
  console.error(`display-audio-router: ${reason}`, error);
  if (port !== null) {
    try {
      port.disconnect();
    } catch (_disconnectError) {
      // The port may already be gone.
    }
  }
  port = null;
  lastPayload = "";
  scheduleReconnect();
}

function connect() {
  if (port !== null) {
    return true;
  }

  try {
    port = chrome.runtime.connectNative(HOST_NAME);
  } catch (error) {
    console.error("display-audio-router: failed to connect to native host", error);
    port = null;
    return false;
  }

  port.onMessage.addListener(() => {
    // The native app does not need to send commands to the extension.
  });

  port.onDisconnect.addListener(() => {
    const error = chrome.runtime.lastError;
    if (error) {
      console.error("display-audio-router: native host disconnected", error.message);
    }
    port = null;
    lastPayload = "";
    scheduleReconnect();
  });

  return true;
}

async function collectAudibleWindows() {
  const tabs = await chrome.tabs.query({});
  const audibleWindowIds = new Set();

  for (const tab of tabs) {
    if (tab.audible === true && tab.mutedInfo?.muted !== true &&
        typeof tab.windowId === "number") {
      audibleWindowIds.add(tab.windowId);
    }
  }

  const windows = [];
  for (const windowId of audibleWindowIds) {
    try {
      const win = await chrome.windows.get(windowId);
      if (win.type !== "normal" && win.type !== "popup") {
        continue;
      }
      if ([win.left, win.top, win.width, win.height].some(
            (value) => typeof value !== "number" || !Number.isFinite(value))) {
        throw new Error(`audible Edge window ${windowId} has invalid bounds`);
      }
      windows.push({
        left: Math.round(win.left),
        top: Math.round(win.top),
        width: Math.round(win.width),
        height: Math.round(win.height),
        focused: win.focused === true,
        state: win.state ?? "normal"
      });
    } catch (error) {
      // Do not send a partial list: the resident app would treat the
      // missing window as silent and could switch incorrectly.
      throw error;
    }
  }

  windows.sort((a, b) =>
    a.left - b.left || a.top - b.top || a.width - b.width || a.height - b.height);
  return windows;
}

async function sendAudibleWindows(force = false) {
  let windows;
  try {
    windows = await collectAudibleWindows();
  } catch (error) {
    disconnectForReconnect("failed to collect audible Edge windows", error);
    return;
  }

  const payload = JSON.stringify(windows);
  if (!force && payload === lastPayload) {
    return;
  }

  if (!connect()) {
    scheduleReconnect();
    return;
  }

  try {
    port.postMessage({
      type: "edge-audible-windows",
      windows,
      sentAt: Date.now()
    });
    lastPayload = payload;
  } catch (error) {
    disconnectForReconnect("failed to post to native host", error);
  }
}

chrome.runtime.onInstalled.addListener(() => scheduleSend(0));
chrome.runtime.onStartup.addListener(() => scheduleSend(0));
chrome.action.onClicked.addListener(() => scheduleSend(0));

chrome.tabs.onUpdated.addListener((_tabId, changeInfo) => {
  if ("audible" in changeInfo || "mutedInfo" in changeInfo) {
    scheduleSend();
  }
});
chrome.tabs.onRemoved.addListener(() => scheduleSend());
chrome.tabs.onAttached.addListener(() => scheduleSend());
chrome.tabs.onDetached.addListener(() => scheduleSend());

chrome.windows.onBoundsChanged.addListener(() => scheduleSend());
chrome.windows.onFocusChanged.addListener(() => scheduleSend());
chrome.windows.onRemoved.addListener(() => scheduleSend());

chrome.alarms.onAlarm.addListener((alarm) => {
  if (alarm.name === RECONNECT_ALARM) {
    scheduleSend(0);
  }
});

scheduleSend(0);
