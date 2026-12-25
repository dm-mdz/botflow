import 'dart:convert';

import 'package:botflow_portable/shared/proto/gen/rpc.gen.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/chat_state.dart';
import 'package:botflow_portable/shared/state/todos_tasks_state.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:flutter_test/flutter_test.dart';

import 'support/test_fixtures.dart';

class _ContractSpyCall {
  const _ContractSpyCall({
    required this.method,
    required this.params,
    required this.linkId,
  });

  final String method;
  final Map<String, Object?> params;
  final int? linkId;
}

class _C11ContractSpyRpc implements PortableRpcClient {
  final List<_ContractSpyCall> calls = <_ContractSpyCall>[];

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
  }) async {
    calls.add(
      _ContractSpyCall(
        method: method,
        params: Map<String, Object?>.from(params),
        linkId: linkId,
      ),
    );
    switch (method) {
      case 'task.create':
        // Real C11 bf__task_on_create returns {id, task_uid, status} without `ok`.
        return <String, Object?>{
          'id': 301,
          'task_uid': 'task-301',
          'status': 'TODO',
        };
      case 'task.list':
        // Real C11 bf__task_on_list returns {items: [{id, title, status, paused}]}.
        return <String, Object?>{
          'items': <Object?>[
            <String, Object?>{
              'id': 501,
              'title': 'C11 后端联调',
              'status': 'IN_PROGRESS',
              'paused': false,
            },
            <String, Object?>{
              'id': 502,
              'title': '等待验收报告',
              'status': 'BLOCKED',
              'paused': false,
            },
            <String, Object?>{
              'id': 503,
              'title': '协议冻结',
              'status': 'DONE',
              'paused': false,
            },
          ],
        };
      case 'task.accept':
      case 'task.reject':
      case 'task.update':
      case 'task.submit':
      case 'task.decision.answer':
      case 'chat.proj.update':
        return <String, Object?>{'ok': true};
      case 'task.decision.list':
        return <String, Object?>{
          'items': <Object?>[
            <String, Object?>{
              'id': 801,
              'title': '是否开启严格契约校验',
              'status': 'PENDING',
            },
          ],
        };
      case 'task.schedule.upsert':
        // Real C11 returns {id, sched_uid, next_run_ms, triggered_now} without `ok`.
        return <String, Object?>{
          'id': 901,
          'sched_uid': 'sched-901',
          'next_run_ms': 1765000000000,
          'triggered_now': false,
        };
      case 'chat.msg.history':
        // Real C11 bf__chat_on_msg_list returns {has_more, items: [...]}.
        return <String, Object?>{
          'has_more': true,
          'items': <Object?>[
            <String, Object?>{
              'id': 7001,
              'conv_seq': 10,
              'sender_type': 'human',
              'msg_kind': 'text',
              'body_text': '请核对任务契约',
              'queue_state': 'delivered',
            },
            <String, Object?>{
              'id': 7002,
              'conv_seq': 11,
              'sender_type': 'bot',
              'msg_kind': 'text',
              'body_text': '已全部对齐 C11 派发器',
              'queue_state': 'delivered',
            },
          ],
        };
      case 'chat.msg.search':
        // Real C11 bf__chat_on_search returns {total, items: [{msg_id, conv_id, conv_seq, snippet}]}.
        return <String, Object?>{
          'total': 1,
          'items': <Object?>[
            <String, Object?>{
              'msg_id': 7002,
              'conv_id': 101,
              'conv_seq': 11,
              'snippet': '...已全部对齐 C11 派发器...',
            },
          ],
        };
      case 'chat.slash.exec':
        return <String, Object?>{'ok': true, 'message': '已执行'};
      case 'chat.conv.create':
        // Real C11 bf__chat_on_id returns {id} without `ok`.
        return <String, Object?>{'id': 955};
      case 'chat.mem.get':
      case 'chat.mem.set':
        // Real C11 bf__chat_on_mem returns {scope, bot_id, content, rune_count} without `ok`.
        return <String, Object?>{
          'scope': 'bot',
          'bot_id': params['bot_id'] ?? 101,
          'content': params['content'] ?? 'C11 真实记忆正本',
          'rune_count': 10,
        };
      default:
        return <String, Object?>{'ok': true};
    }
  }

  @override
  Future<Map<String, Object?>> callSensitive(
    int linkId,
    String method,
    Map<String, Object?> params,
  ) =>
      call(method, params, linkId: linkId);
}

