import { readFileSync } from 'node:fs';
import path from 'node:path';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { pushRouter, TOPICS } from '../rpc/push_router';
import type { NativeMicChunkPayload } from '../rpc/host_bridge_types';
import { chatStore } from '../bindings/chat.svelte';
import { connStore } from '../bindings/conn.svelte';
import { draftsStore } from '../bindings/drafts.svelte';
import { remoteDeskStore } from '../bindings/remote_desk.svelte';
import { routerStore } from '../bindings/router.svelte';
import { voiceAsrConfigStore } from '../bindings/voice_asr_config.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import CompactChatComposer from '../shells/compact/CompactChatComposer.svelte';
import CompactShell from '../shells/compact/CompactShell.svelte';
import { DEFAULT_PHONE_METRICS } from '../shells/compact/compact_types';
import { mockRpcTransport, resetTestHarness } from './test_harness';

function int16ToPcm16leBase64(samples: Int16Array): string {
  const bytes = new Uint8Array(samples.buffer, samples.byteOffset, samples.byteLength);
  let bin = '';
  for (let i = 0; i < bytes.length; i += 1) bin += String.fromCharCode(bytes[i]!);
  return btoa(bin);
}

function makeSpeechBase64(sampleCount = 6400, amplitude = 7500): string {
  const samples = new Int16Array(sampleCount);
  for (let i = 0; i < sampleCount; i += 1) {
    samples[i] = Math.round(Math.sin((i / 16) * Math.PI * 2) * amplitude);
  }
  return int16ToPcm16leBase64(samples);
}

