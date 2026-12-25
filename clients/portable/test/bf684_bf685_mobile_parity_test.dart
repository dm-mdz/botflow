import 'dart:async';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/chat_push_wire_parser.dart';
import 'package:botflow_portable/shared/state/chat_send_reducers.dart';
import 'package:botflow_portable/shared/state/chat_state.dart';
import 'package:botflow_portable/shared/state/cluster_state.dart';
import 'package:botflow_portable/shared/state/todos_tasks_state.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/widgets/composer_model_popover.dart';
import 'package:botflow_portable/shared/widgets/composer_model_popover_footer.dart';

import 'support/test_fixtures.dart';

class _SpyTaskRpc implements PortableRpcClient {
  final List<Map<String, Object?>> calls = <Map<String, Object?>>[];
  Map<String, Object?> Function(Map<String, Object?> params)? onTaskList;
  Future<Map<String, Object?>> Function()? onNodes;

  int requests(String method, int linkId) => calls
      .where((Map<String, Object?> c) => c['method'] == method && c['linkId'] == linkId)
      .length;

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
  }) async {
    calls.add(<String, Object?>{'method': method, 'params': params, 'linkId': linkId});
    if (method == 'task.list' && onTaskList != null) {
      return onTaskList!(params);
    }
    if (method == 'dev.node.list' && onNodes != null) return onNodes!();
    return const <String, Object?>{'ok': true};
  }

  @override
  Future<Map<String, Object?>> callSensitive(
    int linkId,
    String method,
    Map<String, Object?> params,
  ) async =>
      const <String, Object?>{'ok': true};
}

Future<ProviderContainer> _mountPopover(
  WidgetTester tester,
  _SpyTaskRpc rpc, {
  String device = '',
  bool tiers = false,
}) async {
  final ProviderContainer container = ProviderContainer(
    overrides: buildTestFixtureOverrides(rpcClient: rpc),
  );
  addTearDown(container.dispose);
  container.read(clusterProvider.notifier).replaceState(const ClusterState.empty());
  // A single AGY sibling has no independent tier or service footer.
  const String model = 'gemini-4-neon-high';
  if (!tiers) {
    container.read(catalogModelsProvider.notifier).applyCatalogListResponse(
      const <String, Object?>{
        'ok': true,
        'vendors': <Object?>[
          <String, Object?>{'id': 'agy', 'models_live': true, 'default_model': model},
        ],
        'models': <Object?>[
          <String, Object?>{'vendor': 'agy', 'id': model, 'display_name': 'Gemini Neon (High)'},
        ],
      },
    );
  }
  final BotItem bot = BotItem(
    id: 371720, projId: 1, groupId: 1, name: 'Test', roleTitle: 'Worker',
    vendorId: 'agy', modelId: tiers ? 'gemini-2.5-pro' : model,
    permMode: 'default', execDeviceId: device, bindEpoch: 1,
  );
  await tester.pumpWidget(UncontrolledProviderScope(
    container: container,
    child: MaterialApp(
      home: Scaffold(body: SizedBox(width: 332, child: ComposerModelPopover(bot: bot))),
    ),
  ));
  await tester.pumpAndSettle();
  expect(find.byType(ComposerModelPopover), findsOneWidget);
  expect(find.byKey(const Key('model_thinking_tier_footer')),
      tiers ? findsOneWidget : findsNothing);
  expect(find.byKey(const Key('composer_service_tier_section')), findsNothing);
  return container;
}

