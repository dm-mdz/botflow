import type { PlatformAdapter } from '../common/index.js';
import { winPlatformAdapter } from './win/window_win.js';
import { macPlatformAdapter } from './mac/window_mac.js';
import { linuxPlatformAdapter } from './linux/window_linux.js';

export function resolvePlatformAdapter(platform: NodeJS.Platform = process.platform): PlatformAdapter {
  if (platform === 'win32') return winPlatformAdapter;
  if (platform === 'darwin') return macPlatformAdapter;
  return linuxPlatformAdapter;
}
