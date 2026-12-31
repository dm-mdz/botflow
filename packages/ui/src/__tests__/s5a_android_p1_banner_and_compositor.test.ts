/**
 * S5a R2-D1 (#5155): Android P1 regression guards for:
 *  - S5A-AND-01 (T1-TC-18): Single in-flow opaque PrimaryUnreachableBanner in portrait CompactShell
 *    (0 duplicate .ph-conn-banner on control-only, 0 fixed-overlay bleed over Home KPI / Devices header).
 *  - S5A-AND-02 (T1-TC-23): Android Chromium WebView 606px Skia tile-recycling ghost elimination
 *    (isolation: isolate moved off idle .phone-capsule / .bf-voice-btn, compositor layers on chat regions
 *    without contain: paint clipping popovers, and Android transition: none avoiding IME animation clash).
 */
import fs from 'node:fs';
import path from 'node:path';
import { cleanup, fireEvent, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { connStore } from '../bindings/conn.svelte';
import { routerStore } from '../bindings/router.svelte';
import { PrimaryUnreachableBanner } from '../components/common';
import { resetRuntimeCoreCredentials, setRuntimeCoreCredentials } from '../rpc/host_bridge';
import CompactShell from '../shells/compact/CompactShell.svelte';
import CompactTopBar from '../shells/compact/CompactTopBar.svelte';
import { mockHostBridge, resetTestHarness } from './test_harness';

function readUiFile(relPath: string): string {
  return fs.readFileSync(path.resolve(__dirname, '..', relPath), 'utf8');
}

describe('S5A-AND-01: Single in-flow opaque PrimaryUnreachableBanner in portrait mode', () => {
  beforeEach(() => {
    resetTestHarness();
    resetRuntimeCoreCredentials();
    connStore.status = 'reconnecting';
    connStore.coreState = 'running';
    connStore.reconnectCount = 2;
    routerStore.pairGuideOpen = false;
  });

  afterEach(() => {
    mockHostBridge(null);
    cleanup();
    resetRuntimeCoreCredentials();
    vi.restoreAllMocks();
  });

  it('PrimaryUnreachableBanner renders .is-in-flow when inFlow=true and uses 100% opaque color-mix background with 0 backdrop-filter', () => {
    setRuntimeCoreCredentials({
      apiBaseUrl: 'http://127.0.0.1:41689',
      wsUrl: 'ws://127.0.0.1:41689/ws',
      authToken: 'tok-android-r2d1',
    });
    mockHostBridge({ isControlOnly: true, hostPlatform: 'android', formFactor: 'phone', authToken: 'tok-android-r2d1' });

    const view = render(PrimaryUnreachableBanner, { props: { inFlow: true } });
    const banner = screen.getByTestId('primary-unreachable-banner');
    expect(banner.classList.contains('bf-pub')).toBe(true);
    expect(banner.classList.contains('is-in-flow')).toBe(true);
    view.unmount();

    const bannerSrc = readUiFile('components/common/PrimaryUnreachableBanner.svelte');
    expect(bannerSrc).toContain('color-mix(in srgb, var(--color-warning) 14%, var(--color-surface-card))');
    expect(bannerSrc).not.toContain('background: var(--color-warning-subtle)');
    expect(bannerSrc).not.toMatch(/backdrop-filter/i);
    expect(bannerSrc).toContain('.bf-pub.is-in-flow');
    expect(bannerSrc).toContain('.bf-pub.is-in-flow:first-child');
    expect(bannerSrc).toContain('calc(56px + max(env(safe-area-inset-top, 0px), var(--bf-safe-top, 0px)))');
  });

  it('CompactTopBar hides .ph-conn-banner when suppressConnBanner=true and shows it by default', () => {
    const vDefault = render(CompactTopBar, {
      props: { title: '首页', onOpenDrawer: () => {} },
    });
    expect(screen.getByTestId('phone-conn-banner')).toBeTruthy();
    vDefault.unmount();

    const vSuppressed = render(CompactTopBar, {
      props: { title: '首页', suppressConnBanner: true, onOpenDrawer: () => {} },
    });
    expect(screen.queryByTestId('phone-conn-banner')).toBeNull();
    vSuppressed.unmount();
  });

  it('CompactShell mounts exactly 1 in-flow PrimaryUnreachableBanner on control-only Android with 0 duplicate phone-conn-banner, and App.svelte skips fixed duplicate in phone_portrait', async () => {
    setRuntimeCoreCredentials({
      apiBaseUrl: 'http://127.0.0.1:41689',
      wsUrl: 'ws://127.0.0.1:41689/ws',
      authToken: 'tok-android-single-banner',
    });
    mockHostBridge({ isControlOnly: true, hostPlatform: 'android', formFactor: 'phone', authToken: 'tok-android-single-banner' });

    const view = render(CompactShell, { props: { initialTab: 'master' } });
    await tick();

    expect(screen.queryByTestId('phone-conn-banner')).toBeNull();
    const banners = screen.getAllByTestId('primary-unreachable-banner');
    expect(banners).toHaveLength(1);
    expect(banners[0]!.classList.contains('is-in-flow')).toBe(true);

    // Inspect Devices switches portrait tab to 'devices'
    await fireEvent.click(screen.getByTestId('primary-banner-inspect-devices-btn'));
    await tick();
    expect(screen.getByTestId('phone-topbar-title').textContent?.trim()).toBe('设备');
    view.unmount();

    const appSrc = readUiFile('app/App.svelte');
    expect(appSrc).toMatch(/\{#if shellMode !== 'phone_portrait'\}\s*<PrimaryUnreachableBanner/);
  });
});

describe('S5A-AND-02: Android Chromium WebView compositor layer & idle isolation hygiene', () => {
  it('moves isolation: isolate off idle .phone-capsule & .bf-voice-btn onto active voice states only', () => {
    const chatCss = readUiFile('shells/compact/compact_chat.css');
    const idleCapsule = chatCss.match(/\.phone-capsule\s*\{[^}]*\}/);
    expect(idleCapsule).not.toBeNull();
    expect(idleCapsule![0]).not.toContain('isolation: isolate');
    expect(chatCss).toMatch(
      /\.phone-capsule\.is-voice-listening,\s*\.phone-capsule\.is-voice-speaking,\s*\.phone-capsule\.is-voice-transcribing,\s*\.phone-capsule\.is-voice-commit\s*\{[^}]*isolation:\s*isolate/s,
    );

    const voiceCss = readUiFile('components/chat/composer_voice_btn.css');
    const idleVoiceBtn = voiceCss.match(/\.bf-voice-btn\s*\{[^}]*\}/);
    expect(idleVoiceBtn).not.toBeNull();
    expect(idleVoiceBtn![0]).not.toContain('isolation: isolate');
    expect(voiceCss).toMatch(/\.bf-voice-btn\.is-recording\s*\{[^}]*isolation:\s*isolate/s);
  });

  it('adds overflow: hidden + dedicated GPU compositor layers without contain: paint and disables Android IME padding transition clash', () => {
    const chatCss = readUiFile('shells/compact/compact_chat.css');
    expect(chatCss).toMatch(/\.ph-chat-root\s*\{[^}]*overflow:\s*hidden/s);
    expect(chatCss).toMatch(/\.ph-chat-list-host\s*\{[^}]*overflow:\s*hidden/s);
    expect(chatCss).toMatch(/\.ph-chat-header\s*\{[^}]*transform:\s*translateZ\(0\)[^}]*backface-visibility:\s*hidden/s);
    expect(chatCss).toMatch(/\.ph-chat-list-host\s*\{[^}]*transform:\s*translateZ\(0\)[^}]*backface-visibility:\s*hidden/s);
    expect(chatCss).toMatch(/\.ph-composer-wrap\s*\{[^}]*transform:\s*translateZ\(0\)[^}]*backface-visibility:\s*hidden/s);
    expect(chatCss).not.toMatch(/\.ph-chat-header\s*\{[^}]*contain:\s*paint/s);
    expect(chatCss).not.toMatch(/\.ph-composer-wrap\s*\{[^}]*contain:\s*paint/s);
    expect(chatCss).toMatch(/html\[data-host-platform='android'\]\s+\.ph-composer-wrap\s*\{\s*transition:\s*none;\s*\}/);

    const appCss = readUiFile('styles/app.css');
    expect(appCss).toMatch(/html\[data-host-platform='android'\]\s+\.bf-app\s*\{\s*transition:\s*none;\s*\}/);
  });
});
