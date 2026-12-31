import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { cleanup, fireEvent, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { mountBootSplashRunner } from '../lib/boot_splash_runner';
import { chatStore } from '../bindings/chat.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import { routerStore } from '../bindings/router.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import TurnTraceRow from '../components/chat/TurnTraceRow.svelte';
import CompactBlackholePortal from '../shells/compact/CompactBlackholePortal.svelte';
import CompactChatHeader from '../shells/compact/CompactChatHeader.svelte';
import CompactChatView from '../shells/compact/CompactChatView.svelte';
import CompactMessageRow from '../shells/compact/CompactMessageRow.svelte';
import {
  getPhonePerspectiveLabel,
  PERSPECTIVE_LABEL_REVEAL_MS,
  PHONE_CHAT_PERSPECTIVES,
  type PhoneChatPerspectiveId,
} from '../shells/compact/compact_chat_perspective';
import { resetTestHarness } from './test_harness';

const UI_ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '../..');
const readUi = (rel: string): string => fs.readFileSync(path.join(UI_ROOT, rel), 'utf8');

describe('Train-4 WA-2: T4-ISS-02 Obsidian Portals, T4-ISS-03 iPad CSS, T4-ISS-15 Trace Edge, T4-ISS-16 1.6s Perspective & BF-902', () => {
  beforeEach(() => {
    resetTestHarness();
    prefsStore.setLang('zh-CN');
  });

  afterEach(() => {
    cleanup();
    document.getElementById('bf-boot-splash')?.remove();
    vi.useRealTimers();
    vi.restoreAllMocks();
  });

  it('V-T4-FE-02 (T4-ISS-02): removes all amber/yellow rings and renders pure #000000 obsidian depth portals across Dock + boot splash', async () => {
    const portalSrc = readUi('src/shells/compact/CompactBlackholePortal.svelte');
    const tokensCss = readUi('src/styles/tokens.css');
    const splashRunnerSrc = readUi('src/lib/boot_splash_runner.ts');

    expect(portalSrc).not.toContain('ph-amber-text');
    expect(portalSrc).toContain('url(#bf-portal-obsidian)');
    expect(portalSrc).toContain('var(--ph-portal-ring)');
    expect(portalSrc).toContain('var(--ph-portal-halo)');
    expect(portalSrc.split('\n').length).toBeLessThanOrEqual(185);

    expect(tokensCss).not.toContain('#1f2430');
    expect(tokensCss).not.toContain('#262A36');
    expect((tokensCss.match(/--ph-portal-hole:\s*#000000;/g) ?? []).length).toBe(2);
    expect((tokensCss.match(/--ph-portal-inner-depth:\s*#0c0d11;/g) ?? []).length).toBe(2);
    expect(splashRunnerSrc).not.toContain('#262A36');
    expect(splashRunnerSrc).toContain("hole: '#000000'");
    expect(splashRunnerSrc).toContain("depth: '#0c0d11'");

    // Render CompactBlackholePortal and verify live drag slit + tap ring use neutral obsidian tokens (0 amber)
    const view = render(CompactBlackholePortal, {
      activeTab: 'bots',
      activeProjectIndex: 0,
      projectCount: 3,
      mascotBotId: 11,
      mascotName: 'Alpha',
      mascotAvatarJson: null,
      busyBots: 0,
      onTap: () => undefined,
      onSwipeProject: () => undefined,
      onLongPressStart: () => undefined,
      onLongPressEnd: () => undefined,
    });
    const btn = screen.getByTestId('phone-nav-master');
    await fireEvent.pointerDown(btn, { pointerId: 1, clientX: 200, clientY: 800 });
    await fireEvent.pointerMove(btn, { pointerId: 1, clientX: 180, clientY: 800 });
    const leftSlit = screen.getByTestId('phone-portal-slit-left');
    expect(leftSlit.getAttribute('fill')).toBe('url(#bf-portal-obsidian)');
    expect(view.container.innerHTML).not.toContain('ph-amber-text');
    view.unmount();

    // Verify boot_splash_runner paints radial obsidian gradient with #000000 -> #0c0d11 stops
    const stops: Array<[number, string]> = [];
    const fakeGrad = { addColorStop: vi.fn((off: number, col: string) => stops.push([off, col])) };
    const fakeCtx = {
      save: vi.fn(), restore: vi.fn(), clearRect: vi.fn(), fillRect: vi.fn(),
      beginPath: vi.fn(), closePath: vi.fn(), ellipse: vi.fn(), arc: vi.fn(),
      rect: vi.fn(), roundRect: vi.fn(), clip: vi.fn(), fill: vi.fn(), stroke: vi.fn(),
      translate: vi.fn(), rotate: vi.fn(), scale: vi.fn(), drawImage: vi.fn(),
      fillText: vi.fn(), setTransform: vi.fn(),
      createRadialGradient: vi.fn(() => fakeGrad),
      globalAlpha: 1, fillStyle: '', strokeStyle: '', lineWidth: 1, shadowColor: '', shadowBlur: 0,
      font: '', textAlign: 'center', textBaseline: 'middle',
    } as unknown as CanvasRenderingContext2D;

    const splash = document.createElement('div');
    splash.id = 'bf-boot-splash';
    const canvas = document.createElement('canvas');
    canvas.id = 'bf-boot-canvas';
    vi.spyOn(canvas, 'getContext').mockReturnValue(fakeCtx);
    splash.appendChild(canvas);
    document.body.appendChild(splash);

    const rafQueue: FrameRequestCallback[] = [];
    vi.spyOn(window, 'requestAnimationFrame').mockImplementation((cb) => {
      rafQueue.push(cb);
      return rafQueue.length;
    });
    vi.spyOn(window, 'cancelAnimationFrame').mockImplementation(() => undefined);

    const handle = mountBootSplashRunner(document);
    expect(handle).not.toBeNull();
    // Advance frames so left portal opens and invokes drawSlit -> createRadialGradient
    for (let ts = 16; ts <= 240 && rafQueue.length > 0; ts += 32) {
      const cb = rafQueue.shift()!;
      cb(ts);
    }
    expect(stops.some(([, col]) => col === '#000000')).toBe(true);
    expect(stops.some(([, col]) => col === '#0c0d11')).toBe(true);
    handle?.destroy(true);
  });

  it('V-T4-FE-03 (T4-ISS-03) & BF-902: scopes iPad portrait scale/sharpness/contrast and bottom safe-area CSS without phone/desktop regression', () => {
    const shellCss = readUi('src/shells/compact/compact_shell.css');
    const chatCss = readUi('src/shells/compact/compact_chat.css');
    const tokensCss = readUi('src/styles/tokens.css');

    // iPad portrait scale convergence
    expect(shellCss).toMatch(/html\[data-host-platform='ipad'\]\s+\.bf-phone-shell\s*\{[\s\S]*--ph-chat-body-fs:\s*13\.5px;/);
    expect(shellCss).toMatch(/html\[data-host-platform='ipad'\]\s+\.bf-phone-shell\s*\{[\s\S]*--ph-cap-input-fs:\s*14px;/);
    expect(shellCss).toMatch(/html\[data-host-platform='ipad'\]\s+\.bf-phone-shell\s*\{[\s\S]*--ph-dock-h:\s*54px;/);
    expect(chatCss).toMatch(/html\[data-host-platform='ipad'\]\s+\.ph-cap-input\s*\{[\s\S]*font-size:\s*var\(--ph-cap-input-fs,\s*14\.5px\);/);

    // iPad crisp font smoothing & matte contrast tokens
    expect(tokensCss).toMatch(/html\[data-host-platform='ipad'\][\s\S]*text-rendering:\s*optimizeLegibility;[\s\S]*-webkit-font-smoothing:\s*auto;/);
    expect(tokensCss).toContain('--ph-text-2: #3f4552;');
    expect(tokensCss).toContain('--ph-text-muted: #5f6675;');
    expect(tokensCss).toContain('--ph-text-muted: #9ca3b2;');

    // BF-1109 safe-bottom Dock (.ph-dock-host solely in compact_chrome.css -> 0 CSS collision) & tight Android/HarmonyOS clearance
    const chromeCss = readUi('src/shells/compact/compact_chrome.css');
    expect(chromeCss).toMatch(/\.ph-dock-host\s*\{[\s\S]*max\(env\(safe-area-inset-bottom,\s*0px\),\s*var\(--bf-safe-bottom,\s*0px\)\)/);
    expect(chromeCss).toMatch(/html\[data-host-platform='android'\]\s+\.ph-dock-host[\s\S]*max\(8px,\s*calc\(max\(env\(safe-area-inset-bottom,\s*0px\),\s*var\(--bf-safe-bottom,\s*0px\)\)\s*-\s*4px\)\)/);
    expect(shellCss.replace(/\/\*[\s\S]*?\*\//g, '')).not.toMatch(/backdrop-filter\s*:/i);
  });

  it('V-T4-FE-13 (T4-ISS-15): aligns TurnTraceRow flush with message left edge on both Mobile (compact) and Desktop', () => {
    const traceSrc = readUi('src/components/chat/TurnTraceRow.svelte');
    expect(traceSrc).toMatch(/\.bf-tt-wrap\.is-compact\s*\{[^}]*max-width:\s*100%;[^}]*margin:\s*2px 0;[^}]*padding:\s*2px 0;/s);
    expect(traceSrc).toMatch(/\.bf-tt-row\s*\{[^}]*padding:\s*3px 8px 3px 0;/s);
    expect(traceSrc).toMatch(/\.bf-tt-detail\s*\{[^}]*margin-left:\s*3px;/s);

    const traceMsg = {
      id: 7701,
      key: 'trace-7701',
      convId: 10,
      convSeq: 1,
      senderRole: 'assistant' as const,
      senderName: 'Bot',
      content: '',
      status: 'SENT' as const,
      msgKind: 'turn_trace',
      isTurnTrace: true,
      traceStepCount: 3,
      createdAtMs: Date.now(),
    };

    // Desktop default (compact=false)
    const wideView = render(TurnTraceRow, { msg: traceMsg });
    expect(screen.getByTestId('msg-turn-trace-7701').classList.contains('is-compact')).toBe(false);
    wideView.unmount();

    // Compact via CompactMessageRow passes compact={true}
    const compactView = render(CompactMessageRow, {
      msg: traceMsg,
      idx: 0,
      convId: 10,
      projId: 1,
      resolvedBotId: 5,
      perspective: 'dialog',
      onOpenPreviewUrl: () => undefined,
      onQuote: () => undefined,
      onRetry: () => undefined,
    });
    expect(screen.getByTestId('msg-turn-trace-7701').classList.contains('is-compact')).toBe(true);
    compactView.unmount();
  });

  it('V-T4-FE-14 (T4-ISS-16): converges perspective menu to 2 canonical options, defaults to compact icon, expands for exact 1600ms, and dismisses cleanly', async () => {
    vi.useFakeTimers();
    expect(PERSPECTIVE_LABEL_REVEAL_MS).toBe(1600);
    expect(PHONE_CHAT_PERSPECTIVES.map((o) => o.id)).toEqual(['dialog', 'bot']);
    expect(getPhonePerspectiveLabel('dialog', false)).toBe('对话视角');
    expect(getPhonePerspectiveLabel('dialog', true)).toBe('Dialog');
    expect(getPhonePerspectiveLabel('bot', false)).toBe('Bot 视角');
    expect(getPhonePerspectiveLabel('bot', true)).toBe('Bot View');
    // BF-1093: dead chat_only / process_tools strings completely uprooted from shells/compact
    const perspSrc = readUi('src/shells/compact/compact_chat_perspective.ts');
    expect(perspSrc).not.toContain('chat_only');
    expect(perspSrc).not.toContain('process_tools');

    const headerSrc = readUi('src/shells/compact/CompactChatHeader.svelte');
    const chatCss = readUi('src/shells/compact/compact_chat.css');
    expect(headerSrc).not.toMatch(/\bsetInterval\s*\(/);
    expect(headerSrc).not.toContain('phone-chat-perspective-btn');
    expect(headerSrc).not.toContain('ph-perspective-label');
    expect(chatCss).not.toContain('.ph-perspective-label');
    expect(chatCss).not.toContain('.ph-perspective-btn');

    let currentPerspective: PhoneChatPerspectiveId = 'dialog';
    const onSelectPerspective = vi.fn((next: PhoneChatPerspectiveId) => {
      currentPerspective = next;
    });

    const view = render(CompactChatHeader, {
      convId: 101,
      projId: 1,
      resolvedBotId: 11,
      convTitle: 'Alpha',
      isStreaming: false,
      perspective: currentPerspective,
      onBack: () => undefined,
      onOpenBotSpace: () => undefined,
      onSelectPerspective,
    });

    // BF-993: ONLY 1 unified top-right button (0 duplicate phone-chat-perspective-btn)
    const rightGroup = view.container.querySelector('.ph-chat-header-right');
    expect(rightGroup?.querySelectorAll('button')).toHaveLength(1);
    expect(screen.queryByTestId('phone-chat-perspective-btn')).toBeNull();
    const btn = screen.getByTestId('chat-conv-switcher-btn');
    expect(btn.classList.contains('is-compact')).toBe(true);
    expect(screen.queryByTestId('chat-conv-switcher-menu')).toBeNull();
    expect(screen.queryByTestId('phone-chat-perspective-menu')).toBeNull();

    // 1) Tap opens unified menu with top segmented 2-option perspective section & outside click dismisses
    await fireEvent.click(btn);
    expect(screen.getByTestId('chat-conv-switcher-menu')).toBeTruthy();
    expect(screen.getByTestId('phone-chat-perspective-menu')).toBeTruthy();
    expect(screen.getByTestId('phone-perspective-opt-dialog')).toBeTruthy();
    expect(screen.getByTestId('phone-perspective-opt-bot')).toBeTruthy();
    expect(screen.queryByTestId('phone-perspective-opt-chat_only')).toBeNull();
    expect(screen.queryByTestId('phone-perspective-opt-process_tools')).toBeNull();

    await fireEvent.pointerDown(document.body);
    await tick();
    expect(screen.queryByTestId('chat-conv-switcher-menu')).toBeNull();

    // 2) Instant 0ms switching dialog <-> bot via unified button/menu (0 click lock, 0 timer)
    await fireEvent.click(btn);
    await fireEvent.click(screen.getByTestId('phone-perspective-opt-bot'));
    expect(onSelectPerspective).toHaveBeenCalledWith('bot');
    expect(screen.queryByTestId('chat-conv-switcher-menu')).toBeNull();

    await view.rerender({
      convId: 101,
      projId: 1,
      resolvedBotId: 11,
      convTitle: 'Alpha',
      isStreaming: false,
      perspective: 'bot',
      onBack: () => undefined,
      onOpenBotSpace: () => undefined,
      onSelectPerspective,
    });
    expect(btn.classList.contains('is-bot-view')).toBe(true);
    expect(btn.classList.contains('is-icon-only')).toBe(true);
    expect(btn.textContent?.trim()).toBe('');
    expect(btn.getAttribute('aria-label')).toContain('Bot 视角');

    await fireEvent.click(btn);
    expect(screen.getByTestId('phone-chat-perspective-menu')).toBeTruthy();
    await fireEvent.click(screen.getByTestId('phone-perspective-opt-dialog'));
    expect(onSelectPerspective).toHaveBeenCalledWith('dialog');
    expect(screen.queryByTestId('chat-conv-switcher-menu')).toBeNull();
    view.unmount();
  });

  it('Boss Urgent Item 6 + BF-993: CompactChatView defers uncached bot loadHistory asynchronously (0 sync freeze) and switches BOTH perspective & conv from 1 unified top-right menu', async () => {
    vi.useFakeTimers();
    const bot = {
      id: 21, projId: 3, name: 'CoreBot', role: 'worker', vendor: 'gemini',
      status: 'idle', archived: false, dmConvId: 301,
    } as never;
    const peerBot = {
      id: 22, projId: 3, name: 'ReviewBot', role: 'qa', vendor: 'codex',
      status: 'idle', archived: false, dmConvId: 303,
    } as never;
    workspaceStore.projects = [{ id: 3, projUid: 'p3', name: 'P3', rootDir: '/tmp/p3', archived: false, managerBotId: 21 } as never];
    workspaceStore.bots = [bot, peerBot];
    chatStore.conversations = [
      { id: 301, projId: 3, title: '主单聊', isGroup: false, memberBotIds: [21], updatedAtMs: 2000 } as never,
      { id: 302, projId: 3, title: '需求群', isGroup: true, memberBotIds: [21, 22], updatedAtMs: 3000 } as never,
    ];
    routerStore.projId = 3;
    routerStore.convId = 301;
    routerStore.selectedBotId = 21;

    const loadSpy = vi.spyOn(chatStore, 'loadHistory').mockResolvedValue(undefined as never);
    vi.spyOn(chatStore, 'hasCachedHistory').mockImplementation((id) => id === 301);

    const view = render(CompactChatView, {
      convId: 301,
      projId: 3,
      botId: 21,
      onBack: () => undefined,
      onOpenBotSpace: () => undefined,
      onOpenPreviewUrl: () => undefined,
    });
    loadSpy.mockClear();

    // BF-993: Strictly 1 unified button in top-right header
    const rightGroup = view.container.querySelector('.ph-chat-header-right');
    expect(rightGroup?.querySelectorAll('button')).toHaveLength(1);
    expect(screen.queryByTestId('phone-chat-perspective-btn')).toBeNull();
    const swBtn = screen.getByTestId('chat-conv-switcher-btn');
    expect(swBtn.classList.contains('is-compact')).toBe(true);
    expect(swBtn.classList.contains('is-icon-only')).toBe(true);
    expect(swBtn.textContent?.trim()).toBe('');
    expect(swBtn.getAttribute('aria-label')).toContain('会话');

    // 1) Switching to 'bot' perspective from unified menu MUST NOT synchronously fire loadHistory for uncached conv 302 on click tick
    await fireEvent.click(swBtn);
    const swMenu = screen.getByTestId('chat-conv-switcher-menu');
    expect(swMenu.classList.contains('is-compact')).toBe(true);
    expect(screen.getByTestId('phone-chat-perspective-menu')).toBeTruthy();
    expect(screen.getByTestId('chat-conv-item-302')).toBeTruthy();
    await fireEvent.click(screen.getByTestId('phone-perspective-opt-bot'));
    expect(loadSpy).not.toHaveBeenCalledWith(302, expect.anything());
    await vi.advanceTimersByTimeAsync(1);
    expect(loadSpy.mock.calls.some((args) => args[0] === 302)).toBe(true);
    expect(screen.getByTestId('phone-chat-view').getAttribute('data-perspective')).toBe('bot');
    expect(swBtn.classList.contains('is-bot-view')).toBe(true);
    expect(swBtn.getAttribute('aria-label')).toContain('Bot 视角');

    // 2) BF-1093: Switching conv from the exact same unified menu enters canonical 'session' perspective (matching Landscape ChatPane) and closes menu
    await fireEvent.click(swBtn);
    await fireEvent.click(screen.getByTestId('chat-conv-item-302'));
    expect(routerStore.convId).toBe(301);
    expect(screen.getByTestId('phone-chat-view').getAttribute('data-perspective')).toBe('session');
    expect(screen.queryByTestId('chat-conv-switcher-menu')).toBeNull();
    view.unmount();
  });
});
