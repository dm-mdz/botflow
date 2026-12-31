import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { VENDORS } from '@botflow/core/protocol';
import { chatStore } from '../bindings/chat.svelte';
import { draftsStore } from '../bindings/drafts.svelte';
import { mediaPreviewStore } from '../bindings/media_preview.svelte';
import { presenceStore } from '../bindings/presence.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { voiceAsrConfigStore } from '../bindings/voice_asr_config.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import ComposerAttachmentsBar from '../components/chat/ComposerAttachmentsBar.svelte';
import ComposerBar from '../components/chat/ComposerBar.svelte';
import ComposerPermPopover from '../components/chat/ComposerPermPopover.svelte';
import VirtualMessageList from '../components/chat/VirtualMessageList.svelte';
import type { ChatTimelineMsg } from '../components/chat/chat_timeline_merge';
import { attachFlowContainerListeners } from '../components/chat/virtual_list_helper';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { mockRpcTransport } from './test_harness';

async function readUiText(relPath: string): Promise<string> {
  const fsId = ['node', 'fs'].join(':');
  const fsMod = (await import(/* @vite-ignore */ fsId)) as {
    readFileSync: (p: string, enc: 'utf8') => string;
  };
  return fsMod.readFileSync(relPath, 'utf8');
}

const voiceMockState = {
  nextSessionId: 5740,
  holdStart: false,
  startResolve: null as (() => void) | null,
  stopCalls: 0,
  cancelCalls: 0,
};

function makeTimeline(count: number, convId = 573, prefix = 'm'): ChatTimelineMsg[] {
  return Array.from({ length: count }, (_, i) => ({
    id: i + 1,
    key: `${prefix}-${i + 1}`,
    convId,
    convSeq: i + 1,
    senderRole: i % 2 === 0 ? 'user' : 'assistant',
    senderName: i % 2 === 0 ? '我' : 'Bot',
    content: `消息内容 ${i + 1}`,
    status: 'SENT',
    createdAtMs: 1000 + i * 10,
  }));
}

interface MockROEntry {
  target: Element | null;
  cb: (entries: Array<{ borderBoxSize?: Array<{ blockSize: number }>; contentRect: { height: number } }>) => void;
  disconnected: boolean;
}

