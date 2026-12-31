import { afterEach, describe, expect, it, vi } from 'vitest';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { chatStore } from '../bindings/chat.svelte';
import { workspaceStore, type ProjectItem } from '../bindings/workspace.svelte';
import { applyBotPushEvent } from '../bindings/workspace_push';
import { mockRpcTransport } from './test_harness';

describe('BF-544: Bot/Conv real-time lifecycle push & zero projId=0 ghost convs', () => {
  afterEach(() => {
    mockRpcTransport(null);
    workspaceStore.bots = [];
    workspaceStore.projects = [];
    chatStore.conversations = [];
    vi.useRealTimers();
  });

  it('TC-W3-544-L1-02: workspace_push handles bot_created upsert, incomplete fallback, unknown bot_updated & bot_deleted removal', () => {
    let bots = workspaceStore.bots;
    const reloadSpy = vi.fn();
    const proj7: ProjectItem = {
      id: 7,
      projUid: 'p7',
      name: 'P7',
      description: '',
      workspacePath: '/p',
      archived: false,
      managerBotId: 1,
      stages: [],
      homeModulesOrder: [],
    };
    const ctx = {
      getProjects: () => [proj7],
      setProjects: () => {},
      getBots: () => bots,
      setBots: (next: typeof bots) => {
        bots = next;
      },
      getRoles: () => [],
      setRoles: () => {},
      scheduleSyncReload: reloadSpy,
    };

    // 1) Complete bot_created -> immediately upserted, no reload needed
    applyBotPushEvent(
      {
        event: 'bot_created',
        bot_id: 42,
        proj_id: 7,
        name: '架构·w3-arch',
        role: '架构师',
        vendor: 'agy',
        model: 'gemini-4-neon-high',
        effort: 'high',
        perm_mode: 'default',
        dm_conv_id: 108,
        sort_order: 5,
      },
      ctx,
    );
    expect(bots.some((b) => b.id === 42 && b.name === '架构·w3-arch' && b.dmConvId === 108)).toBe(true);
    expect(reloadSpy).not.toHaveBeenCalled();

    // 2) Incomplete bot_created (missing dm_conv_id) -> still upserts AND schedules fallback sync
    applyBotPushEvent(
      { event: 'bot_created', bot_id: 43, proj_id: 7, name: '测试·w3-qa' },
      ctx,
    );
    expect(bots.some((b) => b.id === 43)).toBe(true);
    expect(reloadSpy).toHaveBeenCalledTimes(1);

    // 3) bot_updated for unknown bot -> schedules sync reload instead of silently dropping
    applyBotPushEvent({ event: 'bot_updated', bot_id: 999, name: 'Ghost' }, ctx);
    expect(reloadSpy).toHaveBeenCalledTimes(2);

    // 4) bot_deleted -> immediately removed
    applyBotPushEvent({ event: 'bot_deleted', bot_id: 42, proj_id: 7 }, ctx);
    expect(bots.some((b) => b.id === 42)).toBe(false);
  });

  it('TC-W3-544-L1-03: TOPIC_CONV accepts valid proj_id>0 conv_created and rejects proj_id<=0 ghost convs', async () => {
    vi.useFakeTimers();
    const listCalls: string[] = [];
    mockRpcTransport(async (req) => {
      listCalls.push(req.method);
      return { ok: true, result: { items: [] } };
    });
    chatStore.init();

    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_CONV,
      payload: {
        event: 'conv_created',
        conv_id: 108,
        proj_id: 12,
        kind: 'dm_human',
        title: '架构·w3-arch',
        member_bot_ids: [42],
      },
    });
    expect(chatStore.conversations.some((c) => c.id === 108 && c.projId === 12)).toBe(true);

    // Malformed conv_created missing proj_id (proj_id = 0) MUST NOT create a ghost conv
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_CONV,
      payload: { event: 'conv_created', conv_id: 109, title: 'Ghost' },
    });
    expect(chatStore.conversations.filter((c) => !c.projId || c.projId <= 0)).toHaveLength(0);
    expect(chatStore.conversations.some((c) => c.id === 109)).toBe(false);
  });
});