void main() {
  test(
    'TodosTasksNotifier task RPCs send C11 wire keys (bot_id/desc/id) and parse C11 payloads',
    () async {
      final _C11ContractSpyRpc spy = _C11ContractSpyRpc();
      final TodosTasksNotifier notifier =
          TodosTasksNotifier(buildInitialTodosTasksState(), rpc: spy);

      // botId <= 0 must be rejected locally without hitting wire.
      final PortableTaskItem? invalid = await notifier.createTask(
        projId: 1,
        botId: 0,
        title: '非法任务',
      );
      expect(invalid, isNull);
      expect(spy.calls, isEmpty);

      // task.create(6146): integer bot_id + desc, zero assignee_bot string, parses {id}.
      final PortableTaskItem? created = await notifier.createTask(
        projId: 1,
        botId: 102,
        title: '修复 P0-6 契约',
        desc: '按 bf_rpc_dispatch_task.c 对齐',
        assigneeBot: '代码工匠',
      );
      expect(created, isNotNull);
      expect(created!.id, 301);
      expect(created.botId, 102);
      expect(created.desc, '按 bf_rpc_dispatch_task.c 对齐');
      expect(created.status, PortableTaskStatus.pending);

      final _ContractSpyCall createCall = spy.calls.single;
      expect(createCall.method, 'task.create');
      expect(createCall.linkId, BfRpcIds.taskCreate);
      expect(createCall.params['proj_id'], 1);
      expect(createCall.params['bot_id'], 102);
      expect(createCall.params['bot_id'], isA<int>());
      expect(createCall.params['title'], '修复 P0-6 契约');
      expect(createCall.params['desc'], '按 bf_rpc_dispatch_task.c 对齐');
      expect(createCall.params.containsKey('assignee_bot'), isFalse);

      // task.update(6152) / task.submit(6147) / task.accept(6148) / task.reject(6149): integer `id`.
      expect(
        await notifier.updateTask(
          taskId: 301,
          title: '修复 P0-6 契约（修订）',
          status: 'IN_PROGRESS',
          upstreamId: 12,
        ),
        isTrue,
      );
      expect(await notifier.submitTask(taskId: 301, note: '自测通过'), isTrue);
      expect(await notifier.acceptTask(301), isTrue);
      expect(
        await notifier.rejectTask(taskId: 301, reason: '补齐契约单测断言'),
        isTrue,
      );
      // Empty reject reason must not send RPC.
      expect(await notifier.rejectTask(taskId: 301, reason: '   '), isFalse);

      final _ContractSpyCall updateCall = spy.calls
          .firstWhere((_ContractSpyCall c) => c.method == 'task.update');
      expect(updateCall.linkId, BfRpcIds.taskUpdate);
      expect(updateCall.params['id'], 301);
      expect(updateCall.params['upstream_id'], 12);
      expect(updateCall.params.containsKey('task_id'), isFalse);

      final _ContractSpyCall submitCall = spy.calls
          .firstWhere((_ContractSpyCall c) => c.method == 'task.submit');
      expect(submitCall.linkId, BfRpcIds.taskSubmit);
      expect(submitCall.params['id'], 301);
      expect(submitCall.params['note'], '自测通过');
      expect(submitCall.params.containsKey('task_id'), isFalse);

      final _ContractSpyCall acceptCall = spy.calls
          .firstWhere((_ContractSpyCall c) => c.method == 'task.accept');
      expect(acceptCall.linkId, BfRpcIds.taskAccept);
      expect(acceptCall.params['id'], 301);
      expect(acceptCall.params.containsKey('task_id'), isFalse);

      final _ContractSpyCall rejectCall = spy.calls
          .firstWhere((_ContractSpyCall c) => c.method == 'task.reject');
      expect(rejectCall.linkId, BfRpcIds.taskReject);
      expect(rejectCall.params['id'], 301);
      expect(rejectCall.params['reason'], '补齐契约单测断言');
      expect(rejectCall.params.containsKey('task_id'), isFalse);

      // task.list(6145) normalizes C11 uppercase statuses.
      await notifier.loadTasks(projId: 1);
      final List<PortableTaskItem> projTasks = notifier.state.tasks
          .where((PortableTaskItem t) => t.projId == 1)
          .toList();
      expect(projTasks.map((PortableTaskItem t) => t.id), <int>[501, 502, 503]);
      expect(
        projTasks.map((PortableTaskItem t) => t.status),
        <PortableTaskStatus>[
          PortableTaskStatus.inProgress,
          PortableTaskStatus.blocked,
          PortableTaskStatus.done,
        ],
      );

      // task.decision.list / answer + task.schedule.upsert
      await notifier.refreshDecisions(projId: 1);
      expect(notifier.state.decisions.single.id, '801');
      expect(
        await notifier.answerDecision(
          decisionId: '801',
          option: '方案 A',
          note: '立即执行',
        ),
        isTrue,
      );
      final _ContractSpyCall answerCall = spy.calls.firstWhere(
        (_ContractSpyCall c) => c.method == 'task.decision.answer',
      );
      expect(answerCall.params['id'], 801);
      expect(answerCall.params['opt'], '方案 A');
      expect(answerCall.params['note'], '立即执行');

      final bool schedOk = await notifier.upsertSchedule(
        projId: 1,
        botId: 102,
        name: '夜间契约回归',
        cronExpr: '0 2 * * *',
        botName: '代码工匠',
      );
      expect(schedOk, isTrue);
      expect(notifier.state.schedules.first.id, 901);
      final _ContractSpyCall schedCall = spy.calls.firstWhere(
        (_ContractSpyCall c) => c.method == 'task.schedule.upsert',
      );
      expect(schedCall.params['proj_id'], 1);
      expect(schedCall.params['bot_id'], 102);
      expect(schedCall.params['expr'], '0 2 * * *');
      expect(schedCall.params['prompt'], '夜间契约回归');
    },
  );

  test(
    'ChatNotifier and WorkspaceNotifier parse C11 history/search/mem/conv/proj/slash payloads',
    () async {
      final _C11ContractSpyRpc spy = _C11ContractSpyRpc();
      final ChatNotifier chat = ChatNotifier(buildInitialChatState(), rpc: spy);
      final WorkspaceNotifier ws =
          WorkspaceNotifier(buildInitialWorkspaceState(), rpc: spy);

      // chat.msg.history(5911) parses {has_more, items: [{id, conv_seq, sender_type, body_text}]}
      final bool hasMore = await chat.loadHistory(
        convId: 101,
        botDisplayName: '架构师 Bot',
      );
      expect(hasMore, isTrue);
      final List<ChatMessage> msgs = chat.state.messagesFor(101);
      expect(
        msgs.any(
          (ChatMessage m) =>
              m.convSeq == 10 && m.isUser && m.content == '请核对任务契约',
        ),
        isTrue,
      );
      expect(
        msgs.any(
          (ChatMessage m) =>
              m.convSeq == 11 && !m.isUser && m.content == '已全部对齐 C11 派发器',
        ),
        isTrue,
      );

      // chat.msg.search(5912) parses {total, items: [{msg_id, conv_id, conv_seq, snippet}]}
      final List<ChatSearchHit> hits = await chat.searchMessages(
        projId: 1,
        convId: 101,
        query: 'C11',
      );
      expect(hits.length, 1);
      expect(hits.single.msgId, 7002);
      expect(hits.single.convId, 101);
      expect(hits.single.convSeq, 11);
      expect(hits.single.snippet, contains('C11'));

      // chat.slash.exec(5926) sends `cmd` (not `command`).
      final String? slashRes = await chat.executeSlashCommand(
        projId: 1,
        convId: 101,
        botId: 101,
        rawCommand: '/compact keep-recent',
      );
      expect(slashRes, isNotNull);
      final _ContractSpyCall slashCall = spy.calls
          .firstWhere((_ContractSpyCall c) => c.method == 'chat.slash.exec');
      expect(slashCall.params['cmd'], '/compact');
      expect(slashCall.params['args'], 'keep-recent');
      expect(slashCall.params.containsKey('command'), isFalse);

      // chat.proj.update(5891) sends `id` + JSON-encoded `stages_json`.
      expect(
        await ws.updateProject(
          projId: 1,
          stages: const <ProjectStage>[
            ProjectStage(id: 's1', title: '契约对账', completed: true),
          ],
        ),
        isTrue,
      );
      final _ContractSpyCall projCall = spy.calls
          .firstWhere((_ContractSpyCall c) => c.method == 'chat.proj.update');
      expect(projCall.params['id'], 1);
      expect(projCall.params['stages_json'], isA<String>());
      final List<Object?> decodedStages =
          jsonDecode(projCall.params['stages_json']! as String)
              as List<Object?>;
      expect(decodedStages.length, 1);

      // chat.conv.create(5907) sends `kind` + `bots` and parses {id} without `ok`.
      final ConversationItem? groupConv = await ws.createConversation(
        projId: 1,
        title: '契约联调群',
        isGroup: true,
        memberBotIds: const <int>[101, 102],
      );
      expect(groupConv, isNotNull);
      expect(groupConv!.id, 955);
      final _ContractSpyCall convCall = spy.calls
          .firstWhere((_ContractSpyCall c) => c.method == 'chat.conv.create');
      expect(convCall.params['kind'], 'named_group');
      expect(convCall.params['bots'], <int>[101, 102]);

      // chat.mem.get(5915) / chat.mem.set(5916) accept C11 {scope, bot_id, content, rune_count} without `ok`.
      final String? loadedMem = await ws.loadBotMemory(101);
      expect(loadedMem, 'C11 真实记忆正本');
      final String? saveErr = await ws.saveBotMemory(
        botId: 101,
        content: '更新后的 C11 记忆',
      );
      expect(saveErr, isNull);
      expect(ws.state.botById(101)?.memorySummary, '更新后的 C11 记忆');
    },
  );
}
