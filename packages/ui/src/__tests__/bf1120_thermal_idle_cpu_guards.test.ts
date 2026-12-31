// @vitest-environment jsdom
import { readFileSync } from 'node:fs';
import { resolve } from 'node:path';
import { cleanup, render } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { attachVisibilityLifecycle } from '../app/app_reconnect_hooks';
import { createUiClockDriver } from '../app/ui_clock_driver';
import BotAvatar from '../components/common/BotAvatar.svelte';
import { catalogStore } from '../bindings/catalog.svelte';
import { chatStore } from '../bindings/chat.svelte';
import { clusterStore } from '../bindings/cluster.svelte';
import { CONN_OFFLINE_STALE_MS, connStore } from '../bindings/conn.svelte';
import { draftsStore } from '../bindings/drafts.svelte';
import { minuteClock } from '../bindings/minute_clock.svelte';
import { presenceStore } from '../bindings/presence.svelte';
import { secondClock } from '../bindings/second_clock.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { tasksStore } from '../bindings/tasks.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import TurnProcessPanel from '../components/chat/TurnProcessPanel.svelte';
import CompactChatView from '../shells/compact/CompactChatView.svelte';
import { mockRpcTransport, resetTestHarness } from './test_harness';

function readUiSource(relPath: string): string {
  return readFileSync(resolve(process.cwd(), 'src', relPath), 'utf8');
}