describe('W6.1 BF-573 (BF-623 migrated): single flow anchor scroll & container RO batching', () => {
  afterEach(() => {
    cleanup();
    vi.restoreAllMocks();
    vi.unstubAllGlobals();
  });

  it('TC-W61-573-L1-01: single flow renders all items with data-msg-key and unpins on first upward wheel', async () => {
    const items = makeTimeline(80, 5731);
    const view = render(VirtualMessageList, {
      items,
      listKey: 'dialog:5731',
      viewportHeight: 600,
    });
    const listEl = view.container.querySelector('.bf-virtual-list') as HTMLDivElement;
    const comp = view.component as unknown as { isPinned: () => boolean };
    expect(listEl.getAttribute('data-layout')).toBe('flow');
    // Old expectation: mounted all 80 rows; Phase-2 windowed virtualization caps mounted DOM rows to <=25.
    expect(view.container.querySelectorAll('[data-msg-key]').length).toBeLessThanOrEqual(25);
    expect(view.container.querySelectorAll('[data-msg-key]').length).toBeGreaterThan(0);
    await fireEvent.wheel(listEl, { deltaY: -8 });
    expect(comp.isPinned()).toBe(false);
    view.unmount();
  });

  it('TC-W61-573-L1-03: container ResizeObserver coalesces 5 rapid resizes into 1 rAF and cancels cleanly on unmount', () => {
    const observers: MockROEntry[] = [];
    const origRO = globalThis.ResizeObserver;
    class MockRO {
      entry: MockROEntry;
      constructor(cb: MockROEntry['cb']) {
        this.entry = { target: null, cb, disconnected: false };
        observers.push(this.entry);
      }
      observe(el: Element): void { this.entry.target = el; }
      disconnect(): void { this.entry.disconnected = true; }
    }
    let rafScheduleCount = 0;
    const cancelledIds: number[] = [];
    const rafQueue = new Map<number, FrameRequestCallback>();
    vi.stubGlobal('ResizeObserver', MockRO);
    vi.stubGlobal('requestAnimationFrame', (cb: FrameRequestCallback) => {
      rafScheduleCount += 1;
      rafQueue.set(rafScheduleCount, cb);
      return rafScheduleCount;
    });
    vi.stubGlobal('cancelAnimationFrame', (id: number) => {
      cancelledIds.push(id);
      rafQueue.delete(id);
    });

    try {
      const el = document.createElement('div');
      Object.defineProperty(el, 'clientHeight', { value: 600, configurable: true });
      const reported: number[] = [];
      const detach = attachFlowContainerListeners(el, {
        onViewportHeight: (h: number) => reported.push(h),
        onImmediateUnpin: () => {},
      });
      // Initial sync read
      expect(reported).toEqual([600]);
      const roEntry = observers[0]!;
      expect(roEntry.target).toBe(el);

      // 5 synchronous ResizeObserver bursts -> only 1 rAF scheduled, no sync callback
      for (const h of [560, 540, 520, 500, 480]) {
        roEntry.cb([{ contentRect: { height: h } }]);
      }
      expect(rafScheduleCount).toBe(1);
      expect(reported).toEqual([600]);

      // Flush rAF -> delivers only latest coalesced height (480)
      const firstCb = rafQueue.get(1);
      rafQueue.clear();
      firstCb?.(performance.now());
      expect(reported).toEqual([600, 480]);

      // Sub-0.5px jitter ignored
      roEntry.cb([{ contentRect: { height: 480.2 } }]);
      const jitterCb = rafQueue.get(2);
      rafQueue.clear();
      jitterCb?.(performance.now());
      expect(reported).toEqual([600, 480]);

      // Queue another resize then unmount -> cancelAnimationFrame cancels cleanly with 0 residual calls
      roEntry.cb([{ contentRect: { height: 420 } }]);
      expect(rafQueue.size).toBe(1);
      detach();
      expect(cancelledIds).toContain(3);
      expect(rafQueue.size).toBe(0);
      expect(roEntry.disconnected).toBe(true);
    } finally {
      vi.stubGlobal('ResizeObserver', origRO);
    }
  });
});

