// @vitest-environment jsdom
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { clientDiagRing } from '../lib/client_diag_ring';
import { rpcClient, RpcError } from '../rpc/client';
import { chatStore } from '../bindings/chat.svelte';
import { createConversationRpc, isStrictDmHumanConv, resolveDirectConvIdInList } from '../bindings/chat_history';
import { presenceStore } from '../bindings/presence.svelte';
import { routerStore } from '../bindings/router.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { setCrossNodeUidLookup } from '../bindings/stream_turn_helpers';
import { workspaceStore } from '../bindings/workspace.svelte';
import { findExistingBotConvId, openOrCreateBotConv } from '../app/app_actions';
import { createChatPaneHandlers, isDmPermSendError } from '../components/chat/chat_pane_controller';

describe('Train-3 W1 FE-S4-D: BF-630 (cross-node stream resume) & BF-676 (strict dm_human)', () => {
  const prevBfHost = window.bfHost;

  beforeEach(() => {
    chatStore.resetForHostSwitch();
    streamStore.resetForHostSwitch();
    streamStore.setDocumentHidden(false);
    presenceStore.setDocumentHidden(false);
    presenceStore.byBot = {};
    workspaceStore.bots = [];
    routerStore.projId = 8073;
    routerStore.convId = 0;
    routerStore.activePane = 'chat';
    clientDiagRing.clear();
    setCrossNodeUidLookup(null);
  });

  afterEach(() => {
    window.bfHost = prevBfHost;
    setCrossNodeUidLookup(null);
    vi.restoreAllMocks();
  });

  it('BF-630: controlOnly foreground resume triggers unconditional resume & CLI_STRM CROSS_NODE_RESUME and resolves conv_uid/bot_uid fallback', async () => {
    window.bfHost = { hostPlatform: 'ipad_control_only', isControlOnly: true } as never;
    chatStore.conversations = [
      {
        id: 4001,
        convUid: 'conv_uid_remote_4001',
        projId: 8073,
        title: 'Worker',
        kind: 'dm_human',
        isGroup: false,
        dissolved: false,
        memberBotIds: [701],
      },
    ];
    workspaceStore.bots = [
      { id: 701, botUid: 'bot_uid_remote_701', projId: 8073, name: 'Worker', vendor: 'agy' } as never,
    ];
    setCrossNodeUidLookup({
      hasConvId: (cid) => Boolean(chatStore.getConversation(cid)),
      resolveConvIdByUid: (uid) => chatStore.conversations.find((c) => c.convUid === uid)?.id ?? 0,
      getConvUid: (cid) => chatStore.getConversation(cid)?.convUid ?? '',
      hasBotId: (bid) => Boolean(workspaceStore.getBot(bid)),
      resolveBotIdByUid: (uid) => workspaceStore.bots.find((b) => b.botUid === uid)?.id ?? 0,
      getBotUid: (bid) => workspaceStore.getBot(bid)?.botUid ?? '',
      getConvPrimaryBotId: (cid) => chatStore.getConversation(cid)?.memberBotIds[0] ?? 0,
      isBotBusy: (bid) => presenceStore.isBusy(bid),
    });

    routerStore.convId = 4001;
    streamStore.setVisibleConv(4001, true);

    const resumeSpy = vi.spyOn(streamStore, 'resumeActiveStreams').mockResolvedValue(1);
    streamStore.setDocumentHidden(true);
    streamStore.setDocumentHidden(false);
    await Promise.resolve();
    await Promise.resolve();

    expect(resumeSpy).toHaveBeenCalledWith(4001);
    const diag = clientDiagRing.snapshot(true).find((e) => e.mod === 'CLI_STRM' && e.ev === 'CROSS_NODE_RESUME');
    expect(diag).toBeTruthy();
    expect(diag?.fields.conv).toBe(4001);
    expect(diag?.fields.reason).toBe('foreground');
    expect(diag?.fields.count).toBe(1);

    // Federated numeric ID drift: remote bot_id=99999 & conv_id=88888 resolve via bot_uid & conv_uid
    const ok = presenceStore.ingestTopicBot({
      bot_id: 99999,
      bot_uid: 'bot_uid_remote_701',
      state_name: 'THINKING',
      presence_seq: 12,
      boot_epoch: 1,
      active_conv_id: 88888,
      conv_uid: 'conv_uid_remote_4001',
      active_turn_id: 55,
      exec_device_id: 'desktop-win-01-1',
    });
    expect(ok).toBe(true);
    expect(presenceStore.get(701).state).toBe('THINKING');
    expect(presenceStore.get(701).activeConvId).toBe(4001);
  });

  it('BF-676: strict dm_human never hijacks dm_bot or returns raw botId, calls loadConversations FIRST for Primary self-heal, and passes member_bot_ids to 5907', async () => {
    const dmBotOnly = [
      {
        id: 9001,
        projId: 8073,
        title: 'Worker',
        kind: 'dm_bot',
        isGroup: false,
        dissolved: false,
        memberBotIds: [701, 702],
      },
    ];
    expect(isStrictDmHumanConv(dmBotOnly[0], 8073, 701)).toBe(false);
    expect(resolveDirectConvIdInList(dmBotOnly, 701, 8073, 9001, 'Worker')).toBe(0);

    chatStore.conversations = [...dmBotOnly];
    workspaceStore.bots = [
      { id: 701, projId: 8073, name: 'Worker', vendor: 'agy', dmConvId: 9001 } as never,
    ];
    expect(findExistingBotConvId(8073, 701)).toBeNull();

    // Case 1: loadConversations heals dm_human without calling 5907
    const callOrder: string[] = [];
    const loadSpy = vi.spyOn(chatStore, 'loadConversations').mockImplementation(async () => {
      callOrder.push('list');
      const healed = {
        id: 9500,
        projId: 8073,
        title: 'Worker',
        kind: 'dm_human',
        isGroup: false,
        dissolved: false,
        memberBotIds: [701],
      };
      chatStore.conversations = [...dmBotOnly, healed];
      return chatStore.conversations;
    });
    const createSpy = vi.spyOn(chatStore, 'createConversation');

    const healedId = await openOrCreateBotConv(8073, workspaceStore.bots[0]!);
    expect(healedId).toBe(9500);
    expect(callOrder).toEqual(['list']);
    expect(loadSpy).toHaveBeenCalledWith(8073);
    expect(createSpy).not.toHaveBeenCalled();

    // Case 2: still absent after list -> calls 5907 with kind='dm_human' & member_bot_ids:[bot.id] (never bot_id)
    chatStore.conversations = [...dmBotOnly];
    loadSpy.mockImplementation(async () => dmBotOnly);
    const rpcSpy = vi.spyOn(rpcClient, 'call').mockResolvedValue({
      id: 9600,
      proj_id: 8073,
      kind: 'dm_human',
      title: 'Worker',
      is_group: false,
      member_bot_ids: [701],
    });
    createSpy.mockRestore();

    const createdId = await openOrCreateBotConv(8073, workspaceStore.bots[0]!);
    expect(createdId).toBe(9600);
    const createCall = rpcSpy.mock.calls.find((c) => c[0] === 'chat.conv.create');
    expect(createCall).toBeTruthy();
    const createParams = createCall?.[1] as Record<string, unknown>;
    expect(createParams.kind).toBe('dm_human');
    expect(createParams.is_group).toBe(false);
    expect(createParams.member_bot_ids).toEqual([701]);
    expect('bot_id' in createParams).toBe(false);

    // Direct createConversationRpc check
    const directRes = await createConversationRpc({
      projId: 8073,
      title: 'Worker',
      isGroup: false,
      memberBotIds: [701],
      kind: 'dm_human',
    });
    expect(directRes.kind).toBe('dm_human');
  });

  it('BF-676: ChatPaneController handles DM_PERM on dm_bot in dialog perspective by showing notice and switching to dm_human', async () => {
    expect(isDmPermSendError(new RpcError('chat.msg.send', { code: -100008, name: 'DM_PERM', message: 'DM_PERM' }))).toBe(true);
    expect(isDmPermSendError(new RpcError('chat.msg.send', { code: -10, name: 'DM_PERM', message: 'DM_PERM' }))).toBe(true);

    const bot = { id: 701, projId: 8073, name: 'Worker', vendor: 'agy' } as never;
    const dmBotConv = {
      id: 9001,
      projId: 8073,
      title: 'Worker <-> Peer',
      kind: 'dm_bot',
      isGroup: false,
      dissolved: false,
      memberBotIds: [701, 702],
    };
    const dmHumanConv = {
      id: 9500,
      projId: 8073,
      title: 'Worker',
      kind: 'dm_human',
      isGroup: false,
      dissolved: false,
      memberBotIds: [701],
    };
    chatStore.conversations = [dmBotConv, dmHumanConv];

    const notices: Array<string | null> = [];
    const selectedConvs: number[] = [];
    const handlers = createChatPaneHandlers({
      getProjId: () => 8073,
      getEffectiveConvId: () => 9001,
      getComposerTargetConv: () => dmBotConv,
      getPrimaryBot: () => bot,
      getPerspective: () => 'dialog',
      getActivePerspectiveBot: () => null,
      isSendBlocked: () => false,
      getCombinedMessages: () => [],
      getMsgListRef: () => undefined,
      onSendMessageProp: () => async () => {
        throw new RpcError('chat.msg.send', { code: -100008, name: 'DM_PERM', message: 'DM_PERM' });
      },
      onSelectConvProp: () => (cid) => selectedConvs.push(cid),
      setSendState: () => {},
      setActiveMsgIndex: () => {},
      setActionNotice: (msg) => notices.push(msg),
      enterSession: () => {},
      onHighlightMessage: () => false,
      tr: (k) => k,
    });

    const ok = await handlers.handleComposerSend({
      convId: 9001,
      text: 'hello',
      vendor: 'agy',
      model: 'gemini',
      tier: 'medium',
    });
    expect(ok).toBe(false);
    await Promise.resolve();
    await Promise.resolve();
    expect(notices.some((n) => Boolean(n && n.includes('直连对话')))).toBe(true);
    expect(selectedConvs).toEqual([9500]);
  });
});
