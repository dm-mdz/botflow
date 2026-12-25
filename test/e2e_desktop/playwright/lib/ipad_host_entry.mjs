import path from 'node:path';
import { pathToFileURL } from 'node:url';
import { app, BrowserWindow } from 'electron';

const userDataDir = process.env.BOTFLOW_USER_DATA_DIR;
if (userDataDir) {
  app.setPath('userData', path.resolve(userDataDir));
}

const uiIndexPath = process.env.BOTFLOW_E2E_UI_INDEX || '';
const preloadPath = process.env.BOTFLOW_E2E_PRELOAD_PATH || '';

app.whenReady().then(() => {
  const win = new BrowserWindow({
    width: 1180,
    height: 820,
    x: -10000,
    y: -10000,
    show: false,
    skipTaskbar: true,
    backgroundColor: '#f6f7f9',
    webPreferences: {
      contextIsolation: true,
      sandbox: false,
      nodeIntegration: false,
      webSecurity: true,
      allowRunningInsecureContent: false,
      preload: preloadPath,
    },
  });

  // Visible to DOM (document.hidden === false) off-screen without stealing host focus
  win.showInactive();

  const entryUrl = pathToFileURL(path.resolve(uiIndexPath)).href;
  void win.loadURL(entryUrl);
});

app.on('window-all-closed', () => {
  app.quit();
});

for (const sig of ['SIGINT', 'SIGTERM']) {
  process.once(sig, () => {
    app.quit();
  });
}
