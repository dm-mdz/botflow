import { execFileSync, spawnSync } from 'node:child_process';
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { describe, expect, it, vi } from 'vitest';
import {
  attachMainAudioPermissions,
  queryMacTccStatus,
  type PermissionDetailsLike,
} from '../common/electron-entry.js';
import type { BrowserWindowLike, WebContentsLike } from '../common/index.js';

const THIS_DIR = path.dirname(fileURLToPath(import.meta.url));
const REPO_ROOT = path.resolve(THIS_DIR, '..', '..', '..', '..');
const BUILD_MAC_SH = path.join(REPO_ROOT, 'packaging', 'mac', 'build_mac.sh');

function makeWindow(): BrowserWindowLike {
  const wc: WebContentsLike = {
    send: vi.fn(),
    setZoomFactor: vi.fn(),
    getZoomFactor: () => 1,
    getURL: () => 'file:///Applications/BotFlow.app/Contents/Resources/app/ui/index.html',
    loadURL: vi.fn(),
    capturePage: vi.fn(),
    executeJavaScript: vi.fn(),
  };
  return {
    webContents: wc,
    contentView: { addChildView: vi.fn(), removeChildView: vi.fn() },
    show: vi.fn(),
    hide: vi.fn(),
    focus: vi.fn(),
    restore: vi.fn(),
    minimize: vi.fn(),
    maximize: vi.fn(),
    unmaximize: vi.fn(),
    isMaximized: () => false,
    isMinimized: () => false,
    isDestroyed: () => false,
    close: vi.fn(),
    destroy: vi.fn(),
    on: vi.fn(),
  };
}

function resolveBashBin(): string | null {
  const candidates: string[] = [];
  if (process.platform === 'win32') {
    const sysRoot = process.env.SYSTEMDRIVE
      ? `${process.env.SYSTEMDRIVE}${path.sep}`
      : path.parse(process.env.SystemRoot || process.cwd()).root;
    const msysRoot = process.env.MSYS2_ROOT || path.join(sysRoot, 'msys64');
    const progFiles = process.env.ProgramFiles || path.join(sysRoot, 'Program Files');
    candidates.push(
      path.join(msysRoot, 'usr', 'bin', 'bash.exe'),
      path.join(progFiles, 'Git', 'bin', 'bash.exe'),
      path.join(progFiles, 'Git', 'usr', 'bin', 'bash.exe'),
    );
    const whereRes = spawnSync('where', ['bash'], { encoding: 'utf8', stdio: 'pipe' });
    if (!whereRes.error && whereRes.status === 0 && whereRes.stdout) {
      for (const line of whereRes.stdout.split(/\r?\n/)) {
        const p = line.trim();
        if (p && !/\\system32\\bash\.exe$/i.test(p)) candidates.push(p);
      }
    }
    candidates.push('bash');
  } else {
    candidates.push('bash', '/bin/bash');
  }
  for (const cand of candidates) {
    if (path.isAbsolute(cand) && !fs.existsSync(cand)) continue;
    const probe = spawnSync(cand, ['-c', 'exit 0'], { stdio: 'pipe' });
    if (!probe.error && probe.status === 0) return cand;
  }
  return null;
}

