// @vitest-environment jsdom
import fs from 'node:fs';
import path from 'node:path';
import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { ROLE_TIER } from '@botflow/core/protocol';
import { accountStore } from '../bindings/account.svelte';
import { chatStore } from '../bindings/chat.svelte';
import { clusterStore } from '../bindings/cluster.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import { routerStore } from '../bindings/router.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { normalizeBot } from '../bindings/workspace_normalizers';
import { attachTouchPullRefresh, PULL_THRESHOLD_PX, type PullRefreshPhase } from '../components/common/touch_pull_refresh';
import PullRefreshIndicator from '../components/common/PullRefreshIndicator.svelte';
import AccountLoginModal from '../components/modals/AccountLoginModal.svelte';
import CompactChatView from '../shells/compact/CompactChatView.svelte';
import CompactDeviceDetailSheet from '../shells/compact/CompactDeviceDetailSheet.svelte';
import CompactLeftDrawer from '../shells/compact/CompactLeftDrawer.svelte';
import CompactSubpageSheet from '../shells/compact/CompactSubpageSheet.svelte';
import { mockHostBridge, mockRpcTransport, resetTestHarness } from './test_harness';

function makeTouchEvent(type: string, clientX: number, clientY: number): Event {
  const ev = new Event(type, { bubbles: true, cancelable: true });
  const touch = { clientX, clientY };
  Object.defineProperty(ev, 'touches', { value: type === 'touchend' || type === 'touchcancel' ? [] : [touch] });
  Object.defineProperty(ev, 'changedTouches', { value: [touch] });
  return ev;
}