describe('W6.1 BF-574: voice glow/sparkle, 44px image thumb, icon-only perm/queue bar & send auto-stop', () => {
  beforeEach(() => {
    cleanup();
    draftsStore.clearAll();
    streamStore.byConv = {};
    chatStore.messagesByConv = {};
    chatStore.queuedByConv = {};
    presenceStore.byBot = {};
    workspaceStore.bots = [];
    mediaPreviewStore.closeLightbox();
    voiceAsrConfigStore.loaded = true;
    voiceAsrConfigStore.enabled = true;
    voiceAsrConfigStore.language = 'zh';
    voiceAsrConfigStore.formatBullets = false;
    voiceMockState.nextSessionId = 5740;
    voiceMockState.holdStart = false;
    voiceMockState.startResolve = null;
    voiceMockState.stopCalls = 0;
    voiceMockState.cancelCalls = 0;
    mockRpcTransport(async (req) => {
      if (req.method === 'voice.session.start') {
        if (voiceMockState.holdStart) {
          await new Promise<void>((r) => {
            voiceMockState.startResolve = r;
          });
        }
        return { ok: true, result: { ok: true, session_id: ++voiceMockState.nextSessionId } };
      }
      if (req.method === 'voice.session.stop') {
        voiceMockState.stopCalls += 1;
        const sid = voiceMockState.nextSessionId;
        setTimeout(() => {
          void pushRouter.handleMessage({
            topic: TOPICS.TOPIC_VOICE,
            payload: { session_id: sid, conv_id: 5741, state: 'idle', level: 0, speech_active: false, seg_seq: 0, final_text: '', warn_code: 0, err_code: 0 },
          });
        }, 0);
        return { ok: true, result: { ok: true, session_id: sid, flushing: true } };
      }
      if (req.method === 'voice.session.cancel') {
        voiceMockState.cancelCalls += 1;
        return { ok: true, result: { ok: true, cancelled: true } };
      }
      return { ok: true, result: { items: [], msg_id: 1, conv_seq: 1 } };
    });
  });

  afterEach(() => {
    cleanup();
    mediaPreviewStore.closeLightbox();
    mockRpcTransport(null);
    vi.restoreAllMocks();
  });

  it('TC-W61-574-L1-01: zero white cloud, matching voice ring + speaking sparkle & idle 0-frame CSS contracts', async () => {
    const barCss = `${await readUiText('src/components/chat/composer_bar.css')}\n${await readUiText('src/components/chat/composer_bar_popovers.css')}`;
    const voiceCss = await readUiText('src/components/chat/composer_voice_btn.css');

    // White cloud completely removed; 20px border glow preserved
    expect(barCss).not.toContain('.bf-cp-voice-cloud');
    expect(barCss).not.toContain('bf-cloud-breathe');
    expect(barCss).toContain('border-radius: 20px;');

    // Voice button CSS contracts: idle 0-frame, no danger red, matching blue/aurora ring + 5 bars + speaking sparkle + reduced-motion
    expect(voiceCss).toMatch(/\.bf-voice-btn::before,\s*\.bf-voice-btn::after\s*\{[^}]*content:\s*none;[^}]*animation:\s*none;/s);
    expect(voiceCss).not.toContain('244, 63, 94');
    expect(voiceCss).not.toContain('var(--color-danger)');
    expect(voiceCss).toContain('.bf-voice-btn.is-recording::before');
    expect(voiceCss).toContain('.bf-voice-btn.is-recording .bf-voice-wave-bar:nth-child(5)');
    expect(voiceCss).toContain('.bf-voice-btn.is-recording.is-active-level .bf-voice-wave-bar:nth-child(5)');
    expect(voiceCss).toMatch(/\.bf-voice-btn\.is-recording\.is-active-level::after\s*\{[^}]*animation:\s*bf-voice-sparkle/s);
    expect(voiceCss).toContain('@keyframes bf-voice-sparkle');
    expect(voiceCss).toMatch(/@media\s*\(prefers-reduced-motion:\s*reduce\)\s*\{[^}]*\.bf-voice-btn\.is-recording::before[^}]*\.bf-voice-btn\.is-recording\.is-active-level::after/s);

    // Live component check: no cloud in listening or speaking, status label updates properly
    const view = render(ComposerBar, { convId: 5741 });
    const box = screen.getByTestId('composer-bar');
    const voiceBtn = screen.getByTestId('composer-voice-btn');
    await fireEvent.click(voiceBtn);
    await waitFor(() => expect(box.getAttribute('data-voice-phase')).toBe('listening'));
    expect(screen.queryByTestId('composer-voice-cloud')).toBeNull();
    expect(screen.getByTestId('composer-voice-status').textContent).toContain('聆听中');

    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_VOICE,
      payload: { session_id: voiceMockState.nextSessionId, conv_id: 5741, state: 'rec', level: 42, speech_active: true, seg_seq: 0, final_text: '', warn_code: 0, err_code: 0 },
    });
    await tick();
    expect(box.getAttribute('data-voice-phase')).toBe('speaking');
    expect(voiceBtn.classList.contains('is-active-level')).toBe(true);
    expect(screen.queryByTestId('composer-voice-cloud')).toBeNull();
    expect(screen.getByTestId('composer-voice-status').textContent).toContain('正在收音');

    await fireEvent.click(voiceBtn);
    await waitFor(() => expect(box.getAttribute('data-voice-phase')).toBe('idle'));
    expect(voiceBtn.classList.contains('is-active-level')).toBe(false);
    view.unmount();
  });

  it('TC-W61-574-L1-02: 44x44 minimal image thumbnail in composer, fallback on error, normal file chip & untouched bubble', async () => {
    const removedIds: string[] = [];
    const items = [
      {
        id: 'img-1',
        name: 'screenshot.png',
        kind: 'image' as const,
        mime: 'image/png',
        size: 12345,
        path: '/tmp/screenshot.png',
        previewUrl: 'blob:mock-thumb-1',
      },
      {
        id: 'txt-1',
        name: 'notes.txt',
        kind: 'file' as const,
        mime: 'text/plain',
        size: 1024,
        path: '/tmp/notes.txt',
      },
    ];
    const barCss = `${await readUiText('src/components/chat/composer_bar.css')}\n${await readUiText('src/components/chat/composer_bar_popovers.css')}`;
    expect(barCss).toMatch(/\.bf-cp-att\.is-image-thumb\s*\{[^}]*width:\s*44px;[^}]*height:\s*44px;/s);

    const view = render(ComposerAttachmentsBar, {
      items,
      variant: 'composer',
      onRemove: (id: string) => removedIds.push(id),
    });

    // Image item is minimal 44x44 thumb without kind/name/ico labels
    const imgBox = screen.getByTestId('composer-att-thumb-img-1');
    expect(imgBox.classList.contains('is-image-thumb')).toBe(true);
    const imgEl = imgBox.querySelector('img.bf-cp-att-thumb') as HTMLImageElement | null;
    expect(imgEl).toBeTruthy();
    expect(imgBox.querySelector('.bf-cp-att-kind')).toBeNull();
    expect(imgBox.querySelector('.bf-cp-att-name')).toBeNull();
    expect(imgBox.querySelector('.bf-cp-att-ico')).toBeNull();

    // Clicking preview opens mediaPreviewStore.lightbox
    await fireEvent.click(screen.getByTestId('composer-att-preview-img-1'));
    expect(mediaPreviewStore.lightbox).not.toBeNull();
    expect(mediaPreviewStore.lightbox?.name).toBe('screenshot.png');

    // Clicking corner remove fires onRemove
    await fireEvent.click(screen.getByTestId('composer-att-remove-img-1'));
    expect(removedIds).toEqual(['img-1']);

    // Plain file chip keeps icon, kind badge, filename and remove button
    const txtPreviewBtn = screen.getByTestId('composer-att-preview-txt-1');
    expect(txtPreviewBtn.closest('.is-image-thumb')).toBeNull();
    expect(txtPreviewBtn.querySelector('.bf-cp-att-ico')).toBeTruthy();
    expect(txtPreviewBtn.querySelector('.bf-cp-att-kind')).toBeTruthy();
    expect(txtPreviewBtn.querySelector('.bf-cp-att-name')?.textContent).toBe('notes.txt');

    // Image onerror gracefully degrades back to compact file chip
    await fireEvent.error(imgEl!);
    await tick();
    expect(screen.queryByTestId('composer-att-thumb-img-1')).toBeNull();
    expect(screen.getByTestId('composer-att-preview-img-1').querySelector('.bf-cp-att-name')?.textContent).toBe(
      'screenshot.png',
    );
    view.unmount();

    // BF-848 (S1227-070630-POWERPC): variant="bubble" renders pure borderless image thumbnails
    // (0 filename/kind/size/side-download-btn for images) while preserving file cards for non-images.
    const bubbleView = render(ComposerAttachmentsBar, { items, variant: 'bubble' });
    const imgGallery = bubbleView.container.querySelector('[data-testid="msg-image-gallery"]');
    expect(imgGallery).toBeTruthy();
    expect(imgGallery?.getAttribute('data-layout')).toBe('single');
    expect(imgGallery?.querySelector('.bf-msg-img-thumb.bf-msg-att-thumb')).toBeTruthy();
    expect(imgGallery?.querySelector('.bf-msg-att-name')).toBeNull();
    expect(imgGallery?.querySelector('.bf-msg-att-kind')).toBeNull();
    expect(imgGallery?.querySelector('[data-testid="attachment-download-btn"]')).toBeNull();
    expect(bubbleView.container.querySelector('.bf-msg-atts .bf-msg-att-name')?.textContent).toBe('notes.txt');
    bubbleView.unmount();
  });

  it('TC-W61-574-L1-03: icon-only shield perm button & icon-only queue button with nowrap bottom bar', async () => {
    const agySpec = VENDORS.find((v) => v.id === 'agy')!;
    const riskMode = agySpec.perm_modes.find((m) => m.skip_perms || m.id.toLowerCase().includes('turbo') || m.id.toLowerCase().includes('yolo')) ?? agySpec.perm_modes[agySpec.perm_modes.length - 1]!;

    // Safe mode shield
    let openState = false;
    const rPerm = render(ComposerPermPopover, {
      open: openState,
      vendorLabel: agySpec.label,
      modes: agySpec.perm_modes,
      selectedMode: 'default',
      defaultMode: agySpec.default_perm_mode,
      onToggle: () => { openState = !openState; },
      onSelect: () => {},
    });
    const trigger = screen.getByTestId('composer-perm-trigger');
    expect(trigger.querySelectorAll('svg').length).toBe(1);
    expect(trigger.querySelector('svg[data-icon="shield"]')).toBeTruthy();
    expect(trigger.querySelector('svg[data-icon="chevron-down"]')).toBeNull();
    expect(trigger.querySelector('.bf-cp-perm-lbl')).toBeNull();
    expect(trigger.getAttribute('title')).toBeNull();
    expect(trigger.getAttribute('aria-label')).toContain('默认');
    expect(trigger.getAttribute('data-perm-tone')).toBe('safe');

    // Risk mode switches to shield-alert & opens complete popover
    await rPerm.rerender({
      open: true,
      vendorLabel: agySpec.label,
      modes: agySpec.perm_modes,
      selectedMode: riskMode.id,
      defaultMode: agySpec.default_perm_mode,
      onToggle: () => {},
      onSelect: () => {},
    });
    expect(trigger.getAttribute('data-perm-tone')).toBe('risk');
    expect(trigger.getAttribute('data-perm-icon')).toBe('shield-alert');
    expect(trigger.querySelector('svg[data-icon="shield-alert"]')).toBeTruthy();
    expect(screen.getByTestId('composer-perm-popover').classList.contains('is-open')).toBe(true);
    rPerm.unmount();

    // Busy + draft -> pure-icon queue button (corner-down-left) beside arrow-up send, both title=null & non-empty aria-label
    streamStore.beginOptimisticSend(5743, { botId: 10 });
    draftsStore.setText(5743, '补充一条消息');
    const barView = render(ComposerBar, {
      convId: 5743,
      botId: 10,
      initialVendor: 'agy',
      initialModel: 'gemini-4-neon-high',
    });
    const queueBtn = screen.getByTestId('composer-queue-btn');
    expect(queueBtn.querySelector('svg[data-icon="corner-down-left"]')).toBeTruthy();
    expect(queueBtn.getAttribute('title')).toBeNull();
    expect(queueBtn.getAttribute('aria-label')?.trim().length).toBeGreaterThan(0);
    expect(queueBtn.textContent?.trim()).toBe('');
    const sendBtn = screen.getByTestId('composer-send-btn');
    expect(sendBtn.querySelector('svg[data-icon="arrow-up"]')).toBeTruthy();
    expect(sendBtn.getAttribute('title')).toBeNull();
    expect(sendBtn.getAttribute('aria-label')?.trim().length).toBeGreaterThan(0);
    barView.unmount();

    // CSS contract: .bf-cp-bar is flex-wrap: nowrap and never sets overflow: hidden
    const barCss = `${await readUiText('src/components/chat/composer_bar.css')}\n${await readUiText('src/components/chat/composer_bar_popovers.css')}`;
    const barRuleMatch = /\.bf-cp-bar\s*\{([^}]*)\}/.exec(barCss);
    expect(barRuleMatch?.[1]).toContain('flex-wrap: nowrap;');
    expect(barRuleMatch?.[1]).not.toContain('overflow: hidden');
  });

  it('TC-W61-574-L1-04: sending (click, Enter, queue) auto-cancels voice in recording/starting & discards late TOPIC_VOICE(15) pushes', async () => {
    const sentPayloads: string[] = [];

    const view = render(ComposerBar, {
      convId: 5744,
      initialVendor: 'agy',
      initialModel: 'gemini-4-neon-high',
      onSend: async (p: { text: string }) => { sentPayloads.push(p.text); },
    });
    const box = screen.getByTestId('composer-bar');
    const textarea = screen.getByTestId('composer-textarea') as HTMLTextAreaElement;
    const voiceBtn = screen.getByTestId('composer-voice-btn');

    // Case 1: Recording -> click Send cancels voice (5726) and ignores stale session push
    await fireEvent.click(voiceBtn);
    await waitFor(() => expect(box.getAttribute('data-voice-phase')).toBe('listening'));
    const sess1Id = voiceMockState.nextSessionId;
    draftsStore.setText(5744, '点击发送的正文');
    await tick();

    const cancelBefore1 = voiceMockState.cancelCalls;
    await fireEvent.click(screen.getByTestId('composer-send-btn'));
    await waitFor(() => expect(box.getAttribute('data-voice-phase')).toBe('idle'));
    expect(voiceMockState.cancelCalls).toBeGreaterThan(cancelBefore1);
    expect(sentPayloads).toEqual(['点击发送的正文']);
    expect(textarea.value).toBe('');

    // Late TOPIC_VOICE push for cancelled sess1Id MUST NOT leak into cleared textarea
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_VOICE,
      payload: { session_id: sess1Id, conv_id: 5744, state: 'idle', level: 0, speech_active: false, seg_seq: 1, final_text: '杂音回灌', warn_code: 0, err_code: 0 },
    });
    await tick();
    expect(textarea.value).toBe('');
    expect(box.getAttribute('data-voice-phase')).toBe('idle');

    // Case 2: Recording -> Enter key submit cancels recording & discards late push
    await fireEvent.click(voiceBtn);
    await waitFor(() => expect(box.getAttribute('data-voice-phase')).toBe('listening'));
    const sess2Id = voiceMockState.nextSessionId;
    draftsStore.setText(5744, '回车发送的正文');
    await tick();
    const cancelBefore2 = voiceMockState.cancelCalls;
    await fireEvent.keyDown(textarea, { key: 'Enter' });
    await waitFor(() => expect(box.getAttribute('data-voice-phase')).toBe('idle'));
    expect(voiceMockState.cancelCalls).toBeGreaterThan(cancelBefore2);
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_VOICE,
      payload: { session_id: sess2Id, conv_id: 5744, state: 'idle', level: 0, speech_active: false, seg_seq: 1, final_text: '回车迟到杂音', warn_code: 0, err_code: 0 },
    });
    await tick();
    expect(textarea.value).toBe('');

    // Case 3: Busy + Recording -> Direct send cancels recording & discards late push
    streamStore.beginOptimisticSend(5744, { botId: 10 });
    await fireEvent.click(voiceBtn);
    await waitFor(() => expect(box.getAttribute('data-voice-phase')).toBe('listening'));
    const sess3Id = voiceMockState.nextSessionId;
    draftsStore.setText(5744, '忙时直发的正文');
    await tick();
    const cancelBefore3 = voiceMockState.cancelCalls;
    await fireEvent.click(screen.getByTestId('composer-send-btn'));
    await waitFor(() => expect(box.getAttribute('data-voice-phase')).toBe('idle'));
    expect(voiceMockState.cancelCalls).toBeGreaterThan(cancelBefore3);
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_VOICE,
      payload: { session_id: sess3Id, conv_id: 5744, state: 'idle', level: 0, speech_active: false, seg_seq: 1, final_text: '忙时迟到杂音', warn_code: 0, err_code: 0 },
    });
    await tick();
    expect(textarea.value).toBe('');
    streamStore.clearConv(5744);

    // Case 4: Starting state (5724 still pending) -> Send invalidates epoch so delayed start cancels immediately
    voiceMockState.holdStart = true;
    await fireEvent.click(voiceBtn);
    await tick();
    draftsStore.setText(5744, '启动中发送');
    await tick();
    const cancelBefore4 = voiceMockState.cancelCalls;
    await fireEvent.click(screen.getByTestId('composer-send-btn'));
    await tick();
    voiceMockState.startResolve?.();
    await waitFor(() => expect(voiceMockState.cancelCalls).toBeGreaterThan(cancelBefore4));
    expect(box.getAttribute('data-voice-phase')).toBe('idle');

    // Case 5: Fresh voice session after cancelled ones receives TOPIC_VOICE(15) final_text cleanly
    voiceMockState.holdStart = false;
    await fireEvent.click(voiceBtn);
    await waitFor(() => expect(box.getAttribute('data-voice-phase')).toBe('listening'));
    const sess5Id = voiceMockState.nextSessionId;
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_VOICE,
      payload: { session_id: sess5Id, conv_id: 5744, state: 'rec', level: 40, speech_active: true, seg_seq: 1, final_text: '新一轮正常语音', warn_code: 0, err_code: 0 },
    });
    await tick();
    expect(textarea.value).toBe('新一轮正常语音');
    await fireEvent.click(voiceBtn);
    await waitFor(() => expect(box.getAttribute('data-voice-phase')).toBe('idle'));
    view.unmount();
  });
});
