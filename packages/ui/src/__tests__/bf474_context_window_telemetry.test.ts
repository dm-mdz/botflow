import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, describe, expect, it } from 'vitest';
import { catalogStore } from '../bindings/catalog.svelte';
import { chatStore } from '../bindings/chat.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { workspaceStore, type BotItem } from '../bindings/workspace.svelte';
import ComposerTelemetryPill from '../components/chat/ComposerTelemetryPill.svelte';
import {
  computeContextWindowUsage,
  resolveModelContextWindow,
} from '../components/chat/context_window';
import { mockRpcTransport } from './test_harness';

function makeBot(partial: Partial<BotItem> & { id: number; name: string }): BotItem {
  return {
    projId: 1,
    groupId: null,
    role: 'Engineer',
    vendor: 'agy',
    model: 'gemini-4-neon-high',
    reasoningTier: 'high',
    permMode: 'default',
    isManager: false,
    sortOrder: 0,
    hidden: false,
    pinned: false,
    handoffSummary: '',
    execDeviceId: 'dev-local',
    bindEpoch: 1,
    extraDirs: [],
    ...partial,
  };
}

describe('BF-474: Context window & token telemetry fixes (R1/R2/R4/R7/R8/R10)', () => {
  afterEach(() => {
    cleanup();
    prefsStore.setLang('zh-CN');
    for (const key of Object.keys(streamStore.byConv)) {
      streamStore.clearConv(Number(key));
    }
    chatStore.conversations = [];
    chatStore.messagesByConv = {};
    workspaceStore.bots = [];
  });

  it('R1: ingestTurnMetric preserves contextUsed/contextSize on heartbeat zero packets and allows explicit context_known reset', () => {
    const convId = 47401;
    streamStore.ingestTurnMetric({
      conv_id: convId,
      turn_id: 1,
      bot_id: 10,
      used_tokens: 50_000,
      context_window: 200_000,
      context_source: 'authoritative',
      context_known: true,
    });
    expect(streamStore.get(convId)).toMatchObject({
      contextUsed: 50_000,
      contextSize: 200_000,
      contextRatio: 0.25,
      contextKnown: true,
      contextSource: 'authoritative',
    });

    // Heartbeat with used_tokens: 0 and without context_known: true must NOT wipe occupancy
    streamStore.ingestTurnMetric({
      conv_id: convId,
      turn_id: 2,
      bot_id: 10,
      used_tokens: 0,
      context_window: 0,
      ttft_ms: 215,
      output_tps: 48.5,
    });
    expect(streamStore.get(convId)).toMatchObject({
      contextUsed: 50_000,
      contextSize: 200_000,
      contextRatio: 0.25,
      ttftMs: 215,
      tps: 48.5,
    });

    // Explicit zero with context_known: true (e.g. post-compaction) must reset cleanly
    streamStore.ingestTurnMetric({
      conv_id: convId,
      turn_id: 2,
      bot_id: 10,
      used_tokens: 0,
      context_known: true,
      context_source: 'compacted',
    });
    expect(streamStore.get(convId)).toMatchObject({
      contextUsed: 0,
      contextSize: 200_000,
      contextRatio: 0,
      contextKnown: true,
      contextSource: 'compacted',
    });
  });

  it('R1/R4: terminal stream delta consumes used_tokens/context_window and compaction done updates contextUsed', () => {
    const convId = 47402;
    streamStore.ingestStreamDelta({
      conv_id: convId,
      turn_id: 3,
      bot_id: 11,
      kind: 'done',
      used_tokens: 64_000,
      context_window: 200_000,
      context_source: 'authoritative',
      context_known: true,
    });
    expect(streamStore.get(convId)).toMatchObject({
      active: false,
      contextUsed: 64_000,
      contextSize: 200_000,
      contextSource: 'authoritative',
      contextKnown: true,
    });

    // Native compaction done with after_tokens > 0
    streamStore.ingestStreamDelta({
      conv_id: convId,
      turn_id: 3,
      bot_id: 11,
      kind: 'compaction',
      state: 'done',
      after_tokens: 4_200,
    });
    expect(streamStore.get(convId)).toMatchObject({
      contextUsed: 4_200,
      contextSize: 200_000,
      contextKnown: true,
      contextSource: 'compacted',
    });

    // Compaction phase=done resetting to 0
    streamStore.ingestStreamDelta({
      conv_id: convId,
      turn_id: 3,
      bot_id: 11,
      kind: 'compaction',
      phase: 'done',
      after_tokens: 0,
    });
    expect(streamStore.get(convId)).toMatchObject({
      contextUsed: 0,
      contextKnown: true,
      contextSource: 'compacted',
    });
  });

  it('R2: chatStore.loadHistory hydrates telemetry into ComposerTelemetryPill and guards active/newer turns', async () => {
    const convId = 47403;
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.msg.history') {
        return {
          ok: true,
          result: {
            items: [],
            telemetry: {
              turn_id: 51,
              bot_id: 3,
              used_tokens: 19_014,
              context_window: 1_048_576,
              context_source: 'authoritative',
              context_known: true,
              ttft_ms: 3749,
              output_tps: 132.2,
              cache_hit_rate: 0.8856,
              elapsed_ms: 4044,
            },
          },
        };
      }
      return { ok: true, result: {} };
    });

    await chatStore.loadHistory(convId);
    const st = streamStore.get(convId);
    expect(st).toMatchObject({
      turnId: 51,
      botId: 3,
      contextUsed: 19_014,
      contextSize: 1_048_576,
      contextSource: 'authoritative',
      contextKnown: true,
      ttftMs: 3749,
      tps: 132.2,
      elapsedMs: 4044,
    });

    const view = render(ComposerTelemetryPill, {
      convId,
      vendor: 'agy',
      model: 'gemini-4-neon-high',
    });
    await fireEvent.click(screen.getByTestId('composer-telemetry-pill'));
    const pop = screen.getByTestId('composer-telemetry-popover');
    expect(pop.textContent).toContain('上下文 2%');
    expect(pop.textContent).toContain('19.0K / 1.0M');
    expect(pop.textContent).toContain('132.2 tok/s');
    expect(pop.textContent).toContain('89%');
    view.unmount();

    // Active stream must NOT be overwritten by hydrateConvTelemetry
    streamStore.ingestStreamDelta({
      conv_id: convId,
      turn_id: 52,
      bot_id: 3,
      kind: 'text',
      delta: 'live chunk',
    });
    streamStore.hydrateConvTelemetry(convId, {
      turn_id: 55,
      used_tokens: 99_999,
      context_window: 200_000,
    });
    expect(streamStore.get(convId)?.contextUsed).toBe(19_014);

    // Finish turn 52, then older turn_id 51 telemetry must NOT overwrite newer turn 52
    streamStore.ingestStreamDelta({
      conv_id: convId,
      turn_id: 52,
      bot_id: 3,
      kind: 'done',
      used_tokens: 30_000,
      context_window: 1_048_576,
    });
    streamStore.hydrateConvTelemetry(convId, {
      turn_id: 51,
      used_tokens: 19_014,
      context_window: 1_048_576,
    });
    expect(streamStore.get(convId)?.contextUsed).toBe(30_000);
  });

  it('R4: chatStore.execSlashCommand resets context on /compact handoff_fallback and /clear session_reset', async () => {
    const convId = 47404;
    streamStore.ingestTurnMetric({
      conv_id: convId,
      turn_id: 10,
      bot_id: 1,
      used_tokens: 80_000,
      context_window: 200_000,
    });

    mockRpcTransport(async () => ({
      ok: true,
      result: { ok: true, mode: 'handoff_fallback', output: 'compacted' },
    }));
    await chatStore.execSlashCommand({
      projId: 1,
      convId,
      botId: 1,
      cmd: '/compact',
      args: '',
    });
    expect(streamStore.get(convId)).toMatchObject({
      contextUsed: 0,
      contextKnown: true,
      contextSource: 'compacted',
    });

    // Re-seed usage then test /clear with session_reset: true
    streamStore.ingestTurnMetric({
      conv_id: convId,
      turn_id: 11,
      bot_id: 1,
      used_tokens: 45_000,
      context_window: 200_000,
    });
    mockRpcTransport(async () => ({
      ok: true,
      result: { ok: true, session_reset: true, output: 'cleared' },
    }));
    await chatStore.execSlashCommand({
      projId: 1,
      convId,
      botId: 1,
      cmd: 'clear',
      args: '',
    });
    expect(streamStore.get(convId)).toMatchObject({
      contextUsed: 0,
      contextKnown: true,
      contextSource: 'compacted',
    });
  });

  it('R7: resolveModelContextWindow aligns with backend catalog rules and model switch clears stale contextSize', async () => {
    expect(resolveModelContextWindow('claude-sonnet-4-6[1m]', 'claude')).toBe(1_000_000);
    expect(resolveModelContextWindow('claude-opus-4-6-1m', 'claude')).toBe(1_000_000);
    expect(resolveModelContextWindow('claude-opus-4-6', 'claude')).toBe(200_000);
    expect(resolveModelContextWindow('gemini-4-neon-high', 'agy')).toBe(1_048_576);
    expect(resolveModelContextWindow('carbon-fast', 'agy')).toBe(1_048_576);
    expect(resolveModelContextWindow('gpt-5.4', 'codex')).toBe(1_000_000);
    expect(resolveModelContextWindow('gpt-5.4-mini', 'codex')).toBe(400_000);
    expect(resolveModelContextWindow('gpt-5.4-nano', 'codex')).toBe(400_000);
    expect(resolveModelContextWindow('gpt-5-codex', 'codex')).toBe(400_000);
    expect(resolveModelContextWindow('deepseek-reasoner', 'deepseek')).toBe(131_072);
    expect(resolveModelContextWindow('gemini-2.5-pro', 'opencode')).toBe(1_048_576);
    expect(resolveModelContextWindow('custom-local', 'opencode')).toBe(200_000);

    // Live catalog entry takes priority when context_window > 0
    const prevLive = catalogStore.getLiveModels('claude');
    catalogStore.liveModelsByVendor = {
      ...catalogStore.liveModelsByVendor,
      claude: [{ id: 'claude-custom-500k', display_name: 'Claude 500K', context_window: 500_000 }],
    };
    expect(resolveModelContextWindow('claude-custom-500k', 'claude')).toBe(500_000);
    catalogStore.liveModelsByVendor = { ...catalogStore.liveModelsByVendor, claude: prevLive };

    // Switching model in ComposerTelemetryPill clears stale 1M contextSize immediately
    const convId = 47405;
    streamStore.ingestTurnMetric({
      conv_id: convId,
      turn_id: 1,
      bot_id: 1,
      used_tokens: 50_000,
      context_window: 1_048_576,
    });
    const view = render(ComposerTelemetryPill, {
      convId,
      vendor: 'agy',
      model: 'gemini-4-neon-high',
    });
    expect(screen.getByTestId('composer-telemetry-pill').getAttribute('data-context-size')).toBe(
      '1048576',
    );

    await view.rerender({
      convId,
      vendor: 'claude',
      model: 'claude-sonnet-4-5',
    });
    await waitFor(() => {
      expect(screen.getByTestId('composer-telemetry-pill').getAttribute('data-context-size')).toBe(
        '200000',
      );
    });
    expect(screen.getByTestId('composer-telemetry-popover').textContent).toContain('上下文 25%');
    expect(screen.getByTestId('composer-telemetry-popover').textContent).toContain('50K / 200K');
    view.unmount();
  });

  it('R8: split-billing cache hit rate, zero empty ring arc, unmeasured dash vs compacted 0%, low-ratio <1%, and estimated tooltip', async () => {
    // 1. Split-billing cache hit rate fallback (cached > input)
    const convSplit = 47406;
    streamStore.ingestTurnMetric({
      conv_id: convSplit,
      turn_id: 1,
      bot_id: 1,
      input_tokens: 2_175,
      cached_input_tokens: 16_839,
    });
    expect(streamStore.get(convSplit)?.cacheHitRate).toBeCloseTo(16_839 / (2_175 + 16_839), 4);

    // 2. Empty/unmeasured pill: ring has 0 arc (stroke-dashoffset === 47.124), shows — / 1.0M
    const convEmpty = 47407;
    const emptyView = render(ComposerTelemetryPill, {
      convId: convEmpty,
      vendor: 'agy',
      model: 'gemini-4-neon-high',
    });
    const emptyPill = screen.getByTestId('composer-telemetry-pill');
    const emptyArc = screen.getByTestId('composer-context-ring-arc');
    expect(Number(emptyArc.getAttribute('stroke-dashoffset'))).toBeCloseTo(47.124, 3);
    expect(emptyPill.getAttribute('data-context-tone')).toBe('idle');
    const emptyPop = screen.getByTestId('composer-telemetry-popover');
    expect(emptyPop.textContent).toContain('上下文 —');
    expect(emptyPop.textContent).toContain('— / 1.0M');
    emptyView.unmount();

    // 3. Compacted zero state: clearly shows 0% + 0 / 1.0M with empty ring arc
    const convCompacted = 47408;
    streamStore.applyCompactionReset(convCompacted, 0);
    const compView = render(ComposerTelemetryPill, {
      convId: convCompacted,
      vendor: 'agy',
      model: 'gemini-4-neon-high',
    });
    expect(
      Number(screen.getByTestId('composer-context-ring-arc').getAttribute('stroke-dashoffset')),
    ).toBeCloseTo(47.124, 3);
    const compPop = screen.getByTestId('composer-telemetry-popover');
    expect(compPop.textContent).toContain('上下文 0%');
    expect(compPop.textContent).toContain('0 / 1.0M');
    compView.unmount();

    // 4. Low non-zero usage (1.5K / 1.0M = 0.14%) -> percent=1, label='<1%', estimated tooltip
    const convLow = 47409;
    streamStore.ingestTurnMetric({
      conv_id: convLow,
      turn_id: 1,
      bot_id: 1,
      used_tokens: 1_500,
      context_window: 1_048_576,
      context_source: 'estimated',
      context_known: true,
    });
    const lowUsage = computeContextWindowUsage(streamStore.get(convLow), 1_048_576);
    expect(lowUsage.percent).toBe(1);
    expect(lowUsage.percentLabel).toBe('<1%');
    expect(lowUsage.tone).toBe('ok');

    const lowView = render(ComposerTelemetryPill, {
      convId: convLow,
      vendor: 'agy',
      model: 'gemini-4-neon-high',
    });
    const lowPill = screen.getByTestId('composer-telemetry-pill');
    expect(lowPill.getAttribute('title')).toBeNull();
    expect(lowPill.getAttribute('aria-label')).toContain('（估算）');
    expect(screen.getByTestId('composer-telemetry-popover').textContent).toContain('上下文 <1%');

    // English mode aria-label
    prefsStore.setLang('en-US');
    await waitFor(() => {
      expect(lowPill.getAttribute('aria-label')).toContain('(est.)');
      expect(screen.getByTestId('composer-telemetry-popover').textContent).toContain('Context <1%');
    });
    lowView.unmount();
  });

  it('R10: group chat inferredBot prioritizes streamState.botId over conv.memberBotIds[0]', () => {
    const convId = 47410;
    workspaceStore.bots = [
      makeBot({ id: 101, name: 'ClaudeBot', vendor: 'claude', model: 'claude-sonnet-4-5' }),
      makeBot({ id: 102, name: 'NeonBot', vendor: 'agy', model: 'gemini-4-neon-high' }),
    ];
    chatStore.conversations = [
      {
        id: convId,
        projId: 1,
        title: '研发群聊',
        isGroup: true,
        memberBotIds: [101, 102],
        unreadCount: 0,
        pinned: false,
        dissolved: false,
      },
    ];

    // Before streamState has botId -> falls back to memberBotIds[0] (Claude 200K)
    const beforeView = render(ComposerTelemetryPill, { convId });
    expect(screen.getByTestId('composer-telemetry-pill').getAttribute('data-context-size')).toBe(
      '200000',
    );
    beforeView.unmount();

    // Once bot 102 speaks in group chat -> resolves bot 102 (AGY Neon 1M)
    streamStore.ingestTurnMetric({
      conv_id: convId,
      turn_id: 5,
      bot_id: 102,
      used_tokens: 20_000,
    });
    const afterView = render(ComposerTelemetryPill, { convId });
    expect(screen.getByTestId('composer-telemetry-pill').getAttribute('data-context-size')).toBe(
      '1048576',
    );
    expect(
      screen.getByTestId('composer-telemetry-popover').querySelector('.bf-tel-ctx-head')?.getAttribute('aria-label'),
    ).toContain('Gemini 4 Neon');
    afterView.unmount();
  });

  it('BF-1137: zero native [title] tooltips inside ComposerTelemetryPill and strictly click-only popover CSS (no :hover/:focus-within)', async () => {
    const fsMod = await import(/* @vite-ignore */ ['node', 'fs'].join(':'));
    const pathMod = await import(/* @vite-ignore */ ['node', 'path'].join(':'));
    const convId = 47411;
    streamStore.ingestTurnMetric({
      conv_id: convId,
      turn_id: 1,
      bot_id: 1,
      used_tokens: 12_345,
      context_window: 200_000,
      context_source: 'authoritative',
      context_known: true,
      ttft_ms: 420,
      output_tps: 55.2,
    });

    const view = render(ComposerTelemetryPill, {
      convId,
      vendor: 'claude',
      model: 'claude-sonnet-4-5',
      onCompact: () => {},
    });

    // Zero native browser title attributes anywhere in ComposerTelemetryPill (closed or open)
    expect(view.container.querySelectorAll('[title]').length).toBe(0);
    const pill = screen.getByTestId('composer-telemetry-pill');
    const pop = screen.getByTestId('composer-telemetry-popover');
    expect(pill.getAttribute('aria-label')).toContain('12.3K');
    expect(pop.classList.contains('is-open')).toBe(false);

    await fireEvent.click(pill);
    expect(pop.classList.contains('is-open')).toBe(true);
    expect(view.container.querySelectorAll('[title]').length).toBe(0);
    view.unmount();

    // CSS source guards: click-only (.bf-cp-tel-tip.is-open), ZERO :hover / :focus-within popover rules
    const telCss = fsMod.readFileSync(
      pathMod.resolve(process.cwd(), 'src/components/chat/composer_telemetry_pill.css'),
      'utf8',
    );
    const barCss = fsMod.readFileSync(
      pathMod.resolve(process.cwd(), 'src/components/chat/composer_bar.css'),
      'utf8',
    );
    expect(telCss).not.toContain('.bf-cp-tel-wrap:hover');
    expect(telCss).not.toContain('.bf-cp-tel-wrap:focus-within');
    expect(telCss).toContain('.bf-cp-tel-tip.is-open');
    expect(barCss).not.toContain('.bf-cp-tel-wrap:hover');
    expect(barCss).not.toContain('.bf-cp-tel-wrap:focus-within');
    expect(barCss).toContain('.bf-cp-tel-tip.is-open');
  });
});