describe('Build-9 Carriage C: BF-1086, BF-1088, BF-1089, BF-1091, BF-1093', () => {
  beforeEach(() => {
    cleanup();
    resetTestHarness();
    prefsStore.setLang('zh-CN');
    mockHostBridge(null);
    mockRpcTransport(null);
  });

  afterEach(() => {
    cleanup();
    prefsStore.setLang('zh-CN');
    mockHostBridge(null);
    mockRpcTransport(null);
    vi.restoreAllMocks();
  });

  it('BF-1086 & BF-1093: CompactChatHeader omits duplicate host pill; Portrait unifies session/anchorBot/dm_bot peer/retired transcript/hydration with Landscape & uproots chat_only/process_tools', async () => {
    const rpcCalls: Array<{ method: string; params: Record<string, unknown> }> = [];
    const decoder = new TextDecoder();
    mockRpcTransport(async (req) => {
      const parsed = req.bodyBytes.length > 0 ? (JSON.parse(decoder.decode(req.bodyBytes)) as { params?: Record<string, unknown> }) : {};
      rpcCalls.push({ method: req.method, params: parsed.params ?? {} });
      if (req.method === 'chat.conv.create') {
        return {
          ok: true,
          result: {
            conv: {
              id: 777,
              proj_id: 1,
              title: 'Alpha ↔ Beta',
              kind: 'dm_bot',
              is_group: false,
              member_bot_ids: [101, 102],
            },
          },
        };
      }
      if (req.method === 'chat.bot.retired.list') {
        return {
          ok: true,
          result: {
            items: [
              {
                id: 909,
                proj_id: 1,
                name: 'RetiredHelper',
                vendor: 'agy',
                role: 'worker',
                dm_conv_id: 990,
                retired_ms: Date.now() - 120_000,
              },
            ],
          },
        };
      }
      if (req.method === 'chat.bot_timeline.list') {
        return { ok: true, result: { items: [], has_more: false, conv_meta: {} } };
      }
      return { ok: true, result: { items: [], has_more: false, convs: [] } };
    });

    workspaceStore.projects = [
      { id: 1, projUid: 'p1', name: 'P1', description: '', workspacePath: '/w', archived: false, managerBotId: 101, stages: [], homeModulesOrder: [] },
    ];
    workspaceStore.bots = [
      normalizeBot({ id: 101, proj_id: 1, name: 'Alpha', vendor: 'agy', dm_conv_id: 501, bot_uid: 'b-101' }),
      normalizeBot({ id: 102, proj_id: 1, name: 'Beta', vendor: 'codex', dm_conv_id: 502, bot_uid: 'b-102' }),
    ];
    chatStore.conversations = [
      { id: 501, projId: 1, title: 'Alpha', kind: 'dm_human', isGroup: false, dissolved: false, memberBotIds: [101], lastMsgMs: 2000 },
      { id: 503, projId: 1, title: 'Alpha ↔ Beta', kind: 'dm_bot', isGroup: false, dissolved: false, memberBotIds: [101, 102], lastMsgMs: 3000 },
      { id: 990, projId: 1, title: 'RetiredHelper', kind: 'dm_bot', isGroup: false, dissolved: false, memberBotIds: [101, 909], lastMsgMs: 1000 },
    ];
    routerStore.projId = 1;
    routerStore.convId = 501;
    routerStore.selectedBotId = 101;

    const view = render(CompactChatView, {
      convId: 501,
      projId: 1,
      botId: 101,
      onBack: vi.fn(),
      onOpenBotSpace: vi.fn(),
      onOpenPreviewUrl: vi.fn(),
    });
    await tick();

    // BF-1086: duplicate header host pill is gone
    expect(screen.queryByTestId('phone-chat-host-pill')).toBeNull();
    expect(screen.queryByTestId('phone-chat-exec-device-popover')).toBeNull();

    // BF-1093: Switch to Bot View -> triggers canonical launchBotPerspectiveHydration (chat.bot_timeline.list)
    await fireEvent.click(screen.getByTestId('chat-conv-switcher-btn'));
    await fireEvent.click(screen.getByTestId('phone-perspective-opt-bot'));
    await waitFor(() => {
      expect(screen.getByTestId('phone-chat-view').getAttribute('data-perspective')).toBe('bot');
      expect(rpcCalls.some((c) => c.method === 'chat.bot_timeline.list')).toBe(true);
    });

    // BF-1093: Select a session from switcher -> enters 'session' perspective with active highlight (NOT jumping router convId)
    await fireEvent.click(screen.getByTestId('chat-conv-switcher-btn'));
    await fireEvent.click(screen.getByTestId('chat-conv-item-503'));
    await tick();
    expect(screen.getByTestId('phone-chat-view').getAttribute('data-perspective')).toBe('session');
    expect(routerStore.convId).toBe(501);
    await fireEvent.click(screen.getByTestId('chat-conv-switcher-btn'));
    expect(screen.getByTestId('chat-conv-item-503').classList.contains('is-cur')).toBe(true);

    // BF-1093: New Direct Chat with peer Beta opens canonical dm_bot (503) in 'session' perspective (NOT human DM 502!)
    await fireEvent.click(screen.getByTestId('chat-conv-new-direct'));
    await fireEvent.click(screen.getByTestId('chat-direct-peer-102'));
    await waitFor(() => {
      expect(screen.getByTestId('phone-chat-view').getAttribute('data-perspective')).toBe('session');
      expect(routerStore.convId).toBe(501);
    });

    // BF-1093: Select retired worker -> enters read-only retired transcript view (RetiredWorkerBanner shown, NOT jumping to human DM!)
    await fireEvent.click(screen.getByTestId('chat-conv-switcher-btn'));
    await fireEvent.click(screen.getByTestId('chat-conv-retired-toggle'));
    const retiredItem = await screen.findByTestId('chat-conv-retired-item-909');
    await fireEvent.click(retiredItem);
    await waitFor(() => {
      expect(screen.getByTestId('phone-chat-view').getAttribute('data-perspective')).toBe('session');
      expect(screen.getByTestId('chat-retired-worker-banner')).toBeTruthy();
      expect(routerStore.convId).toBe(501);
    });

    // Static check: 0 chat_only / process_tools strings in shells/compact/ & BF-1098 no border-bottom on .ph-chat-header
    const perspFile = fs.readFileSync(path.resolve(__dirname, '../shells/compact/compact_chat_perspective.ts'), 'utf8');
    expect(perspFile).not.toContain('chat_only');
    expect(perspFile).not.toContain('process_tools');
    const chatCss = fs.readFileSync(path.resolve(__dirname, '../shells/compact/compact_chat.css'), 'utf8');
    const headerBlock = chatCss.match(/\.ph-chat-header\s*\{[^}]*\}/)?.[0] ?? '';
    expect(headerBlock).toBeTruthy();
    expect(headerBlock).not.toMatch(/border-bottom\s*:/);
    view.unmount();
  });

  it('BF-1088: Strictly portrait-only 2-detent drag-up-to-fullscreen + 1-tap expand/collapse + reset on CompactDeviceDetailSheet & CompactSubpageSheet', async () => {
    const hapticSpy = vi.fn(async () => ({ ok: true }));
    mockHostBridge({ hostPlatform: 'ios', isControlOnly: true, triggerHaptic: hapticSpy });

    const onCloseDev = vi.fn();
    const node = {
      deviceId: 'dev-mac', name: 'Mac Mini', osLabel: 'macOS', online: true, isPrimary: true, isLocal: false,
      rttMs: 6, deviceFormFactor: 'desktop' as const, roleTier: ROLE_TIER.WORKSTATION, harnessCaps: {}, remoteControlAllowed: true,
    };
    const devView = render(CompactDeviceDetailSheet, {
      props: { node, botCount: 2, onClose: onCloseDev, onOpenRemoteDesk: vi.fn(), onRequestSetPrimary: vi.fn() },
    });
    const card = screen.getByTestId('phone-device-detail-sheet').querySelector('.ph-sheet-card')!;
    const handle = screen.getByTestId('phone-device-detail-drag-handle');
    expect(card.getAttribute('data-detent')).toBe('default');

    // Drag UP -> snaps to fullscreen
    handle.dispatchEvent(makeTouchEvent('touchstart', 180, 400));
    handle.dispatchEvent(makeTouchEvent('touchmove', 180, 310));
    handle.dispatchEvent(makeTouchEvent('touchend', 180, 310));
    await tick();
    expect(card.getAttribute('data-detent')).toBe('full');
    expect(card.classList.contains('is-fullscreen')).toBe(true);
    expect(onCloseDev).not.toHaveBeenCalled();

    // Drag DOWN from fullscreen -> snaps back to default (does NOT dismiss!)
    handle.dispatchEvent(makeTouchEvent('touchstart', 180, 100));
    handle.dispatchEvent(makeTouchEvent('touchmove', 180, 190));
    handle.dispatchEvent(makeTouchEvent('touchend', 180, 190));
    await tick();
    expect(card.getAttribute('data-detent')).toBe('default');
    expect(onCloseDev).not.toHaveBeenCalled();

    // 1-tap header fullscreen toggle button expands & collapses cleanly (bilingual EN/ZH)
    const fsBtn = screen.getByTestId('phone-device-detail-fullscreen-btn');
    await fireEvent.click(fsBtn);
    await tick();
    expect(card.getAttribute('data-detent')).toBe('full');
    prefsStore.setLang('en-US');
    await tick();
    expect(fsBtn.getAttribute('aria-label')).toBe('Collapse Fullscreen');
    await fireEvent.click(fsBtn);
    await tick();
    expect(card.getAttribute('data-detent')).toBe('default');
    expect(fsBtn.getAttribute('aria-label')).toBe('Expand to Fullscreen');

    // Drag DOWN from default -> dismisses; reopen SAME node -> detent resets cleanly to default (QA R1 P2-1)
    await fireEvent.click(fsBtn);
    await tick();
    expect(card.getAttribute('data-detent')).toBe('full');
    await devView.rerender({ node: null, botCount: 2, onClose: onCloseDev, onOpenRemoteDesk: vi.fn(), onRequestSetPrimary: vi.fn() });
    await tick();
    await devView.rerender({ node, botCount: 2, onClose: onCloseDev, onOpenRemoteDesk: vi.fn(), onRequestSetPrimary: vi.fn() });
    await tick();
    const reopenedCard = screen.getByTestId('phone-device-detail-sheet').querySelector('.ph-sheet-card')!;
    const reopenedHandle = screen.getByTestId('phone-device-detail-drag-handle');
    expect(reopenedCard.getAttribute('data-detent')).toBe('default');

    reopenedHandle.dispatchEvent(makeTouchEvent('touchstart', 180, 300));
    reopenedHandle.dispatchEvent(makeTouchEvent('touchmove', 180, 420));
    reopenedHandle.dispatchEvent(makeTouchEvent('touchend', 180, 420));
    await tick();
    expect(onCloseDev).toHaveBeenCalledTimes(1);
    devView.unmount();

    // CompactSubpageSheet 2-detent drag + 1-tap expand/collapse + reset on page switch & close/reopen same page (QA R1 P2-1)
    prefsStore.setLang('zh-CN');
    const onCloseSub = vi.fn();
    const subView = render(CompactSubpageSheet, {
      props: { page: 'prefs', projId: 1, onClose: onCloseSub },
    });
    const subSheet = screen.getByTestId('phone-subpage-prefs');
    const subHandle = screen.getByTestId('phone-subpage-drag-handle');
    expect(subSheet.getAttribute('data-detent')).toBe('default');

    subHandle.dispatchEvent(makeTouchEvent('touchstart', 180, 300));
    subHandle.dispatchEvent(makeTouchEvent('touchmove', 180, 210));
    subHandle.dispatchEvent(makeTouchEvent('touchend', 180, 210));
    await tick();
    expect(subSheet.getAttribute('data-detent')).toBe('full');

    await fireEvent.click(screen.getByTestId('phone-subpage-fullscreen-btn'));
    await tick();
    expect(subSheet.getAttribute('data-detent')).toBe('default');

    // Expand then close & reopen SAME page -> resets to default (QA R1 P2-1)
    await fireEvent.click(screen.getByTestId('phone-subpage-fullscreen-btn'));
    await tick();
    expect(subSheet.getAttribute('data-detent')).toBe('full');
    await subView.rerender({ page: null, projId: 1, onClose: onCloseSub });
    await tick();
    await subView.rerender({ page: 'prefs', projId: 1, onClose: onCloseSub });
    await tick();
    expect(screen.getByTestId('phone-subpage-prefs').getAttribute('data-detent')).toBe('default');

    // Expand then switch page -> resets to default
    await fireEvent.click(screen.getByTestId('phone-subpage-fullscreen-btn'));
    await tick();
    expect(screen.getByTestId('phone-subpage-prefs').getAttribute('data-detent')).toBe('full');
    await subView.rerender({ page: 'security', projId: 1, onClose: onCloseSub });
    await tick();
    expect(screen.getByTestId('phone-subpage-security').getAttribute('data-detent')).toBe('default');
    subView.unmount();

    // QA R1 P1-1: animation-fill-mode MUST be backwards (NOT both/forwards) so inline drag transform is never overridden
    const subpageSrc = fs.readFileSync(path.resolve(__dirname, '../shells/compact/CompactSubpageSheet.svelte'), 'utf8');
    expect(subpageSrc).toMatch(/\.ph-subpage\s*\{\s*animation:\s*ph-subpage-in\s+220ms[^;}]*backwards;/);
    expect(subpageSrc).not.toMatch(/\.ph-subpage\s*\{\s*animation:\s*ph-subpage-in[^;}]*(both|forwards)/);
    const detentCss = fs.readFileSync(path.resolve(__dirname, '../shells/compact/compact_sheet_detent.css'), 'utf8');
    expect(detentCss).toMatch(/\.ph-sheet-detent\.is-card\s*\{[^}]*animation-fill-mode:\s*backwards;/);
    // QA R1 P2-2: unused .ph-chat-host-pill CSS rule uprooted
    const chatCss = fs.readFileSync(path.resolve(__dirname, '../shells/compact/compact_chat.css'), 'utf8');
    expect(chatCss).not.toContain('.ph-chat-host-pill');
  });

  it('BF-1089 / BF-1163: touch_pull_refresh fires strictly 1 crisp light haptic at armed threshold (0 release/complete buzzes; silent no-op if unsupported) & PullRefreshIndicator renders progressive SVG arc + GPU spring', async () => {
    const haptics: string[] = [];
    mockHostBridge({
      hostPlatform: 'ios',
      isControlOnly: true,
      triggerHaptic: vi.fn(async (style: string) => {
        haptics.push(style);
        return { ok: true };
      }),
    });

    const el = document.createElement('div');
    document.body.appendChild(el);
    let resolveRefresh!: () => void;
    const states: Array<{ phase: PullRefreshPhase; px: number }> = [];
    const detach = attachTouchPullRefresh(el, {
      enabled: () => true,
      onRefresh: () => new Promise<void>((r) => { resolveRefresh = r; }),
      onStateChange: (phase, pullPx) => states.push({ phase, px: pullPx }),
    });

    // Pull past armed threshold TWICE in same gesture -> single crisp 'light' haptic fires exactly ONCE
    el.dispatchEvent(makeTouchEvent('touchstart', 100, 100));
    el.dispatchEvent(makeTouchEvent('touchmove', 100, 160)); // pulling
    el.dispatchEvent(makeTouchEvent('touchmove', 100, 260)); // armed #1
    el.dispatchEvent(makeTouchEvent('touchmove', 100, 280)); // armed #2 (no double-fire!)
    expect(haptics).toEqual(['light']);

    // Release -> refreshing transitions with ZERO extra haptic
    el.dispatchEvent(makeTouchEvent('touchend', 100, 280));
    expect(haptics).toEqual(['light']);

    // Complete -> returns to idle with strictly 1 haptic total across entire lifecycle
    await tick();
    resolveRefresh();
    await waitFor(() => expect(states[states.length - 1]?.phase).toBe('idle'));
    expect(haptics).toEqual(['light']);
    detach();
    el.remove();

    // Unsupported/rejecting haptic bridge -> silent no-op, never throws
    mockHostBridge({
      hostPlatform: 'android',
      triggerHaptic: vi.fn(async () => Promise.reject(new Error('NO_HAPTIC'))),
    });
    const el2 = document.createElement('div');
    const detach2 = attachTouchPullRefresh(el2, { enabled: () => true, onRefresh: async () => {}, onStateChange: () => {} });
    el2.dispatchEvent(makeTouchEvent('touchstart', 50, 50));
    el2.dispatchEvent(makeTouchEvent('touchmove', 50, 220));
    el2.dispatchEvent(makeTouchEvent('touchend', 50, 220));
    await tick();
    detach2();

    // PullRefreshIndicator progressive SVG arc & GPU spinner
    const ind = render(PullRefreshIndicator, { props: { phase: 'pulling', pullPx: PULL_THRESHOLD_PX / 2, testId: 'ptr-test' } });
    expect(screen.getByTestId('ptr-test').getAttribute('data-progress')).toBe('50');
    expect(screen.getByTestId('ptr-test-ring').querySelector('.bf-ptr-arc')).toBeTruthy();
    await ind.rerender({ phase: 'refreshing', pullPx: 36, testId: 'ptr-test' });
    expect(screen.getByTestId('ptr-test').querySelector('.bf-ptr-ico.is-spin')).toBeTruthy();
    ind.unmount();
  });

  it('BF-1091: CompactLeftDrawer removes phone-drawer-nav-pair; AccountLoginModal renders prominent bilingual QR pair CTA opening pair guide', async () => {
    mockHostBridge({ hostPlatform: 'ios', isControlOnly: true });
    accountStore.enrolled = true;
    accountStore.accountName = 'BossAccount';
    clusterStore.nodes = [];
    const openPairSpy = vi.spyOn(routerStore, 'openPairGuide').mockImplementation(() => undefined);

    const drawer = render(CompactLeftDrawer, {
      props: { open: true, onClose: vi.fn(), onOpenSubpage: vi.fn() },
    });
    expect(screen.queryByTestId('phone-drawer-nav-pair')).toBeNull();
    drawer.unmount();

    const onCloseModal = vi.fn();
    const modal = render(AccountLoginModal, { props: { open: true, onClose: onCloseModal } });
    const qrCta = screen.getByTestId('account-modal-qr-pair-cta');
    expect(qrCta.textContent).toContain('扫码配对');
    expect(qrCta.querySelector('svg')).toBeTruthy();

    prefsStore.setLang('en-US');
    await tick();
    expect(qrCta.textContent).toContain('Scan QR to Pair');
    expect(screen.getByTestId('account-modal-tab-add').textContent).toContain('Scan QR to Pair');

    await fireEvent.click(qrCta);
    expect(onCloseModal).toHaveBeenCalledTimes(1);
    expect(openPairSpy).toHaveBeenCalledTimes(1);
    modal.unmount();
  });
});