describe('BF-1120 Thermal/Power Reduction: Idle CPU + WS Coalescing + Clock Guards', () => {
  beforeEach(() => {
    resetTestHarness();
    chatStore.resetForHostSwitch();
    streamStore.resetForHostSwitch();
    tasksStore.resetForHostSwitch();
    presenceStore.byBot = {};
    presenceStore.setDocumentHidden(false);
    tasksStore.setDocumentHidden(false);
    streamStore.setDocumentHidden(false);
    secondClock.setPowerHidden(false);
    secondClock.setLifecycleInactive(false);
    secondClock.attachDriver(null);
    minuteClock.attachDriver(null);
    connStore.dispose();
    document.documentElement.classList.remove('bf-lifecycle-inactive', 'bf-doc-hidden', 'bf-window-hidden', 'bf-conn-offline-stale');
    draftsStore.clear(111379);
    workspaceStore.projects = [
      {
        id: 1, projUid: 'proj-1', name: 'BotFlow', description: '', workspacePath: '/repo',
        managerBotId: 208, archived: false, sortOrder: 0, stages: [], homeModulesOrder: [],
      },
    ];
    workspaceStore.bots = [
      {
        id: 208, projId: 1, groupId: null, name: '小助理', role: '主控', vendor: 'agy',
        model: 'gemini-4-neon-high', reasoningTier: 'medium', permMode: 'default',
        isManager: true, dmConvId: 111379, sortOrder: 0, hidden: false, pinned: false,
        handoffSummary: '', execDeviceId: 'dev_ohos', bindEpoch: 1, extraDirs: [],
      },
    ];
    chatStore.conversations = [
      {
        id: 111379, convUid: 'c-111379', projId: 1, title: '小助理', kind: 'dm_human',
        isGroup: false, dissolved: false, unreadCount: 0, memberBotIds: [208], lastSeq: 2,
      },
    ];
    chatStore.messagesByConv = {
      111379: [
        {
          id: 5001, msgUid: 'mu-5001', convId: 111379, convSeq: 1, senderRole: 'user',
          senderName: '我', content: 'hi', status: 'SENT', queueState: 'SENT',
          msgStatus: 'done', createdAtMs: 1_700_000_000_000,
        },
      ],
    };
    clusterStore.status = {
      ...clusterStore.status,
      primaryDeviceId: 'dev_ohos',
      primaryDeviceName: 'dev_ohos',
    };
    catalogStore.byDeviceId = {};
  });

  afterEach(() => {
    cleanup();
    secondClock.setPowerHidden(false);
    secondClock.setLifecycleInactive(false);
    secondClock.attachDriver(null);
    minuteClock.attachDriver(null);
    connStore.dispose();
    document.documentElement.classList.remove('bf-lifecycle-inactive', 'bf-doc-hidden', 'bf-window-hidden', 'bf-conn-offline-stale');
    delete document.documentElement.dataset.hostPlatform;
    mockRpcTransport(null);
    vi.restoreAllMocks();
    vi.useRealTimers();
  });

  describe('Pillar 1: Zero unnecessary 1Hz secondClock subscriptions & mobile inactive clock pause', () => {
    it('CompactChatView keeps 0 secondClock subscribers when idle AND when isBotBusyOtherConv is true', async () => {
      presenceStore.ingestTopicBot({
        bot_id: 208, state_name: 'IDLE', active_conv_id: 0, active_turn_id: 0, presence_seq: 1, boot_epoch: 1,
      });
      render(CompactChatView, {
        props: {
          convId: 111379,
          projId: 1,
          onBack: vi.fn(),
          onOpenBotSpace: vi.fn(),
          onOpenPreviewUrl: vi.fn(),
        },
      });
      await tick();
      expect(secondClock.subscriberCount).toBe(0);

      // Bot becomes busy in another conversation (isBotBusyOtherConv === true, current conv idle)
      presenceStore.ingestTopicBot({
        bot_id: 208, state_name: 'THINKING', active_conv_id: 999999, active_turn_id: 77, presence_seq: 2, boot_epoch: 1,
      });
      await tick();
      expect(secondClock.subscriberCount).toBe(0);
    });

    it('TurnProcessPanel subscribes to secondClock ONLY while streaming and unsubscribes once settled', async () => {
      const view = render(TurnProcessPanel, {
        props: {
          status: 'done',
          reasoning: 'reasoning...',
          toolSteps: [],
          elapsedMs: 1200,
        },
      });
      await tick();
      expect(secondClock.subscriberCount).toBe(0);

      await view.rerender({
        status: 'streaming',
        reasoning: 'reasoning...',
        toolSteps: [],
        startedAt: Date.now() - 1000,
      });
      await tick();
      expect(secondClock.subscriberCount).toBe(1);

      await view.rerender({
        status: 'done',
        reasoning: 'reasoning...',
        toolSteps: [],
        elapsedMs: 2500,
      });
      await tick();
      expect(secondClock.subscriberCount).toBe(0);
    });

    it('ui_clock_driver pauses secondClock on bf-lifecycle-state inactive, resumes on resumed, and skips redundant 250ms timers', () => {
      vi.useFakeTimers();
      vi.setSystemTime(1_700_000_000_000);
      const driver = createUiClockDriver();
      driver.install({ autoStartMinuteClock: true });
      const setTimeoutSpy = vi.spyOn(globalThis, 'setTimeout');

      const unsub1 = secondClock.subscribe();
      const timeoutsAfterFirst = setTimeoutSpy.mock.calls.length;
      expect(timeoutsAfterFirst).toBeGreaterThan(0);

      // Adding a 2nd subscriber while clock is already running must NOT schedule another 250ms subsecond timer
      const unsub2 = secondClock.subscribe();
      expect(setTimeoutSpy.mock.calls.length).toBe(timeoutsAfterFirst);

      vi.advanceTimersByTime(1100);
      const beforeInactive = secondClock.nowMs;
      expect(beforeInactive).toBeGreaterThan(1_700_000_000_000);

      window.dispatchEvent(new CustomEvent('bf-lifecycle-state', { detail: { state: 'inactive' } }));
      vi.advanceTimersByTime(3500);
      expect(secondClock.nowMs).toBe(beforeInactive);

      window.dispatchEvent(new CustomEvent('bf-lifecycle-state', { detail: { state: 'resumed' } }));
      expect(secondClock.nowMs).toBeGreaterThan(beforeInactive);

      unsub1();
      unsub2();
      driver.dispose();
    });
  });

  describe('Pillar 2: Pause hidden/inactive animations while 100% preserving visible animations & Liquid Glass', () => {
    it('attachVisibilityLifecycle toggles html.bf-lifecycle-inactive without disconnecting WS or hiding document', () => {
      const fakeCoordinator = {
        getState: () => ({ phase: 'ready' }),
        onVisibilityResume: vi.fn(),
        onWindowFocus: vi.fn(),
        onNetworkOnline: vi.fn(),
      } as unknown as Parameters<typeof attachVisibilityLifecycle>[0]['coordinator'];
      const cleanupLifecycle = attachVisibilityLifecycle({
        coordinator: fakeCoordinator,
        onWindowHiddenChange: vi.fn(),
        onResumedFromHidden: vi.fn(),
        onDocHiddenChange: vi.fn(),
      });
      expect(document.documentElement.classList.contains('bf-lifecycle-inactive')).toBe(false);

      window.dispatchEvent(new CustomEvent('bf-lifecycle-state', { detail: { state: 'inactive' } }));
      expect(document.documentElement.classList.contains('bf-lifecycle-inactive')).toBe(true);
      expect(streamStore.isDocumentHidden).toBe(false);

      window.dispatchEvent(new CustomEvent('bf-lifecycle-state', { detail: { state: 'resumed' } }));
      expect(document.documentElement.classList.contains('bf-lifecycle-inactive')).toBe(false);

      cleanupLifecycle();
    });

    it('compact_shell.css and bot_avatar.css pause hidden/inactive tabs while preserving visible animations & Liquid Glass blur', () => {
      const shellCss = readUiSource('shells/compact/compact_shell.css');
      const chromeCss = readUiSource('shells/compact/compact_chrome.css');
      const avatarCss = readUiSource('components/common/bot_avatar.css');

      // Pause guards for hidden cached tabs & mobile inactive lifecycle
      expect(shellCss).toContain('.ph-tab-pane.is-hidden');
      expect(shellCss).toContain('html.bf-lifecycle-inactive');
      expect(shellCss).toContain('animation-play-state: paused');
      expect(avatarCss).toContain('.ph-tab-pane.is-hidden');
      expect(avatarCss).toContain('html.bf-lifecycle-inactive');

      // Visual preservation redline: Liquid Glass blur (compact_chrome.css) + visible active-bot animations 100% intact
      expect(shellCss).toContain("@import './compact_chrome.css'");
      expect(chromeCss).toContain('backdrop-filter:');
      expect(avatarCss).toContain('.bf-anim-busy');
      expect(avatarCss).toContain('.bf-anim-thinking');
      expect(avatarCss).toContain('.bf-anim-done');
      expect(avatarCss).toContain('@keyframes');
      expect(avatarCss).not.toMatch(/will-change\s*:/);
    });
  });

  describe('Pillar 3: WS Coalescing for presenceStore, tasksStore, and streamStore', () => {
    it('presenceStore.enqueueTopicBot coalesces burst TOPIC_BOT pushes into leading-edge + 1 rAF batch', () => {
      vi.useFakeTimers();
      vi.setSystemTime(1_700_000_010_000);
      const rafCallbacks: FrameRequestCallback[] = [];
      vi.spyOn(globalThis, 'requestAnimationFrame').mockImplementation((cb) => {
        rafCallbacks.push(cb);
        return rafCallbacks.length;
      });
      vi.spyOn(globalThis, 'cancelAnimationFrame').mockImplementation(() => undefined);

      // Leading edge commits immediately
      presenceStore.enqueueTopicBot({ bot_id: 1, state_name: 'THINKING', presence_seq: 1, boot_epoch: 1 });
      expect(presenceStore.get(1).state).toBe('THINKING');
      expect(rafCallbacks.length).toBe(0);

      // Burst of 9 more bots within the same frame -> coalesced into a single rAF callback
      for (let id = 2; id <= 10; id += 1) {
        presenceStore.enqueueTopicBot({ bot_id: id, state_name: 'STREAMING', presence_seq: 1, boot_epoch: 1 });
      }
      expect(rafCallbacks.length).toBe(1);
      expect(presenceStore.byBot[10]).toBeUndefined();

      rafCallbacks[0](16);
      for (let id = 2; id <= 10; id += 1) {
        expect(presenceStore.get(id).state).toBe('STREAMING');
      }
    });

    it('tasksStore.enqueueTaskPush deduplicates burst utilization_updated pushes into 1 rAF flush and defers when hidden', () => {
      vi.useFakeTimers();
      vi.setSystemTime(1_700_000_020_000);
      const rafCallbacks: FrameRequestCallback[] = [];
      vi.spyOn(globalThis, 'requestAnimationFrame').mockImplementation((cb) => {
        rafCallbacks.push(cb);
        return rafCallbacks.length;
      });
      vi.spyOn(globalThis, 'cancelAnimationFrame').mockImplementation(() => undefined);

      // 1st push commits on leading edge
      tasksStore.enqueueTaskPush({
        event: 'utilization_updated',
        proj_id: 1,
        utilization: { effective_busy: 1, effective_total: 10, effective_pct: 10, total_busy: 1, total_bots: 10, total_pct: 10, updated_at_ms: 1001 },
      });
      expect(tasksStore.utilizationByProj[1]?.effective_busy).toBe(1);
      expect(rafCallbacks.length).toBe(0);

      // Burst of 7 pushes in same frame -> 1 single rAF flush with final value
      for (let busy = 2; busy <= 8; busy += 1) {
        tasksStore.enqueueTaskPush({
          event: 'utilization_updated',
          proj_id: 1,
          utilization: { effective_busy: busy, effective_total: 10, effective_pct: busy * 10, total_busy: busy, total_bots: 10, total_pct: busy * 10, updated_at_ms: 1000 + busy },
        });
      }
      expect(rafCallbacks.length).toBe(1);
      expect(tasksStore.utilizationByProj[1]?.effective_busy).toBe(1);

      rafCallbacks[0](16);
      expect(tasksStore.utilizationByProj[1]?.effective_busy).toBe(8);

      // Hidden document defers reactive updates until foreground restore
      tasksStore.setDocumentHidden(true);
      const refBeforeHidden = tasksStore.utilizationByProj;
      tasksStore.enqueueTaskPush({
        event: 'utilization_updated',
        proj_id: 1,
        utilization: { effective_busy: 4, effective_total: 10, effective_pct: 40, total_busy: 4, total_bots: 10, total_pct: 40, updated_at_ms: 2000 },
      });
      expect(tasksStore.utilizationByProj).toBe(refBeforeHidden);

      tasksStore.setDocumentHidden(false);
      expect(tasksStore.utilizationByProj[1]?.effective_busy).toBe(4);
    });

    it('streamStore skips reactive writes for background conv metrics, preserves data, and coalesces visible bursts', () => {
      vi.useFakeTimers();
      vi.setSystemTime(1_700_000_030_000);
      const rafCallbacks: FrameRequestCallback[] = [];
      vi.spyOn(globalThis, 'requestAnimationFrame').mockImplementation((cb) => {
        rafCallbacks.push(cb);
        return rafCallbacks.length;
      });
      vi.spyOn(globalThis, 'cancelAnimationFrame').mockImplementation(() => undefined);

      streamStore.setVisibleConv(101);
      const telemetryRefBefore = streamStore.telemetryByConv;
      const byConvRefBefore = streamStore.byConv;

      // Background conversation 202 metric -> ZERO reactive state mutation!
      streamStore.enqueueTurnMetric({
        conv_id: 202,
        context_used_tokens: 4096,
        context_window_tokens: 32768,
        context_source: 'authoritative',
        tps: 42.5,
      });
      expect(streamStore.telemetryByConv).toBe(telemetryRefBefore);
      expect(streamStore.byConv).toBe(byConvRefBefore);
      expect(streamStore.getTelemetry(202)?.contextUsed).toBe(4096);
      expect(streamStore.getContextRatio(202)).toBeCloseTo(4096 / 32768, 5);
      expect(rafCallbacks.length).toBe(0);

      // Visible conversation 101 burst -> leading edge + 1 single rAF flush
      streamStore.enqueueTurnMetric({
        conv_id: 101,
        context_used_tokens: 1000,
        context_window_tokens: 10000,
        context_source: 'authoritative',
      });
      expect(streamStore.telemetryByConv[101]?.contextUsed).toBe(1000);
      expect(rafCallbacks.length).toBe(0);

      for (let used = 2000; used <= 5000; used += 1000) {
        streamStore.enqueueTurnMetric({
          conv_id: 101,
          context_used_tokens: used,
          context_window_tokens: 10000,
          context_source: 'authoritative',
        });
      }
      expect(rafCallbacks.length).toBe(1);
      expect(streamStore.telemetryByConv[101]?.contextUsed).toBe(1000);

      rafCallbacks[0](16);
      expect(streamStore.telemetryByConv[101]?.contextUsed).toBe(5000);

      // Switching visible conv to 202 immediately flushes deferred background metrics into reactive telemetryByConv
      streamStore.setVisibleConv(202);
      expect(streamStore.telemetryByConv[202]?.contextUsed).toBe(4096);
    });

    it('QA R1 P2: flushPendingPresence reconciles external byBot reset so stale queued rAF entries never overwrite fresh state', () => {
      vi.useFakeTimers();
      vi.setSystemTime(1_700_000_040_000);
      const rafCallbacks: FrameRequestCallback[] = [];
      vi.spyOn(globalThis, 'requestAnimationFrame').mockImplementation((cb) => {
        rafCallbacks.push(cb);
        return rafCallbacks.length;
      });
      vi.spyOn(globalThis, 'cancelAnimationFrame').mockImplementation(() => undefined);

      // Leading edge + queued burst
      presenceStore.enqueueTopicBot({ bot_id: 1, state_name: 'THINKING', presence_seq: 1, boot_epoch: 1 });
      presenceStore.enqueueTopicBot({ bot_id: 2, state_name: 'STREAMING', presence_seq: 1, boot_epoch: 1 });
      expect(rafCallbacks.length).toBe(1);

      // External reset happens before rAF fires
      presenceStore.byBot = {};
      rafCallbacks[0](16);
      expect(presenceStore.byBot[2]).toBeUndefined();
      expect(Object.keys(presenceStore.byBot)).toHaveLength(0);
    });
  });

  describe('QA R1 P2: Resume hardening clears lifecycleInactive & minuteClock bgSuspended on focus/pageshow/visibilitychange', () => {
    it('app_reconnect_hooks & ui_clock_driver clear lifecycleInactive and bgSuspended on focus, pageshow, and visible visibilitychange', () => {
      vi.useFakeTimers();
      vi.setSystemTime(1_700_000_050_000);
      const driver = createUiClockDriver();
      driver.install({ autoStartMinuteClock: true });
      const unsubSec = secondClock.subscribe();
      const fakeCoordinator = {
        getState: () => ({ phase: 'ready' }),
        onVisibilityResume: vi.fn(),
        onWindowFocus: vi.fn(),
        onNetworkOnline: vi.fn(),
      } as unknown as Parameters<typeof attachVisibilityLifecycle>[0]['coordinator'];
      const cleanupLifecycle = attachVisibilityLifecycle({
        coordinator: fakeCoordinator,
        onWindowHiddenChange: vi.fn(),
        onResumedFromHidden: vi.fn(),
        onDocHiddenChange: vi.fn(),
      });

      const triggerInactive = () => {
        window.dispatchEvent(new CustomEvent('bf-lifecycle-state', { detail: { state: 'inactive' } }));
        expect(document.documentElement.classList.contains('bf-lifecycle-inactive')).toBe(true);
        expect(secondClock.isRunning).toBe(false);
      };

      // 1) focus clears lifecycleInactive & resumes both clocks
      triggerInactive();
      vi.advanceTimersByTime(65_000);
      const minBeforeFocus = minuteClock.nowMs;
      window.dispatchEvent(new Event('focus'));
      expect(document.documentElement.classList.contains('bf-lifecycle-inactive')).toBe(false);
      expect(secondClock.isRunning).toBe(true);
      expect(minuteClock.nowMs).toBeGreaterThan(minBeforeFocus);

      // 2) pageshow clears lifecycleInactive & resumes both clocks
      triggerInactive();
      vi.advanceTimersByTime(65_000);
      const minBeforePageShow = minuteClock.nowMs;
      window.dispatchEvent(new Event('pageshow'));
      expect(document.documentElement.classList.contains('bf-lifecycle-inactive')).toBe(false);
      expect(secondClock.isRunning).toBe(true);
      expect(minuteClock.nowMs).toBeGreaterThan(minBeforePageShow);

      // 3) visibilitychange (visible) clears lifecycleInactive & resumes both clocks
      triggerInactive();
      vi.advanceTimersByTime(65_000);
      const minBeforeVis = minuteClock.nowMs;
      document.dispatchEvent(new Event('visibilitychange'));
      expect(document.documentElement.classList.contains('bf-lifecycle-inactive')).toBe(false);
      expect(secondClock.isRunning).toBe(true);
      expect(minuteClock.nowMs).toBeGreaterThan(minBeforeVis);

      cleanupLifecycle();
      unsubSec();
      driver.dispose();
    });
  });

  describe('BF-1136: html.bf-conn-offline-stale (>30s offline/reconnecting CSS animation pause)', () => {
    it('sets html.bf-conn-offline-stale strictly after >=30s offline/reconnecting and clears immediately on connected or dispose', () => {
      vi.useFakeTimers();
      expect(CONN_OFFLINE_STALE_MS).toBe(30_000);

      // (a) Connected -> absent
      connStore.status = 'connected';
      expect(connStore.offlineStale).toBe(false);
      expect(document.documentElement.classList.contains('bf-conn-offline-stale')).toBe(false);

      // (b) Offline/reconnecting <30s -> still absent
      connStore.status = 'reconnecting';
      vi.advanceTimersByTime(CONN_OFFLINE_STALE_MS - 1);
      expect(connStore.offlineStale).toBe(false);
      expect(document.documentElement.classList.contains('bf-conn-offline-stale')).toBe(false);

      // Transition reconnecting -> offline preserves single-shot timer without resetting to 0
      connStore.status = 'offline';
      vi.advanceTimersByTime(1);
      // (c) >=30s -> active
      expect(connStore.offlineStale).toBe(true);
      expect(document.documentElement.classList.contains('bf-conn-offline-stale')).toBe(true);

      // (d) Reconnect -> immediately removed
      connStore.status = 'connected';
      expect(connStore.offlineStale).toBe(false);
      expect(document.documentElement.classList.contains('bf-conn-offline-stale')).toBe(false);

      // Cold-boot offline via init() -> pauses after 30s, dispose() clears cleanly
      connStore.status = 'offline';
      connStore.dispose();
      connStore.init();
      vi.advanceTimersByTime(CONN_OFFLINE_STALE_MS);
      expect(connStore.offlineStale).toBe(true);
      expect(document.documentElement.classList.contains('bf-conn-offline-stale')).toBe(true);

      connStore.dispose();
      expect(connStore.offlineStale).toBe(false);
      expect(document.documentElement.classList.contains('bf-conn-offline-stale')).toBe(false);
    });

    it('pauses animations under html.bf-conn-offline-stale in bot_avatar.css, turn_process_panel.css, and app.css with 0 backdrop-filter override', () => {
      const avatarCss = readUiSource('components/common/bot_avatar.css');
      const procCss = readUiSource('components/chat/turn_process_panel.css');
      const appCss = readUiSource('styles/app.css');

      expect(avatarCss).toContain('html.bf-conn-offline-stale .bf-avatar-stage');
      expect(avatarCss).toContain('html.bf-conn-offline-stale .bf-avatar .bf-prop');
      expect(procCss).toContain('html.bf-conn-offline-stale .bf-proc-shimmer');
      expect(procCss).toContain('html.bf-conn-offline-stale .bf-proc-ico.is-pulse');
      expect(procCss).toContain('html.bf-conn-offline-stale .bf-proc-spin');

      const appStaleMatch = appCss.match(/html\.bf-conn-offline-stale[\s\S]*?\{([^}]*)\}/);
      expect(appStaleMatch?.[1]).toContain('animation-play-state: paused !important');
      expect(appStaleMatch?.[1]).not.toContain('backdrop-filter');
      expect(appStaleMatch?.[1]).not.toContain('transition');

      // BF-1136 QA R2 (R1230-155138): modal live-preview pause override MUST appear strictly after the :not(.bf-window-hidden) running rule
      const runningIdx = avatarCss.indexOf("html.bf-occluded-pause:not(.bf-window-hidden) [data-avatar-live-preview='true'] .bf-avatar");
      const stalePauseIdx = avatarCss.indexOf("html.bf-occluded-pause.bf-conn-offline-stale [data-avatar-live-preview='true'] .bf-avatar");
      const inactivePauseIdx = avatarCss.indexOf("html.bf-occluded-pause.bf-lifecycle-inactive [data-avatar-live-preview='true'] .bf-avatar");
      const hiddenPauseIdx = avatarCss.indexOf("html.bf-occluded-pause.bf-doc-hidden [data-avatar-live-preview='true'] .bf-avatar");
      expect(runningIdx).toBeGreaterThan(-1);
      expect(stalePauseIdx).toBeGreaterThan(runningIdx);
      expect(inactivePauseIdx).toBeGreaterThan(runningIdx);
      expect(hiddenPauseIdx).toBeGreaterThan(runningIdx);
      const postRunningCss = avatarCss.slice(stalePauseIdx);
      expect(postRunningCss).toContain('animation-play-state: paused !important');
    });

    it('BF-1167 (#1500) Boss Override: ALL platforms (iOS/iPad/Android/HarmonyOS/Desktop) share identical smooth CSS @keyframes with ZERO mobile downgrade while preserving zero-visual-impact pauses & BF-1149 spacing', () => {
      const avatarCss = readUiSource('components/common/bot_avatar.css');
      const clockSrc = readUiSource('app/ui_clock_driver.ts');
      const avatarSrc = readUiSource('components/common/BotAvatar.svelte');

      // Active-only containment & isolation (0 will-change anywhere)
      expect(avatarCss).toMatch(/\.bf-anim-busy \.bf-avatar-stage,[\s\S]*?contain:\s*layout style paint;[\s\S]*?isolation:\s*isolate;/);
      expect(avatarCss).not.toMatch(/will-change\s*:/);

      // ZERO platform-specific animation downgrade or 2.5Hz pulse remnants anywhere
      expect(avatarCss).not.toContain('data-bf-mob-pulse');
      expect(avatarCss).not.toContain('steps(10');
      expect(avatarCss).not.toMatch(/html\[data-host-platform=[\s\S]*?animation:\s*none/);
      expect(clockSrc).not.toContain('acquireMobileAnimPulse');
      expect(clockSrc).not.toContain('syncMobileAnimPulse');
      expect(clockSrc).not.toContain('MOBILE_ANIM_HOSTS');
      expect(clockSrc).not.toContain('MOBILE_ANIM_PULSE_INTERVAL_MS');
      expect(clockSrc).not.toContain('bfMobPulse');
      expect(avatarSrc).not.toContain('acquireMobileAnimPulse');

      // Original smooth native CSS @keyframes 100% preserved across ALL platforms & locations
      expect(avatarCss).toContain('animation: bf-plush-busy-soft 1.4s ease-in-out infinite;');
      expect(avatarCss).toContain('animation: bf-plush-think 1.8s ease-in-out infinite;');
      expect(avatarCss).toContain('animation: bf-prop-float 1.8s ease-in-out infinite;');
      expect(avatarCss).toContain('animation: bf-code-pulse 1.1s ease-in-out infinite;');
      expect(avatarCss).toContain('animation: bf-dot-wave 1.15s ease-in-out infinite;');

      // Zero-visual-impact pauses 100% preserved (offscreen, hidden tab/pane, scrolling, bg/inactive, offline-stale, reduced-motion)
      expect(avatarCss).toContain('.bf-avatar-offscreen');
      expect(avatarCss).toContain('.ph-tab-pane.is-hidden');
      expect(avatarCss).toContain('.bf-pane-hidden');
      expect(avatarCss).toContain('.bf-virtual-list.is-scrolling');
      expect(avatarCss).toContain('html.bf-lifecycle-inactive');
      expect(avatarCss).toContain('html.bf-conn-offline-stale');
      expect(avatarCss).toContain('html.bf-doc-hidden');
      expect(avatarCss).toContain('html.bf-window-hidden');
      expect(avatarCss).toContain('@media (prefers-reduced-motion: reduce)');
      expect(avatarSrc).toContain('observeAvatarVisibility');

      // BF-1149 compact prop overhang layout spacing 100% preserved
      expect(avatarCss).toContain('.ph-proj-bots-row .bf-avatar.is-compact .bf-prop-laptop');
      expect(avatarCss).toContain('.bf-pg-avatars .bf-avatar.is-compact .bf-prop-laptop');
    });

    it('BF-1167 (#1500) Boss Override: BotAvatar on iOS/iPad/Android/HarmonyOS/Desktop starts ZERO pulse timers across board rows, group rows, chat header, and hero, and idle stays un-animated', async () => {
      vi.useFakeTimers();
      const setIntervalSpy = vi.spyOn(globalThis, 'setInterval');

      for (const host of ['ios', 'ipad', 'android', 'android_tablet', 'harmonyos', 'mac'] as const) {
        document.documentElement.dataset.hostPlatform = host;
        setIntervalSpy.mockClear();

        const boardRow = document.createElement('div');
        boardRow.className = 'ph-proj-bots-row';
        const groupRow = document.createElement('div');
        groupRow.className = 'bf-pg-avatars';
        document.body.append(boardRow, groupRow);
        try {
          const vBoard = render(BotAvatar, { target: boardRow, props: { name: 'BoardBot', status: 'busy', animated: true, size: 28 } });
          const vGroup = render(BotAvatar, { target: groupRow, props: { name: 'GroupBot', status: 'thinking', animated: true, size: 28 } });
          const vChat = render(BotAvatar, { props: { name: 'ChatBot', status: 'busy', animated: true, size: 38 } });
          const vIdle = render(BotAvatar, { props: { name: 'IdleBot', status: 'idle', animated: true, size: 32 } });
          await tick();
          vi.advanceTimersByTime(1600);

          expect(setIntervalSpy).not.toHaveBeenCalled();
          expect(document.documentElement.dataset.bfMobPulse).toBeUndefined();
          expect(boardRow.querySelector('.bf-avatar')?.classList.contains('bf-anim-busy')).toBe(true);
          expect(groupRow.querySelector('.bf-avatar')?.classList.contains('bf-anim-thinking')).toBe(true);
          expect(vChat.container.querySelector('.bf-avatar')?.classList.contains('bf-anim-busy')).toBe(true);
          expect(vIdle.container.querySelector('.bf-avatar')?.classList.contains('bf-anim-idle')).toBe(true);

          vBoard.unmount();
          vGroup.unmount();
          vChat.unmount();
          vIdle.unmount();
        } finally {
          boardRow.remove();
          groupRow.remove();
        }
      }
    });
  });
});
