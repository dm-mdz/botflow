'use strict';
const { contextBridge, ipcRenderer, webUtils } = require('electron');
const meta = ipcRenderer.sendSync('bf:host-meta-sync');
if (meta && meta.isMainWindow === true) {
  const api = { windowChromeStyle: meta.windowChromeStyle, apiBaseUrl: meta.apiBaseUrl, wsUrl: meta.wsUrl, authToken: meta.authToken };
  const map = { openFileDialog: 'bf:openFileDialog', openDirDialog: 'bf:openDirDialog', openPathSafe: 'bf:openPathSafe', openSystemSettings: 'bf:openSystemSettings', getStorageDirInfo: 'bf:getStorageDirInfo', setStorageDirPref: 'bf:setStorageDirPref', setZoomFactor: 'bf:setZoomFactor', setMinimizeToTray: 'bf:setMinimizeToTray', browserViewCaptureAndHide: 'bf:browserViewCaptureAndHide', browserViewShowAndSyncBounds: 'bf:browserViewShowAndSyncBounds', browserViewNavigate: 'bf:browserViewNavigate', browserViewAction: 'bf:browserViewAction', browserViewCdp: 'bf:browserViewCdp', browserViewDestroy: 'bf:browserViewDestroy', browserViewSetAcl: 'bf:browserViewSetAcl', browserViewFocus: 'bf:browserViewFocus', browserViewTabs: 'bf:browserViewTabs', pluginList: 'bf:pluginList', pluginEnable: 'bf:pluginEnable', pluginLaunch: 'bf:pluginLaunch', windowChromeAction: 'bf:windowChromeAction', readClipboardFilePaths: 'bf:readClipboardFilePaths', readLocalFileBase64: 'bf:readLocalFileBase64', uploadLocalFile: 'bf:uploadLocalFile', setWindowTheme: 'bf:setWindowTheme', checkAppUpdate: 'app:checkUpdate', coreRestart: 'bf:coreRestart', setVoiceGlobalShortcut: 'bf:setVoiceGlobalShortcut', setActiveAccount: 'bf:setActiveAccount', disposeAccountViews: 'bf:disposeAccountViews', wipeAccountPartitions: 'bf:wipeAccountPartitions', getVaultKek: 'bf:getVaultKek', asrProbe: 'bf:asr:probe', asrStart: 'bf:asr:start', asrStop: 'bf:asr:stop', asrCancel: 'bf:asr:cancel' };
  for (const [k, ch] of Object.entries(map)) api[k] = (...a) => ipcRenderer.invoke(ch, ...a);
  const onCh = (chs, fn) => { for (const ch of chs) ipcRenderer.on(ch, fn); return () => { for (const ch of chs) ipcRenderer.removeListener(ch, fn); }; };
  const onObj = (ch) => (cb) => onCh([ch], (_e, p) => { if (p && typeof p === 'object') cb(p); });
  api.readClipboardFilePathsSync = () => { try { const r = ipcRenderer.sendSync('bf:read-clipboard-file-paths-sync'); return Array.isArray(r) ? r.map(String) : []; } catch { return []; } };
  api.getPathForFile = (file) => { try { return webUtils && typeof webUtils.getPathForFile === 'function' ? String(webUtils.getPathForFile(file) || '') : ''; } catch { return ''; } };
  api.onFullscreenChange = (cb) => onCh(['bf:mac-fullscreen', 'bf:fullscreen-change'], (_e, p) => cb(typeof p === 'boolean' ? p : Boolean(p && p.fullScreen)));
  api.onBrowserViewEvent = onObj('bf:browserViewEvent');
  api.onCuaBorderToast = onObj('bf:cua-border-toast');
  api.onMemoryPressure = (cb) => onCh(['bf:memory-pressure'], (_e, p) => cb(p && p.level === 'critical' ? 'critical' : 'warning'));
  api.onCoreState = onObj('bf:core-state');
  api.onVoiceHotkeyTriggered = (cb) => onCh(['bf:voiceHotkeyTriggered'], () => cb());
  api.onPowerVisibility = (cb) => onCh(['bf:power-visibility'], (_e, p) => cb(Boolean(p && p.hidden)));
  api.onAsrEvent = onObj('bf:asr:event');
  const rdMap = { openSession: 'bf:remoteDesk:openSession', closeSession: 'bf:remoteDesk:closeSession', updateBounds: 'bf:remoteDesk:updateBounds', setBounds: 'bf:remoteDesk:updateBounds', setPresentationMode: 'bf:remoteDesk:setPresentationMode', setInputMode: 'bf:remoteDesk:setInputMode', setAudio: 'bf:remoteDesk:setAudio', sendReleaseAll: 'bf:remoteDesk:sendReleaseAll' };
  const rd = { onMetrics: onObj('bf:remoteDesk:metrics'), onFatalError: onObj('bf:remoteDesk:fatalError'), onReady: onObj('bf:remoteDesk:ready'), onState: onObj('bf:remoteDesk:state'), onPresentationRequested: onObj('bf:remoteDesk:presentationRequested'), onDisplaySetRequested: onObj('bf:remoteDesk:displaySetRequested'), onExitRequested: onObj('bf:remoteDesk:exitRequested') };
  for (const [k, ch] of Object.entries(rdMap)) rd[k] = (...a) => ipcRenderer.invoke(ch, ...a);
  api.nativeRemoteDesk = Object.freeze(rd);
  contextBridge.exposeInMainWorld('bfHost', Object.freeze(api));
}
