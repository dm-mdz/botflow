import fs from 'node:fs';
import path from 'node:path';
import { describe, expect, it } from 'vitest';
import { detectLinuxSession } from '../plat/linux/window_linux.js';

describe('BF-738: Linux NVIDIA+Wayland compositor corruption guard (XWayland fallback & AppRun parity)', () => {
  const nvidiaProbes = {
    readFileText: (p: string) =>
      p === '/proc/driver/nvidia/version'
        ? 'NVRM version: NVIDIA UNIX Open Kernel Module for x86_64 595.112.07'
        : null,
    pathExists: (p: string) => p.endsWith('pipewire-0'),
  };

  it('switches NVIDIA + Wayland + DISPLAY to --ozone-platform=x11 while keeping WebRTCPipeWireCapturer', () => {
    const info = detectLinuxSession(
      { XDG_SESSION_TYPE: 'wayland', WAYLAND_DISPLAY: 'wayland-1', DISPLAY: ':2', XDG_RUNTIME_DIR: '/run/user/1000' },
      nvidiaProbes,
    );
    expect(info.sessionType).toBe('wayland');
    expect(info.extraSwitches).toContainEqual({ name: 'ozone-platform', value: 'x11' });
    expect(info.extraSwitches).not.toContainEqual({ name: 'ozone-platform-hint', value: 'auto' });
    expect(info.extraSwitches).toContainEqual({ name: 'enable-features', value: 'WebRTCPipeWireCapturer' });
  });

  it('falls back to --ozone-platform-hint=auto + --disable-gpu-compositing on pure NVIDIA Wayland without DISPLAY', () => {
    const info = detectLinuxSession(
      { XDG_SESSION_TYPE: 'wayland', WAYLAND_DISPLAY: 'wayland-1', XDG_RUNTIME_DIR: '/run/user/1000' },
      nvidiaProbes,
    );
    expect(info.extraSwitches).toContainEqual({ name: 'ozone-platform-hint', value: 'auto' });
    expect(info.extraSwitches).toContainEqual({ name: 'disable-gpu-compositing' });
  });

  it('keeps native Wayland --ozone-platform-hint=auto on non-NVIDIA GPUs and honors explicit overrides', () => {
    const amdOrIntel = detectLinuxSession(
      { XDG_SESSION_TYPE: 'wayland', WAYLAND_DISPLAY: 'wayland-1', DISPLAY: ':0' },
      { readFileText: () => null, pathExists: () => true },
    );
    expect(amdOrIntel.extraSwitches).toContainEqual({ name: 'ozone-platform-hint', value: 'auto' });
    expect(amdOrIntel.extraSwitches).not.toContainEqual({ name: 'ozone-platform', value: 'x11' });
    expect(amdOrIntel.extraSwitches).not.toContainEqual({ name: 'disable-gpu-compositing' });

    const envForceWayland = detectLinuxSession(
      { XDG_SESSION_TYPE: 'wayland', WAYLAND_DISPLAY: 'wayland-1', DISPLAY: ':2', BOTFLOW_OZONE_PLATFORM: 'wayland' },
      nvidiaProbes,
    );
    expect(envForceWayland.extraSwitches).toContainEqual({ name: 'ozone-platform', value: 'wayland' });

    const cliForceWayland = detectLinuxSession(
      { XDG_SESSION_TYPE: 'wayland', WAYLAND_DISPLAY: 'wayland-1', DISPLAY: ':2' },
      nvidiaProbes,
      ['--ozone-platform=wayland'],
    );
    expect(cliForceWayland.extraSwitches.some((s) => s.name.startsWith('ozone-platform'))).toBe(false);
  });

  it('keeps packaging/linux/build_linux.sh AppRun launcher in 1:1 parity with NVIDIA Wayland XWayland fallback', () => {
    const buildSh = fs.readFileSync(
      path.resolve(import.meta.dirname, '../../../../packaging/linux/build_linux.sh'),
      'utf8',
    );
    expect(buildSh).toContain('/proc/driver/nvidia/version');
    expect(buildSh).toContain('--ozone-platform=x11');
    expect(buildSh).toContain('--disable-gpu-compositing');
  });
});
