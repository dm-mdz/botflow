'use strict';
const { contextBridge, ipcRenderer, webUtils } = require('electron');
const meta = ipcRenderer.sendSync('bf:host-meta-sync');
if (meta && meta.isMainWindow === true) {
  const api = { windowChromeStyle: meta.windowChromeStyle, apiBaseUrl: meta.apiBaseUrl, wsUrl: meta.wsUrl, authToken: meta.authToken };
  const map = { openFileDialog: 'bf:openFileDialog', openDirDialog: 'bf:openDirDialog', openPathSafe: 'bf:openPathSafe', getStorageDirInfo: 'bf:getStorageDirInfo', setStorageDirPref: 'bf:setStorageDirPref', setZoomFactor: 'bf:setZoomFactor', setMinimizeToTray: 'bf:setMinimizeToTray', browserViewCaptureAndHide: 'bf:browserViewCaptureAndHide', browserViewShowAndSyncBounds: 'bf:browserViewShowAndSyncBounds', browserViewNavigate: 'bf:browserViewNavigate', browserViewAction: 'bf:browserViewAction', browserViewCdp: 'bf:browserViewCdp', browserViewDestroy: 'bf:browserViewDestroy', browserViewSetAcl: 'bf:browserViewSetAcl', pluginList: 'bf:pluginList', pluginEnable: 'bf:pluginEnable', pluginLaunch: 'bf:pluginLaunch', windowChromeAction: 'bf:windowChromeAction', readClipboardFilePaths: 'bf:readClipboardFilePaths', setWindowTheme: 'bf:setWindowTheme', checkAppUpdate: 'app:checkUpdate', coreRestart: 'bf:coreRestart', setVoiceGlobalShortcut: 'bf:setVoiceGlobalShortcut' };
  for (const [k, ch] of Object.entries(map)) api[k] = (...a) => ipcRenderer.invoke(ch, ...a);
  const onObj = (ch) => (cb) => { const fn = (_e, p) => { if (p && typeof p === 'object') cb(p); }; ipcRenderer.on(ch, fn); return () => { ipcRenderer.removeListener(ch, fn); }; };
  api.readClipboardFilePathsSync = () => { try { const r = ipcRenderer.sendSync('bf:read-clipboard-file-paths-sync'); return Array.isArray(r) ? r.map(String) : []; } catch { return []; } };
  api.getPathForFile = (file) => { try { return webUtils && typeof webUtils.getPathForFile === 'function' ? String(webUtils.getPathForFile(file) || '') : ''; } catch { return ''; } };
  api.onFullscreenChange = (cb) => {
    const fn = (_e, p) => cb(typeof p === 'boolean' ? p : Boolean(p && p.fullScreen));
    ipcRenderer.on('bf:mac-fullscreen', fn); ipcRenderer.on('bf:fullscreen-change', fn);
    return () => { ipcRenderer.removeListener('bf:mac-fullscreen', fn); ipcRenderer.removeListener('bf:fullscreen-change', fn); };
  };
  api.onBrowserViewEvent = onObj('bf:browserViewEvent');
  api.onCoreState = onObj('bf:core-state');
  api.onVoiceHotkeyTriggered = (cb) => { const fn = () => cb(); ipcRenderer.on('bf:voiceHotkeyTriggered', fn); return () => ipcRenderer.removeListener('bf:voiceHotkeyTriggered', fn); };
  api.onPowerVisibility = (cb) => { const fn = (_e, p) => cb(Boolean(p && p.hidden)); ipcRenderer.on('bf:power-visibility', fn); return () => ipcRenderer.removeListener('bf:power-visibility', fn); };
  contextBridge.exposeInMainWorld('bfHost', Object.freeze(api));
}
