import { cleanup, render } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { mockRpcTransport } from '../../__tests__/test_harness';
import { resolveBotStatusDisplay } from '../../lib/bot_status';
import type { RpcTransportRequest } from '../../rpc/client';
import { uploadPendingDraftAttachments } from '../../components/chat/attachment_uploader';
import ChatPane from '../../components/chat/ChatPane.svelte';
import { resolveComposerDeliveryMode } from '../../components/chat/composer_selection';
import { catalogStore } from '../catalog.svelte';
import { chatStore } from '../chat.svelte';
import { presenceStore } from '../presence.svelte';
import { routerStore } from '../router.svelte';
import { STREAM_HEARTBEAT_TIMEOUT_MS, streamStore } from '../stream.svelte';
import { tasksStore } from '../tasks.svelte';
import { workspaceStore } from '../workspace.svelte';
import { normalizeBot, normalizeProject } from '../workspace_normalizers';

function parseParams(req: RpcTransportRequest): Record<string, unknown> {
  if (!req.bodyBytes || req.bodyBytes.byteLength === 0) return {};
  try {
    const parsed = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as {
      params?: Record<string, unknown>;
    };
    return parsed.params ?? {};
  } catch {
    return {};
  }
}

describe('BF-643-N1..N7 Mid-turn steer stream & status disappearance forensics', () => {
  afterEach(() => {
    vi.useRealTimers();
    cleanup();
    mockRpcTransport(null);
    for (const cid of [64301, 64302, 64303, 64304, 64305, 64306, 64307]) {
      streamStore.clearConv(cid);
    }
    chatStore.conversations = [];
    chatStore.messagesByConv = {};
    chatStore.queuedByConv = {};
    presenceStore.byBot = {};
    workspaceStore.projects = [];
    workspaceStore.bots = [];
    tasksStore.pausedScopes = [];
    catalogStore.harnessDiag = {};
    routerStore.convId = 0;
    routerStore.projId = 0;
  });

  it('Case 1 (N2/N4): mid-turn steer segment flush (same turnUid + activeMsgUid + isSegment=true) never settles active stream or drops subsequent deltas', async () => {
    const convId = 64301;
    const botId = 86883;
    presenceStore.ingestTopicBot({
      bot_id: botId,
      state: 5,
      state_name: 'THINKING',
      active_conv_id: convId,
      active_turn_id: 700,
      turn_uid: 't-1',
      boot_epoch: 100,
      presence_seq: 10,
    });
    streamStore.ingestStreamDelta({
      conv_id: convId,
      turn_id: 700,
      turn_uid: 't-1',
      bot_id: botId,
      msg_id: 901,
      msg_uid: 'm-1',
      kind: 'delta',
      delta: 'Pre-steer output',
    });
    expect(streamStore.getHot(convId)?.active).toBe(true);

    // loadHistory returns M1 with EXACT same turn_uid + msg_uid + status=done + is_segment=true
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.msg.history') {
        return {
          ok: true,
          result: {
            items: [
              {
                id: 901,
                msg_uid: 'm-1',
                conv_id: convId,
                conv_seq: 1,
                sender_role: 'assistant',
                sender_bot_id: botId,
                content: 'Pre-steer output',
                turn_id: 700,
                turn_uid: 't-1',
                status: 'done',
                card_json: JSON.stringify({ segment: true }),
              },
            ],
          },
        };
      }
      return { ok: true, result: {} };
    });

    await chatStore.loadHistory(convId);
    expect(streamStore.getHot(convId)?.active).toBe(true);
    expect(presenceStore.get(botId).state).toBe('THINKING');

    // Server emits turn_segment_reset (even without next_msg_id) + post-steer thinking/tool/delta on SAME turn_uid
    streamStore.ingestStreamDelta({
      conv_id: convId,
      turn_id: 700,
      turn_uid: 't-1',
      bot_id: botId,
      msg_id: 901,
      kind: 'turn_segment_reset',
    });
    streamStore.ingestStreamDelta({
      conv_id: convId,
      turn_id: 700,
      turn_uid: 't-1',
      bot_id: botId,
      kind: 'thinking',
      delta: 'Post-steer thought',
    });
    streamStore.ingestStreamDelta({
      conv_id: convId,
      turn_id: 700,
      turn_uid: 't-1',
      bot_id: botId,
      kind: 'tool',
      tool: { id: 'tc-1', name: 'read_file', status: 'running', summary: 'reading' },
    });
    streamStore.ingestStreamDelta({
      conv_id: convId,
      turn_id: 700,
      turn_uid: 't-1',
      bot_id: botId,
      kind: 'delta',
      delta: 'Post-steer answer',
    });

    expect(streamStore.getHot(convId)?.active).toBe(true);
    expect(presenceStore.get(botId).state).toBe('THINKING');
    const msgs = chatStore.getMessages(convId);
    const liveBubble = msgs.find((m) => m.msgStatus === 'streaming');
    expect(liveBubble).toBeTruthy();
    expect(liveBubble?.content).toContain('Post-steer answer');
    expect(liveBubble?.thinking).toContain('Post-steer thought');
    expect(liveBubble?.toolSteps?.some((t) => t.name === 'read_file')).toBe(true);
  });

  it('Case 2 (N2): turn_trace and msg_updated without card_json never call finishConv or clearLocalBusy during active steered turn', () => {
    const convId = 64302;
    const botId = 86883;
    presenceStore.ingestTopicBot({
      bot_id: botId,
      state: 6,
      state_name: 'TOOL_CALLING',
      active_conv_id: convId,
      active_turn_id: 701,
      turn_uid: 't-1',
      boot_epoch: 100,
      presence_seq: 11,
    });
    streamStore.ingestStreamDelta({
      conv_id: convId,
      turn_id: 701,
      turn_uid: 't-1',
      bot_id: botId,
      msg_id: 910,
      msg_uid: 'm-seg-1',
      kind: 'delta',
      delta: 'seg body',
    });
    // Mark M1 as flushed segment first
    chatStore.ingestMessagePush({
      event: 'msg_created',
      id: 910,
      msg_uid: 'm-seg-1',
      conv_id: convId,
      conv_seq: 1,
      sender_role: 'assistant',
      sender_bot_id: botId,
      content: 'seg body',
      turn_id: 701,
      turn_uid: 't-1',
      status: 'done',
      card_json: JSON.stringify({ segment: true }),
    });

    // Emit turn_trace msg_created + msg_updated on M1 WITHOUT card_json
    chatStore.ingestMessagePush({
      event: 'msg_created',
      id: 911,
      msg_uid: 'm-trace-1',
      conv_id: convId,
      conv_seq: 2,
      sender_role: 'assistant',
      sender_bot_id: botId,
      msg_kind: 'turn_trace',
      content: 'step trace',
      turn_id: 701,
      turn_uid: 't-1',
      status: 'done',
    });
    chatStore.ingestMessagePush({
      event: 'msg_updated',
      id: 910,
      msg_uid: 'm-seg-1',
      conv_id: convId,
      conv_seq: 1,
      sender_role: 'assistant',
      sender_bot_id: botId,
      body_text: 'seg body updated',
      turn_id: 701,
      turn_uid: 't-1',
      status: 'done',
    });

    expect(streamStore.getHot(convId)?.active).toBe(true);
    expect(presenceStore.get(botId).state).toBe('TOOL_CALLING');
  });

  it('Case 3 (N1): local busy hint never permanently locks out same-(bootEpoch, presenceSeq) snapshot or TOPIC_BOT heartbeat', () => {
    const botId = 86883;
    const convId = 64303;
    presenceStore.ingestTopicBot({
      bot_id: botId,
      state: 6,
      state_name: 'TOOL_CALLING',
      active_conv_id: convId,
      boot_epoch: 100,
      presence_seq: 42,
    });
    expect(presenceStore.get(botId).state).toBe('TOOL_CALLING');

    // Simulate soft local clear hint
    presenceStore.clearLocalBusy(botId, convId);
    expect(presenceStore.get(botId).state).toBe('IDLE');
    expect(presenceStore.get(botId).localCleared).toBe(true);

    // Same (bootEpoch=100, presenceSeq=42) via chat.snapshot MUST heal back to TOOL_CALLING
    presenceStore.applySnapshotPresence([
      {
        bot_id: botId,
        state: 6,
        state_name: 'TOOL_CALLING',
        active_conv_id: convId,
        boot_epoch: 100,
        presence_seq: 42,
      },
    ]);
    expect(presenceStore.get(botId).state).toBe('TOOL_CALLING');
    expect(presenceStore.get(botId).localCleared).toBe(false);

    // Clear locally again, verify same-seq TOPIC_BOT heartbeat also heals!
    presenceStore.clearLocalBusy(botId, convId);
    expect(presenceStore.get(botId).state).toBe('IDLE');
    const restored = presenceStore.ingestTopicBot({
      bot_id: botId,
      state: 6,
      state_name: 'TOOL_CALLING',
      active_conv_id: convId,
      boot_epoch: 100,
      presence_seq: 42,
    });
    expect(restored).toBe(true);
    expect(presenceStore.get(botId).state).toBe('TOOL_CALLING');
  });

  it('Case 4 (N6/N1): 120s watchdog reconciles via chat.stream.resume instead of aborting active THINKING/TOOL_CALLING turn or clearing presence', async () => {
    vi.useFakeTimers();
    const convId = 64304;
    const botId = 86883;
    let resumeCalls = 0;

    mockRpcTransport(async (req) => {
      if (req.method === 'chat.stream.resume') {
        resumeCalls += 1;
        return {
          ok: true,
          result: {
            active: true,
            active_stream: {
              conv_id: convId,
              bot_id: botId,
              turn_id: 704,
              turn_uid: 't-1',
              phase: 'thinking',
              active: true,
            },
          },
        };
      }
      return { ok: true, result: {} };
    });

    presenceStore.ingestTopicBot({
      bot_id: botId,
      state: 6,
      state_name: 'TOOL_CALLING',
      active_conv_id: convId,
      active_turn_id: 704,
      boot_epoch: 100,
      presence_seq: 50,
    });
    streamStore.ingestStreamDelta({
      conv_id: convId,
      turn_id: 704,
      turn_uid: 't-1',
      bot_id: botId,
      kind: 'phase',
      phase: 'thinking',
    });

    await vi.advanceTimersByTimeAsync(STREAM_HEARTBEAT_TIMEOUT_MS + 5_000);
    // BF-869: 0 client 120s watchdog timer -> never spuriously aborts active THINKING/TOOL_CALLING turn or clears presence; explicit 5929 reconciles cleanly
    expect(resumeCalls).toBe(0);
    expect(streamStore.getHot(convId)?.active).toBe(true);
    expect(streamStore.getHot(convId)?.errorCode).toBe('');
    expect(presenceStore.get(botId).state).toBe('TOOL_CALLING');
    expect(await streamStore.resumeActiveStreams(convId)).toBe(1);
    expect(resumeCalls).toBe(1);
  });

  it('Case 5 (N6): BF-869 requestVisibleBusySelfHealResume triggers 3s-throttled resumeActiveStreams & turn_snapshot(reason=heartbeat) hydrates directly', async () => {
    const convId = 64305;
    const botId = 86883;
    let resumeCalls = 0;

    mockRpcTransport(async (req) => {
      if (req.method === 'chat.stream.resume') {
        resumeCalls += 1;
        return {
          ok: true,
          result: {
            active: true,
            active_stream: {
              conv_id: convId,
              bot_id: botId,
              turn_id: 705,
              turn_uid: 't-hb-1',
              phase: 'thinking',
              active: true,
            },
          },
        };
      }
      return { ok: true, result: {} };
    });

    routerStore.convId = convId;
    streamStore.setVisibleConv(convId, true);
    expect(streamStore.getHot(convId)).toBeNull();
    expect(streamStore.requestVisibleBusySelfHealResume(convId)).toBe(true);
    expect(streamStore.requestVisibleBusySelfHealResume(convId)).toBe(false);
    expect(streamStore.requestVisibleBusySelfHealResume(convId)).toBe(false);

    await vi.waitFor(() => {
      expect(streamStore.getHot(convId)?.active).toBe(true);
    });
    expect(resumeCalls).toBe(1);
    expect(streamStore.getHot(convId)?.turnUid).toBe('t-hb-1');
  });

  it('Case 6 (N3): consecutive mid-turn sends preserve optimistic user bubbles, keep deliveryMode=steer, survive lagging loadHistory, and guard convId', async () => {
    const convId = 64306;
    const botId = 86883;
    routerStore.projId = 1;
    routerStore.convId = convId;
    chatStore.conversations = [
      { id: convId, projId: 1, title: '主控会话', isGroup: false, dissolved: false, memberBotIds: [botId], unreadCount: 0, pinned: false },
    ];
    presenceStore.ingestTopicBot({
      bot_id: botId,
      state: 5,
      state_name: 'THINKING',
      active_conv_id: convId,
      active_turn_id: 706,
      turn_uid: 't-6',
      boot_epoch: 100,
      presence_seq: 60,
    });
    streamStore.ingestStreamDelta({
      conv_id: convId,
      turn_id: 706,
      turn_uid: 't-6',
      bot_id: botId,
      msg_id: 1001,
      kind: 'delta',
      delta: 'working...',
    });

    let seq = 2;
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.msg.send') {
        const mySeq = seq++;
        return {
          ok: true,
          result: { msg_id: 1000 + mySeq, conv_seq: mySeq, turn_id: 706, actual_delivery_mode: 'steered' },
        };
      }
      if (req.method === 'chat.msg.history') {
        // Lagging Follower history missing U4 (conv_seq=4) and containing flushed segment M1!
        return {
          ok: true,
          result: {
            items: [
              { id: 1001, conv_id: convId, conv_seq: 1, sender_type: 'bot', sender_bot_id: botId, content: 'seg1', turn_id: 706, turn_uid: 't-6', status: 'done', card_json: JSON.stringify({ segment: true }) },
              { id: 1002, conv_id: convId, conv_seq: 2, sender_type: 'human', content: 'U2', status: 'done' },
              { id: 1003, conv_id: convId, conv_seq: 3, sender_type: 'human', content: 'U3', status: 'done' },
            ],
          },
        };
      }
      return { ok: true, result: {} };
    });

    await chatStore.sendMessage(convId, 'U2', { botId, deliveryMode: 'steer' });
    await chatStore.sendMessage(convId, 'U3', { botId, deliveryMode: 'steer' });
    await chatStore.sendMessage(convId, 'U4', { botId, deliveryMode: 'steer' });

    await chatStore.loadHistory(convId);

    const msgs = chatStore.getMessages(convId);
    const userTexts = msgs.filter((m) => m.senderRole === 'user').map((m) => m.content);
    expect(userTexts).toEqual(['U2', 'U3', 'U4']);
    expect(streamStore.getHot(convId)?.active).toBe(true);
    expect(resolveComposerDeliveryMode(true, true)).toBe('steer');
    expect(routerStore.convId).toBe(convId);
  });

  it('Case 7 (N5): resolveBotStatusDisplay fuses active streamStore when presence is IDLE, and ChatPane Bot View resumes active streams', async () => {
    const convId = 64307;
    const botId = 86883;
    const bot = normalizeBot({
      id: botId,
      proj_id: 1,
      name: 'Director',
      vendor: 'agy',
      model: 'gemini-4-neon-high',
      is_manager: true,
    });
    workspaceStore.projects = [normalizeProject({ id: 1, name: 'BF', work_dir: '/repo', manager_bot_id: botId })];
    workspaceStore.bots = [bot];
    chatStore.conversations = [
      { id: convId, projId: 1, title: 'Director', isGroup: false, dissolved: false, memberBotIds: [botId], unreadCount: 0, pinned: false },
    ];

    // Presence is IDLE, but active non-optimistic stream exists for botId -> fused status is thinking/busy (NEVER idle!)
    presenceStore.byBot = {};
    streamStore.ingestStreamDelta({
      conv_id: convId,
      turn_id: 707,
      turn_uid: 't-7',
      bot_id: botId,
      kind: 'phase',
      phase: 'thinking',
    });
    const fused = resolveBotStatusDisplay(bot);
    expect(['thinking', 'busy']).toContain(fused.status);

    // Clear local stream, set presence=TOOL_CALLING, mount ChatPane in perspective='bot' -> resumeActiveStreams invoked!
    streamStore.clearConv(convId);
    chatStore.setPerspective(convId, 'bot');
    presenceStore.ingestTopicBot({
      bot_id: botId,
      state: 6,
      state_name: 'TOOL_CALLING',
      active_conv_id: convId,
      boot_epoch: 100,
      presence_seq: 70,
    });

    const calledMethods: string[] = [];
    mockRpcTransport(async (req) => {
      calledMethods.push(req.method);
      if (req.method === 'chat.msg.history') return { ok: true, result: { items: [] } };
      if (req.method === 'chat.stream.resume') return { ok: true, result: { active: false } };
      return { ok: true, result: {} };
    });

    const view = render(ChatPane, { convId, projId: 1 });
    await tick();
    await Promise.resolve();
    expect(calledMethods).toContain('chat.stream.resume');
    view.unmount();
  });

  it('Case 8 (N7): remote-execution attachment uploader does not bypass upload with raw localPath for <=16MiB images and sends target_device_id/bot_id', async () => {
    const rpcCalls: Array<{ method: string; params: Record<string, unknown> }> = [];
    mockRpcTransport(async (req) => {
      rpcCalls.push({ method: req.method, params: parseParams(req) });
      if (req.method === 'tool.attachment.save') {
        return {
          ok: true,
          result: {
            attachment_id: 'att-remote-1',
            path: '/var/botflow/attachments/img.png',
            name: 'img.png',
            mime_type: 'image/png',
            size_bytes: 204_800,
          },
        };
      }
      return { ok: true, result: {} };
    });

    const saved = await uploadPendingDraftAttachments({
      projId: 1,
      convId: 64301,
      botId: 86883,
      botUid: 'bot_86883',
      targetDeviceId: 'dev_macpc',
      remoteExecution: true,
      attachments: [
        {
          id: 'att-win-1',
          name: 'img.png',
          mime: 'image/png',
          sizeBytes: 204_800,
          localPath: '/tmp/follower_fixture/img.png',
          dataBase64: 'iVBORw0KGgo=',
        },
      ],
    });

    const saveCall = rpcCalls.find((c) => c.method === 'tool.attachment.save');
    expect(saveCall).toBeTruthy();
    expect(saveCall?.params.target_device_id).toBe('dev_macpc');
    expect(saveCall?.params.bot_id).toBe(86883);
    expect(saveCall?.params.bot_uid).toBe('bot_86883');
    expect(saved[0]?.path).toBe('/var/botflow/attachments/img.png');
    expect(saved[0]?.path).not.toContain('/tmp/follower_fixture/');
  });
});