describe('BF-41879 Addendum #4: P0 BF-808 Inline Mobile Voice ASR & P1 BF-809 iPhone Floating Dock Height', () => {
  beforeEach(() => {
    resetTestHarness();
    connStore.status = 'connected';
    workspaceStore.projects = [
      {
        id: 1,
        projUid: 'proj-voice',
        name: 'BotFlow',
        description: '',
        workspacePath: '/tmp/bf',
        archived: false,
        managerBotId: 101,
        stages: [],
        homeModulesOrder: [],
      },
    ];
    workspaceStore.bots = [
      {
        id: 101,
        botUid: 'bot-101',
        projId: 1,
        groupId: null,
        name: '总监',
        role: 'director',
        vendor: 'agy',
        model: 'Gemini Neon',
        reasoningTier: 'high',
        permMode: 'default',
        isManager: true,
        orgRole: 'worker',
        sortOrder: 0,
        hidden: false,
        pinned: true,
        handoffSummary: '',
        execDeviceId: 'dev-mac',
        bindEpoch: 1,
        extraDirs: [],
        dmConvId: 701,
      },
    ];
    chatStore.conversations = [
      { id: 701, projId: 1, title: '总监', isGroup: false, dissolved: false, memberBotIds: [101] },
    ];
  });

  afterEach(() => {
    cleanup();
    mockRpcTransport(null);
    remoteDeskStore.reset();
    delete (window as unknown as { bfHost?: unknown }).bfHost;
    vi.restoreAllMocks();
  });

  it('BF-808 (Chat Inline): CompactChatComposer preheats ASR on mount, mounts real ComposerVoiceButton inline (0 popup sheet), streams PCM16LE via 5724/5728/5725 + TOPIC_VOICE(15), and lands text directly into draft at cursor', async () => {
    const calledMethods: string[] = [];
    let micChunkCb: ((payload: NativeMicChunkPayload) => void) | null = null;

    mockRpcTransport(async (req) => {
      calledMethods.push(req.method);
      if (req.method === 'voice.asr.config.get') {
        return { ok: true, result: { enabled: true, language: 'zh', format_bullets: false } };
      }
      if (req.method === 'voice.session.start') {
        return { ok: true, result: { ok: true, session_id: 8081 } };
      }
      if (req.method === 'voice.session.pcm') {
        return { ok: true, result: { ok: true, accepted_bytes: 12800 } };
      }
      if (req.method === 'voice.session.stop') {
        setTimeout(() => {
          void pushRouter.handleMessage({
            topic: TOPICS.TOPIC_VOICE,
            payload: { session_id: 8081, conv_id: 701, state: 'idle', level: 0, speech_active: false, seg_seq: 1, final_text: '语音秒级落字', warn_code: 0, err_code: 0 },
          });
        }, 0);
        return { ok: true, result: { ok: true, session_id: 8081, flushing: true } };
      }
      return { ok: true, result: { items: [] } };
    });

    (window as unknown as { bfHost?: unknown }).bfHost = {
      isControlOnly: true,
      formFactor: 'phone',
      nativeMicStart: vi.fn(async (cb: (payload: NativeMicChunkPayload) => void) => {
        micChunkCb = cb;
        return { ok: true };
      }),
      nativeMicStop: vi.fn(async () => ({ ok: true })),
      triggerHaptic: vi.fn(async () => ({ ok: true })),
    };

    draftsStore.setText(701, '你好世界');
    routerStore.projId = 1;
    routerStore.convId = 701;
    routerStore.selectedBotId = 101;
    routerStore.activePane = 'chat';

    render(CompactShell, { props: { metrics: DEFAULT_PHONE_METRICS } });

    // 1) Preheat triggered automatically on connected mount -> zero cold RTT on first mic tap
    await waitFor(() => {
      expect(calledMethods).toContain('voice.asr.config.get');
      expect(voiceAsrConfigStore.loaded).toBe(true);
      expect(voiceAsrConfigStore.enabled).toBe(true);
    });

    // Place caret between "你好" and "世界"
    const input = screen.getByTestId('phone-composer-input') as HTMLTextAreaElement;
    input.setSelectionRange(2, 2);
    await fireEvent.select(input);

    // 2) Tap inline mic button -> starts VoiceSessionController (5724, 0 popup sheet opened!)
    const micBtn = screen.getByTestId('phone-composer-voice-btn');
    await fireEvent.click(micBtn);
    await waitFor(() => expect(micChunkCb).not.toBeNull());
    expect(screen.queryByTestId('phone-voice-command-sheet')).toBeNull();
    expect(screen.getByTestId('phone-composer-capsule').getAttribute('data-voice-phase')).toMatch(/listening|speaking/);

    // 3) Feed real PCM16LE speech -> 5728 -> stop (5725) -> TOPIC_VOICE(15) final_text lands into draft at cursor!
    micChunkCb!({ sampleRate: 16000, elapsedMs: 400, rmsLevel: 0.42, pcm16leBase64: makeSpeechBase64(6400, 7500) });
    await waitFor(() => expect(calledMethods).toContain('voice.session.pcm'));
    await fireEvent.click(micBtn);

    await waitFor(() => {
      expect(calledMethods).toContain('voice.session.stop');
      expect(draftsStore.get(701).text).toBe('你好 语音秒级落字世界');
      expect((screen.getByTestId('phone-composer-input') as HTMLTextAreaElement).value).toBe('你好 语音秒级落字世界');
    });
    expect(screen.queryByTestId('phone-voice-command-sheet')).toBeNull();
  });

  it('BF-809: compact_chrome.css & compact_shell.css tighten floating BottomDock bottom padding to max(8px, calc(var(--bf-safe-bottom, 0px) - 18px)) (16px on iPhone 34px safe area, 8px on 0px) & CompactChatComposer mounts inline ComposerVoiceButton', async () => {
    const chromeCss = readFileSync(path.resolve(process.cwd(), 'src/shells/compact/compact_chrome.css'), 'utf8');
    const shellCss = readFileSync(path.resolve(process.cwd(), 'src/shells/compact/compact_shell.css'), 'utf8');
    const composerSrc = readFileSync(path.resolve(process.cwd(), 'src/shells/compact/CompactChatComposer.svelte'), 'utf8');

    expect(chromeCss).toContain('padding: 0 12px max(12px, calc(var(--bf-safe-bottom, 0px) - 4px));');
    expect(chromeCss).not.toContain('calc(10px + var(--bf-safe-bottom, 0px))');
    expect(shellCss).toContain('max(8px, calc(var(--bf-safe-bottom, 0px) - 18px))');
    expect(composerSrc).toContain('ComposerVoiceButton');
    const voiceCtrlSrc = readFileSync(path.resolve(process.cwd(), 'src/components/chat/voice_session_controller.ts'), 'utf8');
    expect(voiceCtrlSrc).toContain('startVoiceSessionRpc');

    // Standalone CompactChatComposer renders inline ComposerVoiceButton without popup sheet
    render(CompactChatComposer, {
      props: {
        convId: 701,
        draftText: '',
        isStreaming: false,
        sending: false,
        sendError: null,
        modelChipLabel: 'Neon',
        permLabel: '默认',
        onDraftChange: vi.fn(),
        onSend: vi.fn(),
        onStop: vi.fn(),
      },
    });
    await tick();
    expect(screen.getByTestId('phone-composer-voice-btn').classList.contains('bf-voice-btn')).toBe(true);
  });

  it('BF-817 / BF-818 / BF-820: tightens mobile/iPad composer bottom padding, removes bf-bot-target-bar, and restores all 7 f03e761b --voice-neon-* tokens with 0 hardcoded hex', () => {
    const composerBarCss = readFileSync(path.resolve(process.cwd(), 'src/components/chat/composer_bar.css'), 'utf8');
    const voiceBtnCss = readFileSync(path.resolve(process.cwd(), 'src/components/chat/composer_voice_btn.css'), 'utf8');
    const compactChatCss = readFileSync(path.resolve(process.cwd(), 'src/shells/compact/compact_chat.css'), 'utf8');
    const chatPaneCss = readFileSync(path.resolve(process.cwd(), 'src/components/chat/chat_pane.css'), 'utf8');
    const chatFooterSrc = readFileSync(path.resolve(process.cwd(), 'src/components/chat/ChatPaneFooter.svelte'), 'utf8');

    // BF-817: mobile/iPad wide composer bottom padding 6px + landscape 4px, deduplicating --bf-safe-bottom while preserving exact --bf-kb-inset lift
    expect(composerBarCss).toContain("html[data-host-platform='ipad'] .bf-cp-wrap");
    expect(composerBarCss).toContain('calc(6px + max(0px, max(var(--bf-kb-height, 0px), var(--bf-kb-fallback, 0px)) - var(--bf-kb-inset, 0px)))');
    expect(composerBarCss).toContain('calc(4px + max(0px, max(var(--bf-kb-height, 0px), var(--bf-kb-fallback, 0px)) - var(--bf-kb-inset, 0px)))');

    // BF-818 (Boss S1226-205043): zero bf-bot-target-bar / bot-view-send-target pill cloud
    expect(chatFooterSrc).not.toContain('bot-view-send-target');
    expect(chatFooterSrc).not.toContain('bf-bot-target-bar');
    expect(chatPaneCss).not.toContain('.bf-bot-target-bar');

    // BF-820: all 7 exact f03e761b --voice-neon-* tokens used across voice button, wide composer, and compact capsule (0 hardcoded hex, 0 pale legacy tokens)
    const neonTokens = [
      '--voice-neon-sky',
      '--voice-neon-blue',
      '--voice-neon-indigo',
      '--voice-neon-violet',
      '--voice-neon-pink',
      '--voice-neon-rose',
      '--voice-neon-sparkle',
    ];
    for (const tok of neonTokens) {
      expect(voiceBtnCss).toContain(`var(${tok})`);
      expect(composerBarCss).toContain(`var(${tok})`);
      expect(compactChatCss).toContain(`var(${tok})`);
    }
    expect(voiceBtnCss).not.toMatch(/#[0-9a-fA-F]{3,8}\b/);
    expect(voiceBtnCss).not.toContain('--bot-visual-bg');
    expect(voiceBtnCss).not.toContain('--tok-tag');
    expect(voiceBtnCss).not.toContain('--bot-writer-fg');
    expect(voiceBtnCss).not.toContain('--bot-audio-fg');
  });
});
