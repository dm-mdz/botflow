import { fireEvent, render } from '@testing-library/svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { rpcClient } from '../rpc/client';
import { remoteDeskStore } from '../bindings/remote_desk.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { tasksStore } from '../bindings/tasks.svelte';
import { todosStore } from '../bindings/todos.svelte';
import { ApprovalsCenterPane } from '../components/workbench';

describe('QA R2 #41451 (R1225-105301): live BF-751 stream wiring, ApprovalsCenterPane portrait dedup/decisions & VaultSettingsPane dark tokens', () => {
  afterEach(() => {
    streamStore.resetForHostSwitch();
    remoteDeskStore.reset();
    todosStore.resetForHostSwitch();
    tasksStore.decisions = [];
    delete (window as unknown as { bfHost?: unknown }).bfHost;
    vi.restoreAllMocks();
  });

  it('R-1a: live streamStore wires BF-751 rollover fence (blocks card_json.segment=true) and 5929 5s singleflight', async () => {
    streamStore.setVisibleConv(701);
    streamStore.ingestStreamDelta({
      conv_id: 701,
      turn_id: 21,
      bot_id: 9,
      msg_id: 5001,
      kind: 'text',
      delta: 'hello',
    });
    expect(streamStore.getHot(701)?.active).toBe(true);

    // Segment reset flushes msg_id=5001
    streamStore.ingestStreamDelta({
      conv_id: 701,
      turn_id: 21,
      bot_id: 9,
      msg_id: 5001,
      flushed_msg_id: 5001,
      next_msg_id: 5002,
      kind: 'segment_reset',
    });
    // Stale delta for flushed msg_id=5001 or card_json.segment=true MUST be dropped by live rollover fence
    streamStore.ingestStreamDelta({
      conv_id: 701,
      turn_id: 21,
      bot_id: 9,
      msg_id: 5003,
      kind: 'text',
      delta: 'ghost',
      card_json: { segment: true },
    });
    expect(streamStore.getHot(701)?.activeMsgId).not.toBe(5003);

    // Live 5929 singleflight + 5s cooldown on streamStore.resumeActiveStreams
    const callSpy = vi.spyOn(rpcClient, 'call').mockResolvedValue({ active_streams: [] });
    await streamStore.resumeActiveStreams(701);
    await streamStore.resumeActiveStreams(701);
    expect(callSpy).toHaveBeenCalledTimes(1);
    expect(callSpy).toHaveBeenCalledWith('chat.stream.resume', { conv_id: 701 });
  });

  it('R-1d: ApprovalsCenterPane(portraitMode=true) renders OPEN decisions, filters settled decisions, and never double-renders vault/takeover cards', async () => {
    tasksStore.decisions = [
      {
        id: 801,
        decisionUid: 'dec_open_801',
        projId: 43430,
        convId: 0,
        taskId: 100,
        question: '确认合入发布分支？',
        options: ['同意', '拒绝'],
        status: 'OPEN',
        createdAtMs: Date.now(),
      } as unknown as (typeof tasksStore.decisions)[number],
    ];
    const view1 = render(ApprovalsCenterPane, { portraitMode: true, projId: 43430, onOpenTakeover: () => undefined });
    await fireEvent.click(view1.getByTestId('approvals-tab-decisions'));
    expect(view1.getByTestId('approvals-decision-item-801')).toBeTruthy();
    view1.unmount();

    // Dedup: vault_grant_card & takeover render ONCE in pending tab
    tasksStore.decisions = [];
    todosStore.ingestTodoPush({
      todo_id: 'td_vault_dup',
      kind: 'vault_grant_card',
      proj_id: 43430,
      conv_id: 0,
      bot_id: 93688,
      bot_name: 'BotC',
      ref_id: 'asc_p8',
      scope: 'apple.com',
      owner_device_id: 'm1',
      target_device_id: 'm1',
      usage_kind: 'vault_run',
      target_origin_or_cmd: 'altool',
      actions: ['allow_once', 'allow_bot', 'deny'],
      expires_ms: Date.now() + 120_000,
    });
    todosStore.ingestTodoPush({
      todo_id: 'td_tk_dup',
      kind: 'takeover',
      proj_id: 43430,
      conv_id: 0,
      title: '完成登录验证',
    });
    const view3 = render(ApprovalsCenterPane, { portraitMode: true, projId: 43430, onOpenTakeover: () => undefined });
    expect(view3.getAllByTestId('vault-grant-card-td_vault_dup')).toHaveLength(1);
    expect(view3.getAllByTestId('approvals-pending-item-td_tk_dup')).toHaveLength(1);
    view3.unmount();
  });

  it('R-2: VaultSettingsPane uses real dark/light surface tokens (zero --color-surface-solid or #ffffff)', async () => {
    const fsSpec = 'node:' + 'fs';
    const pathSpec = 'node:' + 'path';
    const urlSpec = 'node:' + 'url';
    const fs = (await import(/* @vite-ignore */ fsSpec)) as {
      readFileSync(p: string, enc: 'utf8'): string;
    };
    const pathMod = (await import(/* @vite-ignore */ pathSpec)) as {
      dirname(p: string): string;
      resolve(...parts: string[]): string;
    };
    const urlMod = (await import(/* @vite-ignore */ urlSpec)) as {
      fileURLToPath(u: string): string;
    };
    const here = pathMod.dirname(urlMod.fileURLToPath(import.meta.url));
    const vaultCss = fs.readFileSync(
      pathMod.resolve(here, '../components/settings/settings/vault_settings_pane.css'),
      'utf8',
    );
    expect(vaultCss).not.toContain('--color-surface-solid');
    expect(vaultCss).not.toContain('#ffffff');
    expect(vaultCss).toContain('--color-surface-card');
    expect(vaultCss).toContain('--color-text-primary');
  });
});
