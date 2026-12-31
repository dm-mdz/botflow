// @vitest-environment jsdom
import fs from 'node:fs';
import path from 'node:path';
import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { createAppCoreCoordinator } from '../app/app_reconnect_hooks';
import {
  applyNativeAsrTextEvent,
  resetNativeAsrProbeCache,
} from '../bindings/actions/voice_native_asr';
import { chatStore } from '../bindings/chat.svelte';
import { draftsStore } from '../bindings/drafts.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import { tasksStore, type TaskBoardUtilization } from '../bindings/tasks.svelte';
import { voiceAsrConfigStore } from '../bindings/voice_asr_config.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import ComposerBar from '../components/chat/ComposerBar.svelte';
import { syncComposerTextareaHeight } from '../components/chat/composer_autosize';
import { insertPrefixAtCaret } from '../components/chat/composer_input_helpers';
import { t } from '../lib/i18n/index.svelte';
import { rpcClient } from '../rpc/client';
import type { NativeAsrEventPayload } from '../rpc/host_bridge';
import CompactChatComposer from '../shells/compact/CompactChatComposer.svelte';
import CompactChatView from '../shells/compact/CompactChatView.svelte';
import CompactMasterStage from '../shells/compact/CompactMasterStage.svelte';
import {
  insertCompactPrefixAtCaret,
  syncCompactComposerHeight,
} from '../shells/compact/compact_chat_perspective';
import HomeTaskUtilizationBadge from '../shells/wide/home/HomeTaskUtilizationBadge.svelte';
import { resetTestHarness } from './test_harness';

const UI_SRC = path.resolve(__dirname, '..');

function makeBot(id: number, projId: number, name: string) {
  return {
    id,
    projId,
    groupId: null,
    name,
    role: 'worker',
    vendor: 'gemini' as const,
    model: 'gemini-3-pro',
    reasoningTier: 'medium',
    permMode: 'auto',
    isManager: id === 101,
    sortOrder: id,
    hidden: false,
    pinned: false,
    handoffSummary: '',
    execDeviceId: 'local',
    bindEpoch: 1,
    extraDirs: [],
    dmConvId: 900 + id,
  };
}

