// @vitest-environment jsdom
import fs from 'node:fs';
import path from 'node:path';
import { cleanup, fireEvent, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { prefsStore } from '../bindings/prefs.svelte';
import { streamStore } from '../bindings/stream.svelte';
import type { BotItem } from '../bindings/workspace.svelte';
import CompactChatComposer from '../shells/compact/CompactChatComposer.svelte';
import type { CompactBackDetail } from '../shells/compact/compact_back_stack';
import { mockHostBridge, resetTestHarness } from './test_harness';

const UI_SRC = path.resolve(__dirname, '..');

function makeBot(): BotItem {
  return {
    id: 1168,
    botUid: 'bot_1168',
    projId: 1,
    name: 'Director',
    vendor: 'claude',
    model: 'claude-sonnet-4',
    reasoningTier: 'medium',
    approvalMode: 'default',
    roleTier: 'director',
    dmConvId: 11680,
    sortOrder: 1,
    hidden: false,
    retired: false,
    isDefault: true,
  } as unknown as BotItem;
}

describe('P1 BF-1168 (#1501): Portrait CompactChatComposer unified ComposerTelemetryPill SSOT parity', () => {
  beforeEach(() => {
    cleanup();
    resetTestHarness();
    prefsStore.setLang('zh-CN');
    mockHostBridge({ apiBaseUrl: 'http://127.0.0.1:41688', formFactor: 'phone' });
  });

  afterEach(() => {
    cleanup();
    mockHostBridge(null);
    vi.restoreAllMocks();
  });

  it('(a) CompactChatComposer renders unified ComposerTelemetryPill with SegmentedBar, 4-metric telemetry grid, model catalog fallback, live dot, and Compact Context action', async () => {
    const convId = 11680;
    streamStore.byConv = {
      [convId]: {
        active: true,
        botId: 1168,
        contextUsed: 52_400,
        contextSize: 0, // force model catalog fallback (claude-sonnet-4 -> 200k)
        contextModel: 'claude-sonnet-4',
        contextSource: 'actual',
        tps: 48.6,
        ttftMs: 420,
        elapsedMs: 3_400,
        cacheHitRate: 0.76,
      } as never,
    };

    const onCompact = vi.fn();
    render(CompactChatComposer, {
      props: {
        bot: makeBot(),
        projId: 1,
        convId,
        draftText: '',
        isStreaming: true,
        sending: false,
        sendError: null,
        modelChipLabel: 'Sonnet 4',
        permLabel: '默认',
        onDraftChange: vi.fn(),
        onSend: vi.fn(),
        onStop: vi.fn(),
        onCompact,
      },
    });
    await tick();

    const pill = screen.getByTestId('composer-telemetry-pill');
    const pop = screen.getByTestId('composer-telemetry-popover');
    expect(pill.getAttribute('data-has-telemetry')).toBe('true');
    expect(pill.getAttribute('data-context-used')).toBe('52400');
    expect(Number(pill.getAttribute('data-context-size'))).toBeGreaterThanOrEqual(200_000);
    expect(pill.querySelector('.bf-tel-dot')).not.toBeNull();
    expect(pop.classList.contains('is-open')).toBe(false);

    // Open telemetry popover
    await fireEvent.click(pill);
    await tick();
    expect(pill.getAttribute('aria-expanded')).toBe('true');
    expect(pop.classList.contains('is-open')).toBe(true);

    // SegmentedBar + 4-metric grid (Speed / TTFT / Time / Cache) + Compact Context button
    expect(pop.querySelector('[role="progressbar"]')).not.toBeNull();
    const metrics = screen.getByTestId('composer-telemetry-metrics');
    expect(metrics.textContent).toContain('48.6 tok/s');
    expect(metrics.textContent).toContain('420 ms');
    expect(metrics.textContent).toContain('3.4 s');
    expect(metrics.textContent).toContain('76%');

    await fireEvent.click(screen.getByTestId('composer-compact-btn'));
    await tick();
    expect(onCompact).toHaveBeenCalledTimes(1);
    expect(pop.classList.contains('is-open')).toBe(false);
  });

  it('(b) Enforces mutual exclusion with model/perm/add popovers, closeSignal dismissal, and mobile back-stack dismissal', async () => {
    const onPopoverOpen = vi.fn();
    const view = render(CompactChatComposer, {
      props: {
        bot: makeBot(),
        projId: 1,
        convId: 11681,
        draftText: '',
        isStreaming: false,
        sending: false,
        sendError: null,
        modelChipLabel: 'Sonnet 4',
        permLabel: '默认',
        closeSignal: 0,
        onDraftChange: vi.fn(),
        onSend: vi.fn(),
        onStop: vi.fn(),
        onCompact: vi.fn(),
        onPopoverOpen,
      },
    });
    await tick();

    const pill = screen.getByTestId('composer-telemetry-pill');
    const pop = screen.getByTestId('composer-telemetry-popover');

    // Open model popover -> opening telemetry pill MUST close model popover & notify parent
    await fireEvent.click(screen.getByTestId('phone-composer-model-pill'));
    await tick();
    expect(screen.getByTestId('phone-composer-model-popover')).toBeTruthy();

    await fireEvent.click(pill);
    await tick();
    expect(pop.classList.contains('is-open')).toBe(true);
    expect(screen.queryByTestId('phone-composer-model-popover')).toBeNull();

    // Opening add menu MUST close telemetry popover
    await fireEvent.click(screen.getByTestId('phone-composer-attach-btn'));
    await tick();
    expect(screen.getByTestId('phone-add-context-menu')).toBeTruthy();
    expect(pop.classList.contains('is-open')).toBe(false);

    // Opening telemetry pill then firing external closeSignal closes it cleanly
    await fireEvent.click(pill);
    await tick();
    expect(pop.classList.contains('is-open')).toBe(true);

    await view.rerender({
      bot: makeBot(),
      projId: 1,
      convId: 11681,
      draftText: '',
      isStreaming: false,
      sending: false,
      sendError: null,
      modelChipLabel: 'Sonnet 4',
      permLabel: '默认',
      closeSignal: 1,
      onDraftChange: vi.fn(),
      onSend: vi.fn(),
      onStop: vi.fn(),
      onCompact: vi.fn(),
      onPopoverOpen,
    });
    await tick();
    expect(pop.classList.contains('is-open')).toBe(false);

    // Mobile back-stack closes open telemetry popover cleanly
    await fireEvent.click(pill);
    await tick();
    expect(pop.classList.contains('is-open')).toBe(true);
    const backEv = new CustomEvent<CompactBackDetail>('bf:phone-back', { cancelable: true, detail: { source: 'test' } });
    window.dispatchEvent(backEv);
    expect(backEv.defaultPrevented).toBe(true);
    expect(backEv.detail).toMatchObject({ handled: true, layer: 'composer_or_header_popover' });
    await tick();
    expect(pop.classList.contains('is-open')).toBe(false);
  });

  it('(c) Removes all dead ph-composer-ctx-pop / ph-ctx-ring / compact_composer_ring remnants', () => {
    const composerSrc = fs.readFileSync(path.join(UI_SRC, 'shells/compact/CompactChatComposer.svelte'), 'utf8');
    const chatCss = fs.readFileSync(path.join(UI_SRC, 'shells/compact/compact_chat.css'), 'utf8');
    const telCss = fs.readFileSync(path.join(UI_SRC, 'components/chat/composer_telemetry_pill.css'), 'utf8');

    expect(fs.existsSync(path.join(UI_SRC, 'shells/compact/compact_composer_ring.ts'))).toBe(false);
    expect(composerSrc).not.toContain('compact_composer_ring');
    expect(composerSrc).not.toContain('ph-composer-ctx-pop');
    expect(composerSrc).not.toContain('ph-ctx-ring');
    expect(chatCss).not.toContain('.ph-ctx-ring');
    expect(chatCss).not.toContain('.ph-composer-ctx-pop');
    expect(chatCss).not.toContain('.ph-ctx-pop-');
    expect(chatCss).not.toContain('.ph-ctx-compact-btn');
    expect(telCss).toContain('max-width: min(320px, calc(100vw - 24px))');
    expect(telCss).toMatch(/\.bf-cp-tel\s*\{[^}]*flex-shrink:\s*0;[^}]*touch-action:\s*manipulation;/s);
  });
});
