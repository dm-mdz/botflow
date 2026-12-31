import { render } from '@testing-library/svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { buildBotUpdateDiffPayload } from '@botflow/core/state/workspace';
import {
  parseInteractionContextRows,
  resolveInteractionExpiryState,
  SETTLED_INTERACTION_MAX_SIZE,
  SETTLED_INTERACTION_TTL_MS,
  SettledInteractionCache,
} from '@botflow/core/state/approvals';
import { rpcClient } from '../rpc/client';
import { tasksStore } from '../bindings/tasks.svelte';
import { todosStore } from '../bindings/todos.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import InteractionHost from '../components/chat/InteractionHost.svelte';

describe('BF-753 Diff-Only Bot Update & BF-754 Interaction Expiry / Context Guard', () => {
  afterEach(() => {
    todosStore.resetForHostSwitch();
    tasksStore.decisions = [];
    vi.restoreAllMocks();
  });

  it('BF-753: builds strict diff-only 5900 payload and enforces Tier-1 mobile guard', async () => {
    const cur = {
      name: 'Alpha',
      vendor: 'agy',
      model: 'gemini-4-neon-high',
      vaultFillTerm: true,
      vaultFillBrowser: false,
    };
    const diff = buildBotUpdateDiffPayload(
      93686,
      cur,
      { name: 'Beta', vendor: 'agy', model: 'gemini-4-neon-high', vaultFillTerm: true },
    );
    expect(diff.hasChanges).toBe(true);
    expect(diff.payload).toEqual({ id: 93686, bot_id: 93686, name: 'Beta' });

    // Tier-1 mobile guard strips privileged fields like model/vaultFillBrowser
    const tier1 = buildBotUpdateDiffPayload(
      93686,
      cur,
      { name: 'Gamma', model: 'gpt-5', vaultFillBrowser: true },
      { tier1Only: true },
    );
    expect(tier1.payload).toEqual({ id: 93686, bot_id: 93686, name: 'Gamma' });

    // Wire check into workspaceStore.updateBot: no-op patch sends ZERO RPCs
    const callSpy = vi.spyOn(rpcClient, 'call').mockResolvedValue({ ok: true });
    workspaceStore.bots = [
      {
        id: 55,
        projId: 1,
        name: 'WorkerA',
        role: 'dev',
        vendor: 'agy',
        model: 'gemini-4-neon-high',
        permMode: 'turbo',
        vaultFillTerm: true,
        vaultFillBrowser: false,
      } as (typeof workspaceStore.bots)[number],
    ];
    await workspaceStore.updateBotDiff(55, { name: 'WorkerA', model: 'gemini-4-neon-high' });
    expect(callSpy).not.toHaveBeenCalled();

    await workspaceStore.updateBotDiff(55, { name: 'WorkerB', model: 'gemini-4-neon-high' });
    expect(callSpy).toHaveBeenCalledTimes(1);
    expect(callSpy).toHaveBeenCalledWith('chat.bot.update', { id: 55, bot_id: 55, name: 'WorkerB' });
  });

  it('BF-754: eliminates 16ms expiry race with inFlightSubmitIds lock and enforces LRU 512 / 120s settled cache', () => {
    const inFlight = new Set<string>(['td_1']);
    // Even if serverNowMs crosses expiresMs by 16ms while submitting, status stays 'submitting' (not 'expired')
    const submitting = resolveInteractionExpiryState({ id: 'td_1', expiresMs: 100_000 }, 100_016, inFlight);
    expect(submitting.status).toBe('submitting');
    expect(submitting.canSubmit).toBe(false);

    // Without in-flight lock, expiresMs <= serverNowMs becomes 'expired'
    const expired = resolveInteractionExpiryState({ id: 'td_2', expiresMs: 100_000 }, 100_001, inFlight);
    expect(expired.status).toBe('expired');
    expect(expired.canSubmit).toBe(false);

    // LRU 512 + 120s TTL
    const cache = new SettledInteractionCache();
    for (let i = 0; i < SETTLED_INTERACTION_MAX_SIZE + 5; i += 1) {
      cache.markSettled(`td_${i}`, 1_000 + i);
    }
    expect(cache.size).toBe(SETTLED_INTERACTION_MAX_SIZE);
    expect(cache.isSettled('td_0', 2_000)).toBe(false);
    expect(cache.isSettled(`td_${SETTLED_INTERACTION_MAX_SIZE + 4}`, 2_000)).toBe(true);
    expect(
      cache.isSettled(`td_${SETTLED_INTERACTION_MAX_SIZE + 4}`, 2_000 + SETTLED_INTERACTION_TTL_MS),
    ).toBe(false);
  });

  it('BF-754: parses options_json.context and renders structured rows + expiry banner in InteractionHost', () => {
    const rows = parseInteractionContextRows(
      JSON.stringify({
        context: [
          { key: 'host', label: '目标宿主', value: 'mrzdeMac-Mini', monospace: true },
          { key: 'op', label: '操作', value: 'cmd.run' },
        ],
      }),
    );
    expect(rows).toHaveLength(2);
    expect(rows[0]).toEqual({ key: 'host', label: '目标宿主', value: 'mrzdeMac-Mini', monospace: true });

    const pastMs = Date.now() - 5_000;
    todosStore.ingestTodoPush({
      todo_id: 'td_ctx_1',
      proj_id: 43430,
      conv_id: 9001,
      kind: 'approval',
      title: '审批命令执行',
      expires_ms: pastMs,
      options_json: JSON.stringify({
        context: [{ key: 'cwd', label: '工作目录', value: '/repo/src', monospace: true }],
      }),
    });

    const view = render(InteractionHost, {
      projId: 43430,
      convId: 9001,
      onOpenWorkbenchTab: () => undefined,
    });
    expect(view.getByTestId('interaction-context-rows').textContent).toContain('/repo/src');
    expect(view.getByTestId('interaction-expired-banner')).toBeTruthy();
  });
});