void main() {
  group('[MOB-BF684/685] Wire msg_uid, Follower P_id!==F_id Dedup & 1-Dir 60s Fallback', () {
    test('parseWireChatMessage parses msg_uid/msgUid and isRealClientMsgId ignores synthetic srv_*', () {
      final ChatMessage m1 = parseWireChatMessage(
        <String, Object?>{
          'conv_id': 10,
          'msg_id': 501,
          'conv_seq': 7,
          'sender_type': 'human',
          'body_text': 'hello',
          'msg_uid': '  mu_abc_1  ',
        },
        fallbackConvId: 10,
      );
      expect(m1.msgUid, equals('mu_abc_1'));
      expect(m1.clientMsgId, startsWith('srv_'));
      expect(isRealClientMsgId(m1.clientMsgId), isFalse);
      expect(isRealClientMsgId('cmsg_10_1'), isTrue);

      final ChatMessage m2 = parseWireChatMessage(
        <String, Object?>{
          'conv_id': 10,
          'msg_id': 502,
          'conv_seq': 8,
          'sender_type': 'human',
          'body_text': 'world',
          'msgUid': 'mu_camel_2',
          'client_msg_id': 'cmsg_real_2',
        },
        fallbackConvId: 10,
      );
      expect(m2.msgUid, equals('mu_camel_2'));
      expect(isRealClientMsgId(m2.clientMsgId), isTrue);
    });

    test('Follower P_id !== F_id collapses to 1 bubble in BOTH arrival orders', () {
      // Order 1: HTTP 5910 proxy ack (P_id=1001, msg_uid='mu_1') arrives FIRST,
      // then local Follower M3 sync push (F_id=42, msg_uid='mu_1', no client_msg_id).
      ChatState st1 = reduceOptimisticDraftSend(
        const ChatState.empty(),
        convId: 20,
        clientMsgId: 'cmsg_20_1',
        senderName: '我',
        text: 'deploy build',
        pendingAtts: const <ChatAttachmentRef>[],
        replyTarget: null,
        replyToMsgId: null,
        nowMs: 10000,
      );
      st1 = reduceSubmitDraftResponse(
        st1,
        convId: 20,
        clientMsgId: 'cmsg_20_1',
        senderName: '我',
        text: 'deploy build',
        pendingAtts: const <ChatAttachmentRef>[],
        replyTarget: null,
        replyToMsgId: null,
        nowMs: 10000,
        resp: const <String, Object?>{
          'ok': true,
          'msg_id': 1001,
          'msg_uid': 'mu_1',
          'conv_seq': 0,
        },
      ).state;
      expect(st1.messagesFor(20).length, equals(1));
      expect(st1.messagesFor(20).first.msgId, equals(1001));
      expect(st1.messagesFor(20).first.msgUid, equals('mu_1'));

      // Local Follower M3 sync arrives with local F_id=42 !== 1001 and same msg_uid='mu_1'.
      final ChatNotifier notifier1 = ChatNotifier(st1);
      addTearDown(notifier1.dispose);
      notifier1.applyMessagePush(const <String, Object?>{
        'event': 'msg_created',
        'conv_id': 20,
        'msg_id': 42,
        'conv_seq': 15,
        'msg_uid': 'mu_1',
        'sender_type': 'human',
        'body_text': 'deploy build',
        'created_ms': 10050,
      });
      final List<ChatMessage> msgs1 = notifier1.state.messagesFor(20);
      expect(msgs1.length, equals(1));
      expect(msgs1.first.msgId, equals(42));
      expect(msgs1.first.msgUid, equals('mu_1'));
      expect(msgs1.first.clientMsgId, equals('cmsg_20_1'));

      // Order 2: Local Follower M3 sync (F_id=42) arrives FIRST, then slow HTTP 5910 ack (P_id=1001).
      ChatState st2 = reduceOptimisticDraftSend(
        const ChatState.empty(),
        convId: 21,
        clientMsgId: 'cmsg_21_1',
        senderName: '我',
        text: 'check status',
        pendingAtts: const <ChatAttachmentRef>[],
        replyTarget: null,
        replyToMsgId: null,
        nowMs: 20000,
      );
      final ChatNotifier notifier2 = ChatNotifier(st2);
      addTearDown(notifier2.dispose);
      notifier2.applyMessagePush(const <String, Object?>{
        'event': 'msg_created',
        'conv_id': 21,
        'msg_id': 42,
        'conv_seq': 9,
        'msg_uid': 'mu_2',
        'client_msg_id': 'cmsg_21_1',
        'sender_type': 'human',
        'body_text': 'check status',
        'created_ms': 20040,
      });
      st2 = reduceSubmitDraftResponse(
        notifier2.state,
        convId: 21,
        clientMsgId: 'cmsg_21_1',
        senderName: '我',
        text: 'check status',
        pendingAtts: const <ChatAttachmentRef>[],
        replyTarget: null,
        replyToMsgId: null,
        nowMs: 20000,
        resp: const <String, Object?>{
          'ok': true,
          'msg_id': 1001,
          'msg_uid': 'mu_2',
          'conv_seq': 9,
        },
      ).state;
      final List<ChatMessage> msgs2 = st2.messagesFor(21);
      expect(msgs2.length, equals(1));
      expect(msgs2.first.msgId, equals(42));
      expect(msgs2.first.msgUid, equals('mu_2'));
    });

    test('Consecutive "ok"/"ok" within 60s never collapses, while 1-dir FIFO folds max-1 stub', () {
      // 1. Persisted "ok" #1 (msgId=100, synthetic srv_ clientMsgId).
      ChatState st = reduceUpsertOrderedMessage(
        const ChatState.empty(),
        const ChatMessage(
          convId: 30,
          convSeq: 5,
          msgId: 100,
          clientMsgId: 'srv_30_100',
          senderName: '我',
          isUser: true,
          content: 'ok',
          createdAtMs: 50000,
        ),
      );
      // Sending "ok" #2 (optimistic msgId=0) within 5s MUST NOT merge into msgId=100!
      st = reduceOptimisticDraftSend(
        st,
        convId: 30,
        clientMsgId: 'cmsg_30_ok2',
        senderName: '我',
        text: 'ok',
        pendingAtts: const <ChatAttachmentRef>[],
        replyTarget: null,
        replyToMsgId: null,
        nowMs: 55000,
      );
      expect(st.messagesFor(30).length, equals(2));

      // Sending rapid "ok" #3 (optimistic msgId=0) within 1s -> 3 total bubbles.
      st = reduceOptimisticDraftSend(
        st,
        convId: 30,
        clientMsgId: 'cmsg_30_ok3',
        senderName: '我',
        text: 'ok',
        pendingAtts: const <ChatAttachmentRef>[],
        replyTarget: null,
        replyToMsgId: null,
        nowMs: 56000,
      );
      expect(st.messagesFor(30).length, equals(3));

      // Older-core server row for #2 arrives without client_msg_id -> folds ONLY FIFO #2, keeps #3!
      st = reduceUpsertOrderedMessage(
        st,
        const ChatMessage(
          convId: 30,
          convSeq: 6,
          msgId: 101,
          clientMsgId: 'srv_30_101',
          senderName: '我',
          isUser: true,
          content: 'ok',
          createdAtMs: 55100,
        ),
      );
      final List<ChatMessage> after = st.messagesFor(30);
      expect(after.length, equals(3));
      expect(after.where((ChatMessage m) => m.msgId == 100).length, equals(1));
      expect(after.where((ChatMessage m) => m.msgId == 101).first.clientMsgId, equals('cmsg_30_ok2'));
      expect(after.where((ChatMessage m) => m.msgId == 0).first.clientMsgId, equals('cmsg_30_ok3'));
    });

    test('60s FIFO maxPersistedSeq guard is order-independent ([SENDING, QUEUED] & [QUEUED, SENDING]) and streaming-safe', () {
      const ChatMessage sendingOpt = ChatMessage(
        convId: 31, convSeq: 0, msgId: 0, clientMsgId: 'cmsg_31_new',
        senderName: '我', isUser: true, content: 'ok', createdAtMs: 60000, queueState: 'SENDING',
      );
      const ChatMessage queuedSeq5 = ChatMessage(
        convId: 31, convSeq: 5, msgId: 205, clientMsgId: 'cmsg_31_q5',
        senderName: '我', isUser: true, content: 'queued5', createdAtMs: 59000, queueState: 'QUEUED',
      );
      const ChatMessage olderUnkeyedSeq4 = ChatMessage(
        convId: 31, convSeq: 4, msgId: 204, clientMsgId: 'srv_31_204',
        senderName: '我', isUser: true, content: 'ok', createdAtMs: 58000, queueState: 'SENT',
      );

      // Both raw list orders MUST reject older unkeyed ok seq4 from hijacking SENDING ok seq0.
      expect(
        findMatchingOptimisticStubIndexForServerUser(
          const <ChatMessage>[sendingOpt, queuedSeq5], olderUnkeyedSeq4,
        ),
        equals(-1),
      );
      expect(
        findMatchingOptimisticStubIndexForServerUser(
          const <ChatMessage>[queuedSeq5, sendingOpt], olderUnkeyedSeq4,
        ),
        equals(-1),
      );

      // End-to-end pipeline: [SENDING seq0 (bucket 1), persisted QUEUED seq5 (bucket 3)] + older unkeyed seq4 + real ACK seq6.
      ChatState st = reduceUpsertOrderedMessage(const ChatState.empty(), queuedSeq5);
      st = reduceUpsertOrderedMessage(st, sendingOpt);
      expect(st.messagesByConv[31]?.map((ChatMessage m) => m.clientMsgId).toList(),
          equals(<String>['cmsg_31_new', 'cmsg_31_q5']));

      st = reduceUpsertOrderedMessage(st, olderUnkeyedSeq4);
      final List<ChatMessage> afterOlder = st.messagesByConv[31]!;
      expect(afterOlder, hasLength(3));
      expect(afterOlder.firstWhere((ChatMessage m) => m.msgId == 204).clientMsgId, equals('srv_31_204'));
      expect(afterOlder.firstWhere((ChatMessage m) => m.msgId == 0).clientMsgId, equals('cmsg_31_new'));

      // Real ACK for sendingOpt reconciles cleanly with its preserved client_msg_id.
      st = reduceSubmitDraftResponse(
        st, convId: 31, clientMsgId: 'cmsg_31_new', senderName: '我', text: 'ok',
        pendingAtts: const <ChatAttachmentRef>[], replyTarget: null, replyToMsgId: null, nowMs: 60000,
        resp: const <String, Object?>{'ok': true, 'msg_id': 206, 'conv_seq': 6, 'actual_delivery_mode': 'immediate'},
      ).state;
      final List<ChatMessage> afterAck = st.messagesByConv[31]!;
      expect(afterAck, hasLength(3));
      expect(afterAck.firstWhere((ChatMessage m) => m.msgId == 206).clientMsgId, equals('cmsg_31_new'));

      // Racing active streaming assistant (convSeq=6) MUST NOT block unkeyed user row (convSeq=5) from folding SENDING stub.
      const ChatMessage streamAst = ChatMessage(
        convId: 32, convSeq: 6, msgId: 311, clientMsgId: 'srv_32_311',
        senderName: 'Bot', isUser: false, content: 'partial', createdAtMs: 70010,
        turnId: 8, msgStatus: 'streaming', isStreaming: true,
      );
      const ChatMessage opt32 = ChatMessage(
        convId: 32, convSeq: 0, msgId: 0, clientMsgId: 'cmsg_32_u',
        senderName: '我', isUser: true, content: 'ok', createdAtMs: 70000, queueState: 'SENDING',
      );
      const ChatMessage srvUser32 = ChatMessage(
        convId: 32, convSeq: 5, msgId: 310, clientMsgId: 'srv_32_310',
        senderName: '我', isUser: true, content: 'ok', createdAtMs: 70005, queueState: 'SENT',
      );
      ChatState st32 = reduceUpsertOrderedMessage(const ChatState.empty(), streamAst);
      st32 = reduceUpsertOrderedMessage(st32, opt32);
      st32 = reduceUpsertOrderedMessage(st32, srvUser32);
      expect(st32.messagesFor(32).map((ChatMessage m) => m.msgId).toList(), equals(<int>[310, 311]));
      expect(st32.messagesFor(32).first.clientMsgId, equals('cmsg_32_u'));
    });
  });

  group('[MOB-BF685 P0-B] 7-Tuple Total Preorder & 4-Bucket Stream Placement', () {
    test('compareOrderedMessages is strictly transitive (0 3-cycles) and anchors unsequenced user above stream', () {
      final List<ChatMessage> samples = <ChatMessage>[
        const ChatMessage(convId: 1, convSeq: 1, msgId: 10, clientMsgId: 'a', senderName: '我', isUser: true, content: 'settled1', createdAtMs: 1),
        const ChatMessage(convId: 1, convSeq: 2, msgId: 11, clientMsgId: 'b', senderName: 'Bot', isUser: false, content: 'reply1', createdAtMs: 2),
        const ChatMessage(convId: 1, convSeq: 5, msgId: 15, clientMsgId: 'st', senderName: '我', isUser: true, content: 'steered', createdAtMs: 3, steered: true),
        const ChatMessage(convId: 1, convSeq: 0, msgId: 0, clientMsgId: 'c_opt_u', senderName: '我', isUser: true, content: 'sending_u', createdAtMs: 4, queueState: 'SENDING'),
        const ChatMessage(convId: 1, convSeq: 0, msgId: 0, clientMsgId: 'c_opt_u2', senderName: '我', isUser: true, content: 'opt_u2', createdAtMs: 5, queueState: 'SENT'),
        const ChatMessage(convId: 1, convSeq: 5, msgId: 0, clientMsgId: 'c_send_before', senderName: '我', isUser: true, content: 'sending_seq_before', createdAtMs: 5, queueState: 'SENDING'),
        const ChatMessage(convId: 1, convSeq: 6, msgId: 20, clientMsgId: 'srv_1_20', senderName: 'Bot', isUser: false, content: 'streaming_seq', createdAtMs: 6, msgStatus: 'streaming', isStreaming: true),
        const ChatMessage(convId: 1, convSeq: 77, msgId: 0, clientMsgId: 'c_send_after', senderName: '我', isUser: true, content: 'sending_seq_after', createdAtMs: 6, queueState: 'SENDING'),
        const ChatMessage(convId: 1, convSeq: 0, msgId: 0, clientMsgId: 'active-stream-1', senderName: 'Bot', isUser: false, content: 'streaming_ph', createdAtMs: 7, msgStatus: 'streaming', isStreaming: true),
        const ChatMessage(convId: 1, convSeq: 7, msgId: 21, clientMsgId: 'q_seq', senderName: '我', isUser: true, content: 'queued_seq', createdAtMs: 8, queueState: 'QUEUED'),
        const ChatMessage(convId: 1, convSeq: 0, msgId: 0, clientMsgId: 'q_local', senderName: '我', isUser: true, content: 'queued_local', createdAtMs: 9, queueState: 'QUEUED'),
      ];

      // Exhaustive strict-weak-ordering / total-preorder check across all 11^3 = 1331 triples.
      for (final ChatMessage x in samples) {
        expect(compareOrderedMessages(x, x), equals(0));
        for (final ChatMessage y in samples) {
          final int xy = compareOrderedMessages(x, y);
          final int yx = compareOrderedMessages(y, x);
          expect(xy.sign, equals(-yx.sign));
          for (final ChatMessage z in samples) {
            final int yz = compareOrderedMessages(y, z);
            final int xz = compareOrderedMessages(x, z);
            if (xy <= 0 && yz <= 0) {
              expect(xz, lessThanOrEqualTo(0));
            }
          }
        }
      }

      final List<ChatMessage> sorted = List<ChatMessage>.of(samples)..sort(compareOrderedMessages);
      final List<String> contents = sorted.map((ChatMessage m) => m.content).toList();
      expect(contents.indexOf('sending_u'), lessThan(contents.indexOf('streaming_seq')));
      expect(contents.indexOf('sending_u'), lessThan(contents.indexOf('streaming_ph')));
      expect(contents.indexOf('sending_seq_before'), lessThan(contents.indexOf('streaming_seq')));
      expect(contents.indexOf('streaming_seq'), lessThan(contents.indexOf('sending_seq_after')));
      expect(contents.indexOf('sending_seq_after'), lessThan(contents.indexOf('streaming_ph')));
      expect(contents.indexOf('streaming_ph'), lessThan(contents.indexOf('queued_seq')));
      expect(contents.indexOf('queued_seq'), lessThan(contents.indexOf('queued_local')));
    });
  });

  group('[MOB-BF684] 3-Mode task.list, Cold Conv LRU & ComposerModelPopoverFooter', () {
    test('board totals prefer server counters, preserve zero and isolate flat pages', () async {
      final _SpyTaskRpc rpc = _SpyTaskRpc();
      final TodosTasksNotifier notifier =
          TodosTasksNotifier(const TodosTasksState.empty(), rpc: rpc);
      addTearDown(notifier.dispose);
      Future<void> board(int id, Map<String, Object?> fields, int expected) async {
        rpc.onTaskList = (_) => <String, Object?>{
          'items': const <Object?>[
            <String, Object?>{'id': 11, 'status': 'ACCEPTED'},
          ],
          'done_returned': 1,
          ...fields,
        };
        await notifier.loadTasks(projId: id);
        expect(notifier.state.doneTotalByProj[id], expected, reason: 'project $id');
      }

      const Map<String, int> counts = <String, int>{
        'todo': 2, 'doing': 3, 'review': 4, 'blocked': 5, 'done': 0,
      };
      await board(1, <String, Object?>{
        'done_total_count': 0, 'done_total': 42,
        'counts_by_status': <String, int>{'done': 99},
      }, 0);
      await board(2, <String, Object?>{
        'counts_by_status': counts, 'done_total': 42, 'has_more_done': true,
      }, 0);
      expect(notifier.state.countsByStatusByProj[2], equals(counts));
      await board(3, <String, Object?>{'done_total': 42}, 42);
      await board(4, <String, Object?>{
        'counts_by_status': <String, int>{'done': 73},
      }, 73);
      await board(5, <String, Object?>{}, 1);
      await board(6, <String, Object?>{
        'done_total_count': 110, 'counts_by_status': counts, 'done_total': 42,
      }, 110);
      await board(7, <String, Object?>{
        'done_total_count': -1, 'counts_by_status': counts, 'done_total': 42,
      }, 0);
      await board(8, <String, Object?>{
        'done_total_count': 'invalid', 'counts_by_status': <String, int>{'todo': 2},
        'done_total': '42',
      }, 42);
      rpc.onTaskList = (_) => const <String, Object?>{
        'items': <Object?>[], 'has_more': false, 'has_more_done': false,
        'done_total_count': 1000, 'counts_by_status': <String, int>{'done': 1000},
      };
      await notifier.loadTasks(projId: 2, status: 'ACCEPTED', offset: 20, append: true);
      expect(notifier.state.hasMoreDoneByProj[2], isFalse);
      expect(notifier.state.hasMoreByProj[2], isFalse);
      expect(notifier.state.doneTotalByProj[2], 0);
      expect(notifier.state.countsByStatusByProj[2], equals(counts));
      expect(notifier.state.doneTotalByProj[3], 42);
      expect(notifier.state.hasMoreByProj.containsKey(3), isFalse);
    });

    for (final bool unready in <bool>[false, true]) {
      testWidgets('mounted parent refresh retries, unready-only=$unready',
          (WidgetTester tester) async {
        const Map<String, Object?> blocked = <String, Object?>{
          'device_id': 'blocked', 'name': 'Not ready', 'role_tier': 10,
          'online': true, 'bot_cap': 'managed_only',
        };
        final _SpyTaskRpc rpc = _SpyTaskRpc()
          ..onNodes = () async => <String, Object?>{
            'ok': true, 'nodes': <Object?>[if (unready) blocked],
          };
        final ProviderContainer container = await _mountPopover(
          tester, rpc, device: unready ? '' : 'current-device',
        );
        final Finder toggle = find.byKey(const Key('model_exec_device_toggle'));
        final Finder refresh = find.byKey(const Key('model_exec_device_refresh_btn'));
        expect(toggle, findsOneWidget);
        if (!unready) expect(find.text('current-device'), findsOneWidget);
        await tester.tap(toggle);
        await tester.pumpAndSettle();
        expect(find.text('暂无可切换工作设备'), findsOneWidget);
        final int statusBefore = rpc.requests('dev.cluster.status', 6404);
        final int nodesBefore = rpc.requests('dev.node.list', 6401);
        expect(statusBefore, greaterThan(0));
        expect(nodesBefore, greaterThan(0));
        final Completer<Map<String, Object?>> pending = Completer<Map<String, Object?>>();
        rpc.onNodes = () => pending.future;
        final VoidCallback staleTap = tester.widget<InkWell>(refresh).onTap!;
        await tester.tap(refresh);
        staleTap(); // Second tap before the loading rebuild must also be suppressed.
        await tester.pump();
        expect(container.read(clusterProvider).refreshing, isTrue);
        expect(tester.widget<InkWell>(refresh).onTap, isNull);
        expect(rpc.requests('dev.cluster.status', 6404), statusBefore + 1);
        expect(rpc.requests('dev.node.list', 6401), nodesBefore + 1);
        pending.complete(<String, Object?>{'ok': false});
        await tester.pumpAndSettle();
        expect(container.read(clusterProvider).lastRefreshError, isNotNull);
        expect(tester.widget<InkWell>(refresh).onTap, isNotNull);
        rpc.onNodes = () async => const <String, Object?>{
          'ok': true,
          'nodes': <Object?>[
            blocked,
            <String, Object?>{
              'device_id': 'ready', 'role_tier': 10, 'online': true,
              'bot_cap': 'harness_ready', 'harnesses_json': <String>['agy'],
            },
          ],
        };
        await tester.tap(refresh);
        await tester.pumpAndSettle();
        expect(rpc.requests('dev.cluster.status', 6404), statusBefore + 2);
        expect(rpc.requests('dev.node.list', 6401), nodesBefore + 2);
        expect(container.read(clusterProvider).lastRefreshError, isNull);
        expect(find.byKey(const Key('model_exec_device_opt_blocked')), findsNothing);
        final Finder ready = find.byKey(const Key('model_exec_device_opt_ready'));
        expect(tester.widget<InkWell>(ready).onTap, isNotNull);
        expect(refresh, findsNothing);
      });
    }

    // Approved BF-692 §2.1-§2.2 spec update (#40665): whenever a Bot is selected,
    // ComposerModelPopoverFooter and model_exec_device_accordion remain permanently
    // rendered even with empty execDeviceId and empty cluster computers.
    for (final bool tiers in <bool>[false, true]) {
      testWidgets('mounted parent without device context, tiers=$tiers',
          (WidgetTester tester) async {
        await _mountPopover(tester, _SpyTaskRpc(), tiers: tiers);
        expect(find.byKey(const Key('model_exec_device_accordion')), findsOneWidget);
        expect(find.byType(ComposerModelPopoverFooter), findsOneWidget);
      });
    }

    test('6145 uses the full done_total_count even on a clipped board', () async {
      final _SpyTaskRpc rpc = _SpyTaskRpc()
        ..onTaskList = (_) => const <String, Object?>{
          'done_total_count': 1050,
          'done_returned': 1,
          'has_more_done': true,
          'counts_by_status': <String, int>{'todo': 0, 'done': 1050},
          'items': <Object?>[
            <String, Object?>{'id': 1, 'status': 'ACCEPTED'},
          ],
        };
      final TodosTasksNotifier notifier =
          TodosTasksNotifier(const TodosTasksState.empty(), rpc: rpc);
      addTearDown(notifier.dispose);
      await notifier.loadTasks(projId: 12, doneLimit: 1);
      expect(notifier.state.doneTotalByProj[12], 1050);
      expect(notifier.state.countsByStatusByProj[12]?['done'], 1050);
      expect(notifier.state.hasMoreDoneByProj[12], isTrue);
      expect(notifier.state.tasks, hasLength(1));
    });

    test('partial snapshots touch only updated histories and drop stale queue keys', () {
      final ChatNotifier notifier = ChatNotifier(const ChatState.empty());
      addTearDown(notifier.dispose);
      Map<String, Object?> message(int id, int seq) => <String, Object?>{
        'event': 'msg_created',
        'conv_id': id,
        'msg_id': id * 100 + seq,
        'conv_seq': seq,
        'sender_type': 'human',
        'body_text': 'entry $id/$seq',
      };
      for (int id = 1; id <= 20; id++) {
        notifier.applyMessagePush(message(id, 1));
      }
      notifier.applyMessagePush(message(2, 2));
      notifier.applySnapshot(<String, Object?>{
        'messages': <Object?>[message(1, 2)],
      });
      notifier.applyMessagePush(message(21, 1));
      expect(notifier.state.messagesByConv, hasLength(20));
      expect(notifier.state.messagesFor(1), hasLength(2));
      expect(notifier.state.messagesFor(2), hasLength(2));
      expect(notifier.state.messagesByConv.containsKey(3), isFalse);
      expect(notifier.state.queuedByConv.containsKey(3), isFalse);
    });

    test('TodosTasksNotifier.loadTasks enforces Board Mode vs Flat Paginated Mode mutual exclusion', () async {
      final _SpyTaskRpc rpc = _SpyTaskRpc()
        ..onTaskList = (Map<String, Object?> params) {
          if (params.containsKey('status')) {
            return const <String, Object?>{
              'ok': true,
              'has_more': true,
              'items': <Object?>[
                <String, Object?>{'id': 201, 'proj_id': 1, 'title': 'Done page 2', 'status': 'ACCEPTED'},
              ],
            };
          }
          return const <String, Object?>{
            'ok': true,
            'done_total': 42,
            'has_more_done': true,
            'counts_by_status': <String, Object?>{'TODO': 3, 'ACCEPTED': 42},
            'items': <Object?>[
              <String, Object?>{'id': 101, 'proj_id': 1, 'title': 'Active task', 'status': 'TODO'},
              <String, Object?>{'id': 102, 'proj_id': 1, 'title': 'Done recent', 'status': 'ACCEPTED'},
            ],
          };
        };

      final TodosTasksNotifier notifier =
          TodosTasksNotifier(const TodosTasksState.empty(), rpc: rpc);
      addTearDown(notifier.dispose);

      // 1. Board Mode: compact=true, done_limit=20, omits status/limit/offset.
      await notifier.loadTasks(projId: 1);
      final Map<String, Object?> boardParams =
          rpc.calls.last['params']! as Map<String, Object?>;
      expect(boardParams['compact'], isTrue);
      expect(boardParams['done_limit'], equals(20));
      expect(boardParams.containsKey('status'), isFalse);
      expect(boardParams.containsKey('limit'), isFalse);
      expect(boardParams.containsKey('offset'), isFalse);
      expect(notifier.state.doneTotalByProj[1], equals(42));
      expect(notifier.state.hasMoreDoneByProj[1], isTrue);
      expect(notifier.state.countsByStatusByProj[1]?['TODO'], equals(3));

      // 2. Board Mode (include_done=false): omits done_limit.
      await notifier.loadTasks(projId: 1, includeDone: false);
      final Map<String, Object?> noDoneParams =
          rpc.calls.last['params']! as Map<String, Object?>;
      expect(noDoneParams['include_done'], isFalse);
      expect(noDoneParams.containsKey('done_limit'), isFalse);

      // 3. Flat Paginated Mode: omits done_limit/include_done, reads has_more without clobbering Board counters.
      await notifier.loadTasks(projId: 1, status: 'ACCEPTED', limit: 20, offset: 20, append: true);
      final Map<String, Object?> flatParams =
          rpc.calls.last['params']! as Map<String, Object?>;
      expect(flatParams['status'], equals('ACCEPTED'));
      expect(flatParams['limit'], equals(20));
      expect(flatParams['offset'], equals(20));
      expect(flatParams.containsKey('done_limit'), isFalse);
      expect(flatParams.containsKey('include_done'), isFalse);
      expect(notifier.state.doneTotalByProj[1], equals(42));
      expect(notifier.state.countsByStatusByProj[1]?['TODO'], equals(3));
      expect(notifier.state.hasMoreDoneByProj[1], isTrue);
      expect(notifier.state.hasMoreByProj[1], isTrue);

      // A non-DONE flat page has its own cursor and must preserve the board.
      rpc.onTaskList = (_) => const <String, Object?>{
        'items': <Object?>[],
        'has_more': false,
        'has_more_done': false,
      };
      await notifier.loadTasks(projId: 1, status: 'TODO', append: true);
      expect(notifier.state.hasMoreByProj[1], isFalse);
      expect(notifier.state.hasMoreDoneByProj[1], isTrue);
      expect(notifier.state.doneTotalByProj[1], 42);
    });

    test('ChatNotifier cold LRU (<=20) protects drafts/attachments/active/queued and never touches on messagesFor()', () {
      final ChatNotifier notifier = ChatNotifier(const ChatState.empty());
      addTearDown(notifier.dispose);
      notifier.selectConversation(1);
      notifier.setDraft(2, 'unsent draft');
      notifier.addDraftAttachment(
        3,
        const ChatAttachmentRef(
          attachmentId: 'att-1',
          fileName: 'spec.png',
          mimeType: 'image/png',
          sizeBytes: 128,
        ),
      );

      // Seed 25 conversations (1=active, 2=draft, 3=attachment, 4..25=22 cold convs -> evicts oldest 2 cold: 4 & 5).
      for (int cid = 1; cid <= 25; cid += 1) {
        notifier.upsertMessage(
          ChatMessage(
            convId: cid,
            convSeq: 1,
            msgId: cid * 10,
            clientMsgId: 'c_$cid',
            senderName: '我',
            isUser: true,
            content: 'msg $cid',
            createdAtMs: 1000 + cid,
          ),
        );
      }
      // Passive read of conv 6 must NOT bump its LRU rank.
      expect(notifier.state.messagesFor(6).length, equals(1));
      // Insert conv 26 -> conv 6 (oldest remaining cold conv) MUST be evicted!
      notifier.upsertMessage(
        const ChatMessage(
          convId: 26,
          convSeq: 1,
          msgId: 260,
          clientMsgId: 'c_26',
          senderName: '我',
          isUser: true,
          content: 'msg 26',
          createdAtMs: 2026,
        ),
      );
      expect(notifier.state.messagesByConv.containsKey(1), isTrue);
      expect(notifier.state.messagesByConv.containsKey(2), isTrue);
      expect(notifier.state.messagesByConv.containsKey(3), isTrue);
      expect(notifier.state.messagesByConv.containsKey(4), isFalse);
      expect(notifier.state.messagesByConv.containsKey(5), isFalse);
      expect(notifier.state.messagesByConv.containsKey(6), isFalse);
      expect(notifier.state.messagesByConv.containsKey(26), isTrue);
    });

    testWidgets('ComposerModelPopoverFooter keeps exec section visible with refresh CTA when readyComputers is empty',
        (WidgetTester tester) async {
      int refreshTaps = 0;
      await tester.pumpWidget(
        MaterialApp(
          home: Scaffold(
            body: ComposerModelPopoverFooter(
              vendorId: 'agy',
              tierChoices: const <String>['low', 'high'],
              selectedTier: 'high',
              hasServiceTier: false,
              selectedServiceTier: '',
              computers: const <ClusterNode>[],
              activeExecDeviceId: 'dev_desktop_win_01',
              deviceListOpen: true,
              switchingDevice: false,
              onSelectTier: (_) {},
              onSelectServiceTier: (_) {},
              onToggleDeviceList: () {},
              onSelectExecDevice: (_) {},
              onRefreshDevices: () => refreshTaps += 1,
            ),
          ),
        ),
      );
      await tester.pumpAndSettle();

      expect(find.byKey(const Key('model_exec_device_accordion')), findsOneWidget);
      expect(find.byKey(const Key('model_exec_device_empty_row')), findsOneWidget);
      expect(find.text('暂无可切换工作设备'), findsOneWidget);
      await tester.tap(find.byKey(const Key('model_exec_device_refresh_btn')));
      expect(refreshTaps, equals(1));

      // Approved BF-692 §2.1-§2.2 spec update (#40665): even when both
      // activeExecDeviceId and computers are empty, the working device bar stays
      // visible with '未选择设备' and the empty-state refresh row.
      await tester.pumpWidget(
        MaterialApp(
          home: Scaffold(
            body: ComposerModelPopoverFooter(
              vendorId: 'agy',
              tierChoices: const <String>['low', 'high'],
              selectedTier: 'high',
              hasServiceTier: false,
              selectedServiceTier: '',
              computers: const <ClusterNode>[],
              activeExecDeviceId: '',
              deviceListOpen: true,
              switchingDevice: false,
              onSelectTier: (_) {},
              onSelectServiceTier: (_) {},
              onToggleDeviceList: () {},
              onSelectExecDevice: (_) {},
            ),
          ),
        ),
      );
      await tester.pumpAndSettle();
      expect(find.byKey(const Key('model_exec_device_accordion')), findsOneWidget);
      expect(find.text('未选择设备'), findsOneWidget);
      expect(find.byKey(const Key('model_exec_device_empty_row')), findsOneWidget);
    });
  });
}
