import 'package:botflow_portable/shared/proto/gen/rpc.gen.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/chat_state.dart';
import 'package:flutter_test/flutter_test.dart';

class _DirectSendSpyRpc implements PortableRpcClient {
  final List<Map<String, Object?>> calls = <Map<String, Object?>>[];
  int nextMsgId = 900;
  int nextSeq = 20;
  bool nextOffline = false;

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
    int timeoutMs = 8000,
  }) async {
    calls.add(<String, Object?>{
      'method': method,
      'linkId': linkId,
      'params': Map<String, Object?>.from(params),
    });
    if (method == 'chat.msg.send') {
      final int mid = nextMsgId++;
      final int seq = nextSeq++;
      if (nextOffline) {
        return <String, Object?>{
          'ok': true,
          'msg_id': mid,
          'conv_seq': seq,
          'turn_id': 0,
          'queue_state': 'QUEUED',
          'exec_device_offline': true,
        };
      }
      final String mode = (params['delivery_mode'] ?? 'auto').toString();
      return <String, Object?>{
        'ok': true,
        'msg_id': mid,
        'conv_seq': seq,
        'turn_id': 42,
        'queue_state': 'DISPATCHED',
        'actual_delivery_mode': mode == 'steer' ? 'steered' : 'immediate',
        if (mode == 'steer') 'card_json': '{"steered":true}',
      };
    }
    if (method == 'chat.msg.withdraw') {
      return <String, Object?>{'ok': true};
    }
    return <String, Object?>{'ok': true};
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
  group('BF-622 Direct Passthrough & BF-623 Single-Source Streaming', () {
    test('resolveDeliveryMode uses steer for native vendors when busy and auto (zero fake queue) otherwise', () async {
      for (final String v in const <String>['agy', 'claude', 'codex', 'opencode']) {
        expect(supportsNativeSteerVendor(v), isTrue);
        expect(resolveDeliveryMode(isBusy: true, vendorId: v), equals('steer'));
      }
      for (final String v in const <String>['gemini', 'deepseek']) {
        expect(supportsNativeSteerVendor(v), isFalse);
        expect(resolveDeliveryMode(isBusy: true, vendorId: v), equals('auto'));
      }
      expect(resolveDeliveryMode(isBusy: false, vendorId: 'claude'), equals('auto'));

      final _DirectSendSpyRpc rpc = _DirectSendSpyRpc();
      final ChatNotifier notifier = ChatNotifier(const ChatState.empty(), rpc: rpc);

      // Busy native-steer engine -> delivery_mode='steer', steered=true, 0 local queue
      await notifier.sendMessage(
        convId: 101,
        text: '请改看 README',
        vendorId: 'codex',
        isBusy: true,
      );
      expect(rpc.calls.last['method'], equals('chat.msg.send'));
      expect(rpc.calls.last['linkId'], equals(BfRpcIds.chatMsgSend));
      expect(
        (rpc.calls.last['params']! as Map<String, Object?>)['delivery_mode'],
        equals('steer'),
      );
      final ChatMessage steeredMsg = notifier.state.messagesFor(101).last;
      expect(steeredMsg.steered, isTrue);
      expect(steeredMsg.queueState, equals('DISPATCHED'));
      expect(notifier.state.queuedFor(101), isEmpty);

      // Busy non-native engine -> pure passthrough delivery_mode='auto' (preempts on backend)
      await notifier.sendMessage(
        convId: 102,
        text: '立即切换看单测',
        vendorId: 'deepseek',
        isBusy: true,
      );
      expect(
        (rpc.calls.last['params']! as Map<String, Object?>)['delivery_mode'],
        equals('auto'),
      );
      expect(notifier.state.queuedFor(102), isEmpty);

      // Offline execution device -> enters offline pending queue & supports 5921 withdraw
      rpc.nextOffline = true;
      await notifier.sendMessage(
        convId: 103,
        text: '离线暂存消息',
        vendorId: 'claude',
        isBusy: false,
      );
      expect(notifier.state.queuedFor(103), hasLength(1));
      final String qId = notifier.state.queuedFor(103).first.queueId;
      final bool withdrawn = await notifier.withdrawQueuedMessage(
        convId: 103,
        queueId: qId,
      );
      expect(withdrawn, isTrue);
      expect(rpc.calls.last['method'], equals('chat.msg.withdraw'));
      expect(rpc.calls.last['linkId'], equals(BfRpcIds.chatMsgWithdraw));
      expect(notifier.state.queuedFor(103), isEmpty);
      expect(notifier.state.draftFor(103), equals('离线暂存消息'));
    });

    test('turn_segment_reset clears live buffers while preserving causal segment timeline', () {
      final ChatNotifier notifier = ChatNotifier(const ChatState.empty());
      const int convId = 501;

      notifier.applyTurnStreamPush(<String, Object?>{
        'kind': 'thinking',
        'conv_id': convId,
        'bot_id': 10,
        'turn_id': 42,
        'delta': '正在分析代码结构',
      }, nowMs: 1000);
      notifier.applyTurnStreamPush(<String, Object?>{
        'kind': 'delta',
        'conv_id': convId,
        'bot_id': 10,
        'turn_id': 42,
        'delta': '前半段输出',
      }, nowMs: 1200);
      expect(notifier.state.streamFor(convId)?.content, equals('前半段输出'));

      notifier.applyTurnStreamPush(<String, Object?>{
        'kind': 'turn_segment_reset',
        'conv_id': convId,
        'bot_id': 10,
        'turn_id': 42,
      }, nowMs: 1500);
      final TurnStreamSnapshot? resetSnap = notifier.state.streamFor(convId);
      expect(resetSnap, isNotNull);
      expect(resetSnap!.active, isTrue);
      expect(resetSnap.content, isEmpty);
      expect(resetSnap.thinkingText, isEmpty);
    });

    test('mapQueueActionError preserves BF_CHAT_E_QUEUE_FULL (-207012) & offline copy', () {
      expect(
        mapQueueActionError(
          <String, Object?>{'error_code': BfErrors.bfChatEQueueFull},
          fallback: '失败',
        ),
        contains('离线待发消息已达上限'),
      );
      expect(
        mapQueueActionError(
          <String, Object?>{'error_code': BfErrors.bfChatEExecOffline},
          fallback: '失败',
        ),
        contains('执行设备离线'),
      );
    });
  });
}