describe('BF-672 (VT2): macOS TCC single-flight mic prompt, zero-prompt status query & build_mac.sh signing gates', () => {
  it('VT2-1: concurrent audio requests coalesce into 1 askForMediaAccess("microphone"), release via finally, and fail-closed without deadlock on reject', async () => {
    const win = makeWindow();
    let reqHandler:
      | ((wc: unknown, p: string, cb: (ok: boolean) => void, d?: PermissionDetailsLike) => void)
      | null = null;
    const session = {
      defaultSession: {
        setPermissionRequestHandler: vi.fn((fn: NonNullable<typeof reqHandler>) => {
          reqHandler = fn;
        }),
        setPermissionCheckHandler: vi.fn(),
      },
    };

    let resolveFirst!: (v: boolean) => void;
    let rejectSecond!: (err: Error) => void;
    const askForMediaAccess = vi
      .fn<(t: 'microphone' | 'camera') => Promise<boolean>>()
      .mockImplementationOnce(() => new Promise<boolean>((r) => { resolveFirst = r; }))
      .mockImplementationOnce(() => new Promise<boolean>((_r, rej) => { rejectSecond = rej; }))
      .mockResolvedValueOnce(true);

    attachMainAudioPermissions(
      { session, systemPreferences: { askForMediaAccess, getMediaAccessStatus: () => 'granted' } },
      () => win,
      'darwin',
    );

    const requestMic = () =>
      new Promise<boolean>((resolve) => {
        reqHandler!(win.webContents, 'media', (ok) => resolve(ok), { mediaTypes: ['audio'] });
      });

    // 3 concurrent requests -> ONLY 1 askForMediaAccess call
    const p1 = requestMic();
    const p2 = requestMic();
    const p3 = requestMic();
    expect(askForMediaAccess).toHaveBeenCalledTimes(1);
    resolveFirst(true);
    await expect(Promise.all([p1, p2, p3])).resolves.toEqual([true, true, true]);

    // After .finally() clears lock, a failing prompt fails closed (false) AND does not deadlock the next call
    const pFail1 = requestMic();
    const pFail2 = requestMic();
    expect(askForMediaAccess).toHaveBeenCalledTimes(2);
    rejectSecond(new Error('tcc transient failure'));
    await expect(Promise.all([pFail1, pFail2])).resolves.toEqual([false, false]);

    // Subsequent call after rejection still triggers cleanly
    await expect(requestMic()).resolves.toBe(true);
    expect(askForMediaAccess).toHaveBeenCalledTimes(3);
  });

  it('VT2-2: queryMacTccStatus passes false to isTrustedAccessibilityClient on darwin and makes 0 sysPrefs calls on non-darwin', () => {
    const getMediaAccessStatus = vi.fn((t: 'microphone' | 'camera' | 'screen') =>
      t === 'microphone' ? 'granted' : 'denied',
    );
    const isTrustedAccessibilityClient = vi.fn((_prompt: boolean) => true);

    const macRes = queryMacTccStatus(
      { getMediaAccessStatus, isTrustedAccessibilityClient },
      'darwin',
    );
    expect(macRes).toEqual({ microphone: 'granted', screen: 'denied', accessibility: true });
    expect(isTrustedAccessibilityClient).toHaveBeenCalledTimes(1);
    expect(isTrustedAccessibilityClient).toHaveBeenCalledWith(false);

    // Non-darwin: strictly 0 calls to systemPreferences
    getMediaAccessStatus.mockClear();
    isTrustedAccessibilityClient.mockClear();
    for (const plat of ['win32', 'linux'] as const) {
      expect(queryMacTccStatus({ getMediaAccessStatus, isTrustedAccessibilityClient }, plat)).toEqual({
        microphone: 'granted',
        screen: 'granted',
        accessibility: true,
      });
    }
    expect(getMediaAccessStatus).not.toHaveBeenCalled();
    expect(isTrustedAccessibilityClient).not.toHaveBeenCalled();
  });

  it('VT2-3: packaging/mac/build_mac.sh passes bash -n, contains 0 hardcoded Team ID, rewrites Helper IDs, enforces 4 privacy keys & Developer ID fail-closed', () => {
    const bashBin = resolveBashBin();
    if (bashBin) {
      execFileSync(bashBin, ['-n', BUILD_MAC_SH], { stdio: 'pipe' });
    } else if (process.platform !== 'win32') {
      throw new Error('bash executable not found on POSIX host');
    }
    const src = fs.readFileSync(BUILD_MAC_SH, 'utf-8');

    // Zero hardcoded personal Apple Team ID or signing identity
    expect(src).not.toMatch(/\b(?:DEVELOPMENT_TEAM|APPLE_TEAM_ID)\s*=\s*"?[A-Z0-9]{10}"?/);
    expect(src).not.toMatch(
      /(?:Apple\s+(?:Development|Distribution)|Developer\s+ID\s+(?:Application|Installer)):[^\n]*\([A-Z0-9]{10}\)/,
    );
    // Developer ID auto-discovery + fail-closed when 0 or >=2
    expect(src).toContain('BOTFLOW_MAC_TEAM_ID');
    expect(src).toContain('Developer ID Application:');
    expect(src).toContain('resolve_developer_id_identity');
    // Helper Bundle ID rewrite + 0 com.github.Electron.helper residual gate (runs even under --skip-sign)
    expect(src).toContain('com.botflow.desktop.helper');
    expect(src).toContain('com.github.Electron.helper');
    // All 4 macOS privacy keys verified including NSMicrophoneUsageDescription
    expect(src).toContain('NSMicrophoneUsageDescription');
    expect(src).toContain('NSScreenCaptureUsageDescription');
    expect(src).toContain('NSLocalNetworkUsageDescription');
    expect(src).toContain('NSCameraUsageDescription');
    // Standalone Mach-O sidecar explicit --identifier scoped ONLY to botflow-core/botflow-cli/codex-acp
    expect(src).toContain('sign_target "${BIN_DIR}/${bin_name}" "com.botflow.desktop.${bin_name}"');
    expect(src).toContain('TeamIdentifier=not set');
  });
});