describe('Wave 2 W2-D (#44835): BF-1130 + BF-1126 + BF-1123 + BF-1128 + BF-1127', () => {
  beforeEach(() => {
    cleanup();
    resetTestHarness();
    resetNativeAsrProbeCache();
    prefsStore.setLang('zh-CN');
    prefsStore.setVoiceNativeAsrEnabled(true);
    Object.defineProperty(window, 'innerWidth', { configurable: true, writable: true, value: 412 });
    delete (window as unknown as { bfHost?: unknown }).bfHost;
    vi.restoreAllMocks();
  });

  afterEach(() => {
    cleanup();
    resetNativeAsrProbeCache();
    delete (window as unknown as { bfHost?: unknown }).bfHost;
    vi.restoreAllMocks();
  });

  it('BF-1130 + BF-1126: cold-boot 5939 bootstrap_snapshot immediately hydrates utilizationByProj & renders fraction running/total on Portrait + Desktop with 5/5 avatars and 360px/EN parity', async () => {
    const sampleUtil: TaskBoardUtilization = {
      effective_busy: 3,
      effective_total: 12,
      effective_pct: 25,
      total_busy: 4,
      total_bots: 14,
      total_pct: 29,
      excluded_roles: [],
      excluded_bot_ids: [],
      updated_at_ms: 1798650000000,
      throughput: {
        completed_1h: 5,
        completed_today: 24,
        completed_24h: 36,
        completed_7d: 140,
        rate_per_hour: 4.5,
        first_pass_pct: 91,
      },
    };
    const calledMethods: string[] = [];
    vi.spyOn(rpcClient, 'call').mockImplementation(async (method) => {
      calledMethods.push(method);
      if (method === 'workspace.bootstrap_snapshot') {
        return {
          server_now_ms: Date.now(),
          cluster_epoch: 7,
          projects: [
            { id: 10, proj_uid: 'p10', name: 'Wave2', workspace_path: '/w2', archived: false, manager_bot_id: 101 },
          ],
          bots: [101, 102, 103, 104, 105, 106, 107].map((id) => ({
            id,
            proj_id: 10,
            name: `Bot-${id}`,
            role: 'worker',
            vendor: 'gemini',
            model: 'gemini-3-pro',
            dm_conv_id: 900 + id,
          })),
          active_turns: [],
          convs: [],
          utilization_by_proj: { '10': sampleUtil },
        } as never;
      }
      return { items: [], decisions: [], todos: [] } as never;
    });

    const coord = createAppCoreCoordinator({ onSyncedProject: vi.fn() });
    await coord.bootstrapCoreData();
    coord.dispose();

    // Hydrated directly from 5939 without needing a separate task.list round-trip
    expect(calledMethods).toContain('workspace.bootstrap_snapshot');
    expect(calledMethods).not.toContain('task.list');
    expect(tasksStore.utilizationByProj[10]?.effective_busy).toBe(3);
    expect(tasksStore.utilizationByProj[10]?.effective_total).toBe(12);

    // Portrait CompactMasterStage: 5/5 avatars + 2-line fraction load + throughput
    const compactView = render(CompactMasterStage, {
      activeProjId: 10,
      onSelectProject: vi.fn(),
      onOpenChat: vi.fn(),
      onOpenBotSpace: vi.fn(),
    });
    await tick();
    const footer = screen.getByTestId('phone-proj-footer-10');
    // BF-1139: all 7 bot chips rendered in horizontally scrollable row (>=5) alongside clickable +2 overflow toggle
    expect(footer.querySelectorAll('.ph-proj-bot-chip')).toHaveLength(7);
    expect(footer.querySelectorAll('.ph-proj-bot-chip').length).toBeGreaterThanOrEqual(5);
    expect(footer.textContent).toContain('+2');
    const utilBtn = screen.getByTestId('phone-proj-utilization-10');
    expect(utilBtn.querySelector('.ph-util-l1')?.textContent?.trim()).toBe('负载 3/12');
    expect(screen.getByTestId('phone-proj-throughput-10').textContent?.trim()).toBe('任务 4.5/h');
    expect(utilBtn.getAttribute('title')).toContain('有效 3/12 (25%)');

    // Ultra-narrow 360px switches cleanly to LD 3/12 + 4.5/h
    Object.defineProperty(window, 'innerWidth', { configurable: true, writable: true, value: 360 });
    window.dispatchEvent(new Event('resize'));
    await tick();
    expect(utilBtn.querySelector('.ph-util-l1')?.textContent?.trim()).toBe('LD 3/12');
    expect(screen.getByTestId('phone-proj-throughput-10').textContent?.trim()).toBe('4.5/h');

    // Desktop HomeTaskUtilizationBadge: fraction in ZH and EN
    const wideView = render(HomeTaskUtilizationBadge, { projId: 10 });
    await tick();
    expect(screen.getByTestId('htb-utilization-pill-10').textContent?.trim()).toBe('负载 3/12 · 任务 4.5/h');

    prefsStore.setLang('en-US');
    await tick();
    expect(screen.getByTestId('htb-utilization-pill-10').textContent?.trim()).toBe('Load 3/12 · 4.5/h');
    expect(utilBtn.querySelector('.ph-util-l1')?.textContent?.trim()).toBe('LD 3/12');
    expect(t('负载 {pct}%', { pct: 60 })).toBe('Load 60%');

    compactView.unmount();
    wideView.unmount();
  });

  it('BF-1123: autosize never collapses live textarea to 0px/auto, skips redundant writes, locks voice status height, and ignores speaking-phase flips', async () => {
    const css = fs.readFileSync(path.join(UI_SRC, 'components/chat/composer_bar.css'), 'utf8');
    expect(css).toMatch(/\.bf-cp-voice-status\s*\{[^}]*height:\s*20px[^}]*white-space:\s*nowrap/s);
    expect(css).toMatch(/\.bf-cp-bar\s*\{[^}]*min-height:\s*30px/s);

    // Track every height write on a live textarea
    const el = document.createElement('textarea');
    el.value = '一行语音文字';
    document.body.appendChild(el);
    let sh = 64;
    Object.defineProperty(el, 'scrollHeight', { get: () => sh, configurable: true });
    Object.defineProperty(el, 'clientWidth', { get: () => 320, configurable: true });
    const heightWrites: string[] = [];
    const origSetProperty = el.style.setProperty.bind(el.style);
    Object.defineProperty(el.style, 'height', {
      get: () => el.style.getPropertyValue('height'),
      set: (v: string) => {
        heightWrites.push(v);
        origSetProperty('height', v);
      },
      configurable: true,
    });

    syncComposerTextareaHeight(el);
    syncComposerTextareaHeight(el); // identical height -> 0 redundant writes
    sh = 112;
    syncComposerTextareaHeight(el);
    sh = 52;
    syncComposerTextareaHeight(el);
    expect(heightWrites).toEqual(['64px', '112px', '52px']);
    expect(heightWrites).not.toContain('0px');
    expect(heightWrites).not.toContain('auto');

    // Compact autosize also never collapses to 0px and skips no-op writes
    const compactWrites: string[] = [];
    const cel = document.createElement('textarea');
    cel.value = '竖屏输入';
    document.body.appendChild(cel);
    let csh = 44;
    Object.defineProperty(cel, 'scrollHeight', { get: () => csh, configurable: true });
    Object.defineProperty(cel, 'clientWidth', { get: () => 240, configurable: true });
    const origCSet = cel.style.setProperty.bind(cel.style);
    Object.defineProperty(cel.style, 'height', {
      get: () => cel.style.getPropertyValue('height'),
      set: (v: string) => {
        compactWrites.push(v);
        origCSet('height', v);
      },
      configurable: true,
    });
    syncCompactComposerHeight(cel);
    syncCompactComposerHeight(cel);
    csh = 80;
    syncCompactComposerHeight(cel);
    expect(compactWrites).toEqual(['44px', '80px']);
    expect(compactWrites).not.toContain('0px');

    // Verify speaking <-> listening flips in ComposerBar do not leave voice status mounted when idle
    let emitEvent: ((ev: NativeAsrEventPayload) => void) | null = null;
    window.bfHost = {
      hostPlatform: 'desktop',
      asrProbe: vi.fn(async () => ({
        supported: true,
        engine: 'apple_speech_analyzer' as const,
        platform: 'macos' as const,
        supportsStreamingPartial: true,
        supportsOffline: true,
      })),
      asrStart: vi.fn(async () => ({ ok: true, sessionId: 's-jitter', engine: 'apple_speech_analyzer' as const })),
      asrStop: vi.fn(async () => ({ ok: true })),
      asrCancel: vi.fn(async () => ({ ok: true })),
      onAsrEvent: (cb) => {
        emitEvent = cb;
        return () => { emitEvent = null; };
      },
    };
    const barView = render(ComposerBar, { convId: 501 });
    expect(screen.queryByTestId('composer-voice-status')).toBeNull();
    await fireEvent.click(screen.getByTestId('composer-voice-btn'));
    await waitFor(() => expect(screen.getByTestId('composer-voice-status').textContent).toContain('聆听中'));
    const ta = screen.getByTestId('composer-textarea') as HTMLTextAreaElement;
    const beforeH = ta.style.height;
    emitEvent!({ sessionId: 's-jitter', kind: 'level', seq: 1, level: 55, speechActive: true });
    await tick();
    expect(screen.getByTestId('composer-voice-status').textContent).toContain('正在收音');
    expect(ta.style.height).toBe(beforeH);
    await fireEvent.click(screen.getByTestId('composer-voice-btn'));
    await waitFor(() => expect(screen.queryByTestId('composer-voice-status')).toBeNull());

    barView.unmount();
    el.remove();
    cel.remove();
  });

  it('BF-1128: inserts native ASR partials/finals and @// prefixes at user caret in both ComposerBar and CompactChatComposer (never jumps to tail)', async () => {
    // 1) Pure native ASR anchored mid-text splice + multi-utterance continuation + selection replace
    let span = { convId: 1, utteranceId: '', spanStart: 2, spanEnd: 2, committedCount: 0, anchored: true };
    let r = applyNativeAsrTextEvent('今天天气很好', span, { kind: 'partial', utteranceId: 'u1', text: '北京' });
    expect(r.nextText).toBe('今天北京天气很好');
    expect(r.caretPos).toBe(4);
    r = applyNativeAsrTextEvent(r.nextText, r.nextSpan, { kind: 'final', utteranceId: 'u1', text: '北京市' });
    expect(r.nextText).toBe('今天北京市天气很好');
    expect(r.caretPos).toBe(5);
    r = applyNativeAsrTextEvent(r.nextText, r.nextSpan, { kind: 'final', utteranceId: 'u2', text: '晴朗' });
    expect(r.nextText).toBe('今天北京市晴朗天气很好');
    expect(r.caretPos).toBe(7);

    // Selection range replacement
    const selSpan = { convId: 1, utteranceId: '', spanStart: 4, spanEnd: 7, committedCount: 0, anchored: true };
    const rSel = applyNativeAsrTextEvent('abc def ghi', selSpan, { kind: 'final', utteranceId: 'u3', text: 'XYZ' });
    expect(rSel.nextText).toBe('abc XYZ ghi');
    expect(rSel.caretPos).toBe(7);

    // Prefix @ and / at caret
    expect(insertPrefixAtCaret('前面后面', '@', 2, 2)).toEqual({ next: '前面 @后面', caretPos: 4 });
    expect(insertCompactPrefixAtCaret('前面 后面', '/', 3, 3)).toEqual({ next: '前面 /后面', caretPos: 4 });

    // 2) Live ComposerBar native ASR mid-text caret insertion (even after clicking mic button blurs textarea)
    let emitDesktop: ((ev: NativeAsrEventPayload) => void) | null = null;
    voiceAsrConfigStore.loaded = true;
    voiceAsrConfigStore.enabled = false;
    window.bfHost = {
      hostPlatform: 'desktop',
      asrProbe: vi.fn(async () => ({
        supported: true,
        engine: 'apple_speech_analyzer' as const,
        platform: 'macos' as const,
        supportsStreamingPartial: true,
        supportsOffline: true,
      })),
      asrStart: vi.fn(async () => ({ ok: true, sessionId: 'mac-caret', engine: 'apple_speech_analyzer' as const })),
      asrStop: vi.fn(async () => ({ ok: true })),
      asrCancel: vi.fn(async () => ({ ok: true })),
      onAsrEvent: (cb) => {
        emitDesktop = cb;
        return () => { emitDesktop = null; };
      },
    };
    draftsStore.setText(601, '前面文本后面文本');
    const barView = render(ComposerBar, { convId: 601 });
    await tick();
    const ta = screen.getByTestId('composer-textarea') as HTMLTextAreaElement;
    ta.focus();
    ta.setSelectionRange(4, 4);
    await fireEvent.click(ta);
    await fireEvent.click(screen.getByTestId('composer-voice-btn'));
    await waitFor(() => expect(emitDesktop).not.toBeNull());

    emitDesktop!({ sessionId: 'mac-caret', kind: 'partial', seq: 1, utteranceId: 'u1', text: '语音' });
    await tick();
    expect(draftsStore.get(601).text).toBe('前面文本语音后面文本');
    emitDesktop!({ sessionId: 'mac-caret', kind: 'final', seq: 2, utteranceId: 'u1', text: '语音插入' });
    await tick();
    expect(draftsStore.get(601).text).toBe('前面文本语音插入后面文本');
    barView.unmount();

    // 3) Live CompactChatComposer native ASR mid-text caret insertion (after mobile touch blur)
    let emitMobile: ((ev: NativeAsrEventPayload) => void) | null = null;
    resetNativeAsrProbeCache();
    window.bfHost = {
      hostPlatform: 'ios',
      formFactor: 'phone',
      asrProbe: vi.fn(async () => ({
        supported: true,
        engine: 'apple_speech_analyzer' as const,
        platform: 'ios' as const,
        supportsStreamingPartial: true,
        supportsOffline: true,
      })),
      asrStart: vi.fn(async () => ({ ok: true, sessionId: 'ios-caret', engine: 'apple_speech_analyzer' as const })),
      asrStop: vi.fn(async () => ({ ok: true })),
      asrCancel: vi.fn(async () => ({ ok: true })),
      onAsrEvent: (cb) => {
        emitMobile = cb;
        return () => { emitMobile = null; };
      },
    };
    draftsStore.setText(602, '上半句下半句');
    const compactView = render(CompactChatComposer, {
      convId: 602,
      projId: 10,
      draftText: '上半句下半句',
      isStreaming: false,
      sending: false,
      sendError: null,
      modelChipLabel: 'Gemini',
      permLabel: '标准审批',
      onDraftChange: (v: string) => draftsStore.setText(602, v),
      onSend: vi.fn(),
      onStop: vi.fn(),
    });
    await tick();
    const pta = screen.getByTestId('phone-composer-input') as HTMLTextAreaElement;
    pta.focus();
    pta.setSelectionRange(3, 3);
    await fireEvent.click(pta);
    await fireEvent.click(screen.getByTestId('phone-composer-voice-btn'));
    await waitFor(() => expect(emitMobile).not.toBeNull());
    emitMobile!({ sessionId: 'ios-caret', kind: 'final', seq: 1, utteranceId: 'u1', text: '中间词' });
    await tick();
    expect(draftsStore.get(602).text).toBe('上半句中间词下半句');
    compactView.unmount();
  });

  it('BF-1127: eliminates iOS WKWebView quote black-flash via iOS-only compositor override while preserving Android translateZ(0), disables iOS pill animation, and deduplicates replyTo writes', async () => {
    const chatCss = fs.readFileSync(path.join(UI_SRC, 'shells/compact/compact_chat.css'), 'utf8');
    // Android/OHOS base compositor guards remain 100% intact
    expect(chatCss).toMatch(/\.ph-chat-header\s*\{[^}]*transform:\s*translateZ\(0\)[^}]*backface-visibility:\s*hidden/s);
    expect(chatCss).toMatch(/\.ph-chat-list-host\s*\{[^}]*transform:\s*translateZ\(0\)[^}]*backface-visibility:\s*hidden/s);
    expect(chatCss).toMatch(/\.ph-composer-wrap\s*\{[^}]*transform:\s*translateZ\(0\)[^}]*backface-visibility:\s*hidden/s);
    // iOS WKWebView disables GPU backing-store reallocation on quote bar resize & sets opaque list background
    expect(chatCss).toMatch(/html\[data-host-platform='ios'\]\s+\.ph-chat-list-host[\s\S]*transform:\s*none;\s*backface-visibility:\s*visible;/);
    expect(chatCss).toMatch(/html\[data-host-platform='ios'\]\s+\.ph-chat-list-host\s*\{\s*background:\s*var\(--ph-bg\);\s*\}/);

    const pillSrc = fs.readFileSync(path.join(UI_SRC, 'components/chat/SelectionQuotePill.svelte'), 'utf8');
    expect(pillSrc).toMatch(/:global\(html\[data-host-platform='ios'\]\)\s+\.bf-sel-quote-pill\s*\{\s*animation:\s*none;\s*\}/);

    // Clicking quote inside CompactChatView triggers setReplyTo ONCE (0 double-write churn) and mounts quote bar
    workspaceStore.projects = [
      { id: 10, projUid: 'p10', name: 'Wave2', description: '', workspacePath: '/w2', archived: false, managerBotId: 101, stages: [], homeModulesOrder: [] },
    ];
    workspaceStore.bots = [makeBot(101, 10, 'BotA')];
    chatStore.upsertConversation({
      id: 701,
      projId: 10,
      title: 'BotA',
      isGroup: false,
      memberBotIds: [101],
      unreadCount: 0,
      dissolved: false,
    });
    chatStore.messagesByConv = {
      701: [
        {
          id: 9001,
          convId: 701,
          convSeq: 1,
          senderRole: 'assistant',
          senderBotId: 101,
          senderName: 'BotA',
          content: '这是一条用于测试引用防闪的消息',
          status: 'SENT',
          createdAtMs: Date.now(),
        },
      ],
    };
    vi.spyOn(rpcClient, 'call').mockResolvedValue({ items: [] } as never);
    const setReplySpy = vi.spyOn(draftsStore, 'setReplyTo');

    const view = render(CompactChatView, {
      convId: 701,
      projId: 10,
      botId: 101,
      onBack: vi.fn(),
      onOpenBotSpace: vi.fn(),
      onOpenPreviewUrl: vi.fn(),
    });
    await tick();

    await fireEvent.click(screen.getByTestId('phone-msg-quote-9001'));
    await tick();
    expect(setReplySpy).toHaveBeenCalledTimes(1);
    expect(screen.getByTestId('phone-composer-quote-bar').textContent).toContain('这是一条用于测试引用防闪的消息');
    view.unmount();
  });
});
