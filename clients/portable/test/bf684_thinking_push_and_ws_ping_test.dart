import 'dart:async';
import 'dart:convert';
import 'dart:io';

import 'package:botflow_portable/shared/proto/http_ws_transport.dart';
import 'package:botflow_portable/shared/state/chat_models.dart';
import 'package:botflow_portable/shared/state/chat_ordered_pipe.dart';
import 'package:botflow_portable/shared/state/chat_push_helpers.dart';
import 'package:botflow_portable/shared/widgets/chat_stream_and_process.dart';
import 'package:crypto/crypto.dart';
// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

class _RealHttpOverrides extends HttpOverrides {}

/// Builds a minimal RFC 6455 unmasked server text frame for raw TCP tests.
List<int> _encodeServerWsTextFrame(String text) {
  final List<int> payload = utf8.encode(text);
  final List<int> out = <int>[0x81]; // FIN=1, opcode=0x1 (text)
  if (payload.length < 126) {
    out.add(payload.length);
  } else if (payload.length <= 0xFFFF) {
    out
      ..add(126)
      ..add((payload.length >> 8) & 0xFF)
      ..add(payload.length & 0xFF);
  } else {
    throw UnsupportedError('Frame too large for test helper');
  }
  out.addAll(payload);
  return out;
}

/// Decodes a single client-masked RFC 6455 text frame if complete in [buf].
String? _tryDecodeClientWsTextFrame(List<int> buf) {
  if (buf.length < 2) return null;
  final int opcode = buf[0] & 0x0F;
  final bool masked = (buf[1] & 0x80) != 0;
  int len = buf[1] & 0x7F;
  int offset = 2;
  if (len == 126) {
    if (buf.length < 4) return null;
    len = (buf[2] << 8) | buf[3];
    offset = 4;
  } else if (len == 127) {
    return null;
  }
  final int maskLen = masked ? 4 : 0;
  if (buf.length < offset + maskLen + len) return null;
  final List<int> maskKey =
      masked ? buf.sublist(offset, offset + 4) : const <int>[];
  final int dataStart = offset + maskLen;
  final List<int> payload = List<int>.generate(
    len,
    (int i) => masked ? (buf[dataStart + i] ^ maskKey[i & 3]) : buf[dataStart + i],
  );
  if (opcode != 0x1) return null;
  return utf8.decode(payload, allowMalformed: true);
}

void main() {
  group('BF-684 PT-684-1 (MOB-1): thinking/precreated TOPIC_MSG non-drop & partial msg_updated preservation', () {
    test('wirePayloadHasMsgBody accepts streaming status, thinking_text/thinking, and blocks_json/blocks', () {
      expect(
        wirePayloadHasMsgBody(<String, Object?>{
          'event': 'msg_updated',
          'msg_id': 10,
          'body_text': '',
        }),
        isFalse,
      );
      expect(
        wirePayloadHasMsgBody(<String, Object?>{
          'event': 'msg_created',
          'msg_id': 11,
          'status': 'streaming',
          'body_text': '',
        }),
        isTrue,
      );
      expect(
        wirePayloadHasMsgBody(<String, Object?>{
          'event': 'msg_updated',
          'msg_id': 12,
          'body_text': '',
          'thinking_text': '正在推理根因…',
        }),
        isTrue,
      );
      expect(
        wirePayloadHasMsgBody(<String, Object?>{
          'event': 'msg_updated',
          'msg_id': 13,
          'body_text': '',
          'thinking': 'step 1',
        }),
        isTrue,
      );
      expect(
        wirePayloadHasMsgBody(<String, Object?>{
          'event': 'msg_updated',
          'msg_id': 14,
          'body_text': '',
          'blocks_json': '[{"kind":"thinking","seq":1,"text":"deep thought"}]',
        }),
        isTrue,
      );
      expect(
        wirePayloadHasMsgBody(<String, Object?>{
          'event': 'msg_updated',
          'msg_id': 15,
          'body_text': '',
          'blocks': <Object?>[
            <String, Object?>{'kind': 'thinking', 'seq': 1, 'text': 'deep'},
          ],
        }),
        isTrue,
      );
      expect(
        wirePayloadHasMsgBody(<String, Object?>{
          'event': 'msg_updated',
          'msg_id': 16,
          'body_text': '',
          'blocks_json': '[]',
        }),
        isFalse,
      );
    });

    test('pure-thinking msg_updated updates thinkingSummary & blocks without falling into reduceMessageUpdated("") or killing liveStream', () {
      const int convId = 98343;
      final TurnStreamSnapshot live = const TurnStreamSnapshot(
        convId: convId,
        botId: 86894,
        turnId: 501,
        active: true,
        phase: 'thinking',
        startedAtMs: 1700000000000,
        msgId: 9001,
      );
      final ChatMessage precreated = const ChatMessage(
        convId: convId,
        convSeq: 42,
        msgId: 9001,
        senderBotId: 86894,
        clientMsgId: 'srv_98343_9001',
        senderName: '便携端研发',
        isUser: false,
        content: '',
        createdAtMs: 1700000000100,
        turnId: 501,
        msgStatus: 'streaming',
        status: 'streaming',
        isStreaming: true,
      );
      final ChatState initial = ChatState(
        activeConvId: convId,
        messagesByConv: <int, List<ChatMessage>>{convId: <ChatMessage>[precreated]},
        queuedByConv: const <int, List<QueuedMessage>>{},
        draftsByConv: const <int, String>{},
        usageByConv: const <int, ContextUsage>{},
        compactionsByConv: const <int, List<CompactionMarker>>{},
        streamsByConv: <int, TurnStreamSnapshot>{convId: live},
      );

      final ChatState after = reduceApplyMessagePush(
        initial,
        <String, Object?>{
          'event': 'msg_updated',
          'conv_id': convId,
          'conv_seq': 42,
          'msg_id': 9001,
          'sender_bot_id': 86894,
          'turn_id': 501,
          'status': 'streaming',
          'body_text': '',
          'thinking_text': '分析纯思考丢帧原因',
          'blocks_json': '[{"kind":"thinking","seq":1,"text":"分析纯思考丢帧原因"}]',
        },
        botDisplayName: '便携端研发',
      );

      final ChatMessage updated = after.messagesByConv[convId]!.single;
      expect(updated.thinkingSummary, equals('分析纯思考丢帧原因'));
      expect(updated.blocks, hasLength(1));
      expect(updated.blocks.first.kind, equals('thinking'));
      expect(updated.msgStatus, equals('streaming'));
      expect(updated.isStreaming, isTrue);
      expect(after.streamsByConv[convId], isNotNull);
      expect(after.streamsByConv[convId]!.active, isTrue);
    });

    test('Hard Assertion 1: thinking msg_updated WITHOUT status NEVER kills liveStream (with or without prevMsg)', () {
      const int convId = 98344;
      final TurnStreamSnapshot live = const TurnStreamSnapshot(
        convId: convId,
        botId: 86894,
        turnId: 601,
        active: true,
        phase: 'thinking',
        startedAtMs: 1700000001000,
        msgId: 9101,
      );
      final ChatMessage prevStreaming = const ChatMessage(
        convId: convId,
        convSeq: 50,
        msgId: 9101,
        senderBotId: 86894,
        clientMsgId: 'cli-stream-9101',
        senderName: '便携端研发',
        isUser: false,
        content: '',
        createdAtMs: 1700000001100,
        turnId: 601,
        msgStatus: 'streaming',
        status: 'streaming',
        isStreaming: true,
      );

      // Case 1a: prevMsg exists with msgStatus='streaming', payload omits status.
      final ChatState sWithPrev = ChatState(
        activeConvId: convId,
        messagesByConv: <int, List<ChatMessage>>{convId: <ChatMessage>[prevStreaming]},
        queuedByConv: const <int, List<QueuedMessage>>{},
        draftsByConv: const <int, String>{},
        usageByConv: const <int, ContextUsage>{},
        compactionsByConv: const <int, List<CompactionMarker>>{},
        streamsByConv: <int, TurnStreamSnapshot>{convId: live},
      );
      final ChatState nextWithPrev = reduceApplyMessagePush(
        sWithPrev,
        <String, Object?>{
          'event': 'msg_updated',
          'conv_id': convId,
          'msg_id': 9101,
          'body_text': '',
          'thinking_text': '阶段1思考中',
          'blocks_json': '[{"kind":"thinking","seq":1,"text":"阶段1思考中"}]',
        },
      );
      expect(nextWithPrev.streamsByConv[convId], isNotNull);
      expect(nextWithPrev.messagesByConv[convId]!.single.msgStatus, equals('streaming'));
      expect(nextWithPrev.messagesByConv[convId]!.single.thinkingSummary, equals('阶段1思考中'));

      // Case 1b: prevMsg does NOT exist yet, liveStream matches bot, payload omits status.
      final ChatState sNoPrev = ChatState(
        activeConvId: convId,
        messagesByConv: const <int, List<ChatMessage>>{},
        queuedByConv: const <int, List<QueuedMessage>>{},
        draftsByConv: const <int, String>{},
        usageByConv: const <int, ContextUsage>{},
        compactionsByConv: const <int, List<CompactionMarker>>{},
        streamsByConv: <int, TurnStreamSnapshot>{convId: live},
      );
      final ChatState nextNoPrev = reduceApplyMessagePush(
        sNoPrev,
        <String, Object?>{
          'event': 'msg_updated',
          'conv_id': convId,
          'msg_id': 9101,
          'sender_bot_id': 86894,
          'turn_id': 601,
          'body_text': '',
          'thinking_text': '首帧预创建前到达的思考',
        },
      );
      expect(nextNoPrev.streamsByConv[convId], isNotNull);
      expect(nextNoPrev.messagesByConv[convId]!.single.msgStatus, equals('streaming'));
      expect(nextNoPrev.messagesByConv[convId]!.single.thinkingSummary, equals('首帧预创建前到达的思考'));
    });

    test('Hard Assertion 2: partial msg_updated omitting sender_type/created_ms/client_msg_id preserves prev identity & timestamps', () {
      const int convId = 98345;
      final ChatMessage userMsg = const ChatMessage(
        convId: convId,
        convSeq: 10,
        msgId: 5001,
        clientMsgId: 'cli-user-preserve-1',
        senderName: '老板',
        isUser: true,
        content: '检查状态',
        createdAtMs: 1700001111111,
        queueState: 'SENT',
        msgStatus: 'done',
      );
      final ChatMessage botMsg = const ChatMessage(
        convId: convId,
        convSeq: 11,
        msgId: 5002,
        senderBotId: 88488,
        clientMsgId: 'cli-bot-preserve-2',
        senderName: '架构师Bot',
        isUser: false,
        content: '',
        createdAtMs: 1700002222222,
        msgStatus: 'streaming',
        isStreaming: true,
      );
      final ChatState initial = ChatState(
        activeConvId: convId,
        messagesByConv: <int, List<ChatMessage>>{
          convId: <ChatMessage>[userMsg, botMsg],
        },
        queuedByConv: const <int, List<QueuedMessage>>{},
        draftsByConv: const <int, String>{},
        usageByConv: const <int, ContextUsage>{},
        compactionsByConv: const <int, List<CompactionMarker>>{},
      );

      // Partial msg_updated on user message with status only (no sender_type/created_ms/client_msg_id).
      final ChatState afterUserPatch = reduceApplyMessagePush(
        initial,
        <String, Object?>{
          'event': 'msg_updated',
          'conv_id': convId,
          'msg_id': 5001,
          'status': 'done',
          'body_text': '检查状态（已补充）',
        },
      );
      final ChatMessage patchedUser =
          afterUserPatch.messagesByConv[convId]!.firstWhere((ChatMessage m) => m.msgId == 5001);
      expect(patchedUser.isUser, isTrue);
      expect(patchedUser.senderName, equals('老板'));
      expect(patchedUser.createdAtMs, equals(1700001111111));
      expect(patchedUser.clientMsgId, equals('cli-user-preserve-1'));
      expect(patchedUser.content, equals('检查状态（已补充）'));

      // Partial msg_updated on bot message with thinking_text only.
      final ChatState afterBotPatch = reduceApplyMessagePush(
        afterUserPatch,
        <String, Object?>{
          'event': 'msg_updated',
          'conv_id': convId,
          'msg_id': 5002,
          'thinking_text': '正在汇总指标',
          'body_text': '',
        },
      );
      final ChatMessage patchedBot =
          afterBotPatch.messagesByConv[convId]!.firstWhere((ChatMessage m) => m.msgId == 5002);
      expect(patchedBot.isUser, isFalse);
      expect(patchedBot.senderName, equals('架构师Bot'));
      expect(patchedBot.createdAtMs, equals(1700002222222));
      expect(patchedBot.clientMsgId, equals('cli-bot-preserve-2'));
      expect(patchedBot.thinkingSummary, equals('正在汇总指标'));

      // Direct defense-in-depth check on reduceUpsertOrderedMessage for zero createdAtMs & empty clientMsgId.
      final ChatState afterDirectUpsert = reduceUpsertOrderedMessage(
        afterBotPatch,
        const ChatMessage(
          convId: convId,
          convSeq: 11,
          msgId: 5002,
          clientMsgId: '',
          senderName: '架构师Bot',
          isUser: false,
          content: '最终答复',
          createdAtMs: 0,
        ),
      );
      final ChatMessage mergedBot =
          afterDirectUpsert.messagesByConv[convId]!.firstWhere((ChatMessage m) => m.msgId == 5002);
      expect(mergedBot.createdAtMs, equals(1700002222222));
      expect(mergedBot.clientMsgId, equals('cli-bot-preserve-2'));
      expect(mergedBot.content, equals('最终答复'));
    });

    test('Hard Assertion 3: segment=true, msg_kind=segment, and event=turn.segment NEVER settle liveStream early', () {
      const int convId = 98346;
      final TurnStreamSnapshot live = const TurnStreamSnapshot(
        convId: convId,
        botId: 86894,
        turnId: 701,
        active: true,
        phase: 'streaming',
        startedAtMs: 1700000005000,
      );
      final ChatState base = ChatState(
        activeConvId: convId,
        messagesByConv: const <int, List<ChatMessage>>{},
        queuedByConv: const <int, List<QueuedMessage>>{},
        draftsByConv: const <int, String>{},
        usageByConv: const <int, ContextUsage>{},
        compactionsByConv: const <int, List<CompactionMarker>>{},
        streamsByConv: <int, TurnStreamSnapshot>{convId: live},
      );

      final List<Map<String, Object?>> segmentPayloads = <Map<String, Object?>>[
        <String, Object?>{
          'event': 'msg_created',
          'conv_id': convId,
          'conv_seq': 1,
          'msg_id': 7001,
          'sender_bot_id': 86894,
          'turn_id': 701,
          'status': 'done',
          'segment': true,
          'body_text': '前段输出 A',
        },
        <String, Object?>{
          'event': 'msg_updated',
          'conv_id': convId,
          'conv_seq': 2,
          'msg_id': 7002,
          'sender_bot_id': 86894,
          'turn_id': 701,
          'status': 'done',
          'msg_kind': 'segment',
          'body_text': '前段输出 B',
        },
        <String, Object?>{
          'event': 'turn.segment',
          'conv_id': convId,
          'conv_seq': 3,
          'msg_id': 7003,
          'sender_bot_id': 86894,
          'turn_id': 701,
          'status': 'done',
          'body_text': '前段输出 C',
        },
      ];

      ChatState cur = base;
      for (final Map<String, Object?> payload in segmentPayloads) {
        cur = reduceApplyMessagePush(cur, payload);
        expect(
          cur.streamsByConv[convId],
          isNotNull,
          reason: 'Segment payload $payload must NOT destroy active liveStream',
        );
      }
      expect(cur.messagesByConv[convId], hasLength(3));
    });
  });

  group('BF-684 PT-684-2 (MOB-2): HttpWsPrimaryTransport RFC 6455 pingInterval=20s & half-open disconnect', () {
    test('configures real WebSocket socket.pingInterval == 20s on live HttpServer WS', () async {
      await HttpOverrides.runWithHttpOverrides(() async {
        final HttpServer server = await HttpServer.bind(InternetAddress.loopbackIPv4, 0);
        addTearDown(() => server.close(force: true));

        final List<WebSocket> serverSockets = <WebSocket>[];
        server.listen((HttpRequest req) async {
          if (req.uri.path == '/ws') {
            final WebSocket ws = await WebSocketTransformer.upgrade(req);
            serverSockets.add(ws);
            ws.listen((Object? raw) {
              final Map<String, Object?> msg =
                  jsonDecode(raw.toString()) as Map<String, Object?>;
              ws.add(jsonEncode(<String, Object?>{
                'id': msg['id'],
                'ok': true,
                'device_id': 'test-primary',
              }));
            });
            return;
          }
          final String body = await utf8.decoder.bind(req).join();
          final Map<String, Object?> rpc = jsonDecode(body) as Map<String, Object?>;
          req.response
            ..statusCode = HttpStatus.ok
            ..headers.contentType = ContentType.json
            ..write(jsonEncode(<String, Object?>{
              'id': rpc['id'],
              'ok': true,
              'device_id': 'test-primary',
            }));
          await req.response.close();
        });

        final PrimaryConnectionConfig cfg = PrimaryConnectionConfig(
          host: InternetAddress.loopbackIPv4.address,
          port: server.port,
          scheme: 'http',
          authToken: 'tok-bf684',
        );
        final HttpWsPrimaryTransport transport = HttpWsPrimaryTransport(
          connectionId: 1,
          config: cfg,
          endpoint: cfg.toEndpoint(),
        );
        addTearDown(() async {
          await transport.closeGracefully();
          for (final WebSocket ws in serverSockets) {
            await ws.close();
          }
        });

        await transport.sendRegister(<String, Object?>{'device_form_factor': 'phone'});
        expect(transport.isWsPushReady, isTrue);
        expect(
          transport.wsPingInterval,
          equals(HttpWsPrimaryTransport.kDefaultWsPingInterval),
        );
        expect(
          transport.activeWsPingInterval,
          equals(const Duration(seconds: 20)),
        );
      }, _RealHttpOverrides());
    });

    test('triggers onDisconnected when half-open peer drops RFC 6455 Pong beyond wsPingInterval', () async {
      await HttpOverrides.runWithHttpOverrides(() async {
        final ServerSocket rawServer =
            await ServerSocket.bind(InternetAddress.loopbackIPv4, 0);
        addTearDown(() => rawServer.close());

        final List<Socket> acceptedSockets = <Socket>[];
        rawServer.listen((Socket client) {
          acceptedSockets.add(client);
          final List<int> buf = <int>[];
          bool upgraded = false;
          bool helloReplied = false;
          client.listen((List<int> chunk) {
            buf.addAll(chunk);
            if (!upgraded) {
              final String text = utf8.decode(buf, allowMalformed: true);
              final int headerEnd = text.indexOf('\r\n\r\n');
              if (headerEnd < 0) return;
              final String headers = text.substring(0, headerEnd);
              if (headers.startsWith('POST ')) {
                final int bodyStart = headerEnd + 4;
                int contentLength = 0;
                for (final String line in headers.split('\r\n')) {
                  if (line.toLowerCase().startsWith('content-length:')) {
                    contentLength = int.tryParse(line.split(':').last.trim()) ?? 0;
                  }
                }
                if (buf.length < bodyStart + contentLength) return;
                final String bodyStr =
                    utf8.decode(buf.sublist(bodyStart, bodyStart + contentLength));
                final Map<String, Object?> rpc =
                    jsonDecode(bodyStr) as Map<String, Object?>;
                final String respJson = jsonEncode(<String, Object?>{
                  'id': rpc['id'],
                  'ok': true,
                  'device_id': 'half-open-primary',
                });
                final List<int> respBytes = utf8.encode(respJson);
                client.add(utf8.encode(
                  'HTTP/1.1 200 OK\r\n'
                  'Content-Type: application/json\r\n'
                  'Content-Length: ${respBytes.length}\r\n'
                  'Connection: close\r\n\r\n',
                ));
                client.add(respBytes);
                client.close();
                return;
              }
              String wsKey = '';
              for (final String line in headers.split('\r\n')) {
                if (line.toLowerCase().startsWith('sec-websocket-key:')) {
                  wsKey = line.split(':').last.trim();
                }
              }
              final String accept = base64Encode(
                sha1.convert(utf8.encode('${wsKey}258EAFA5-E914-47DA-95CA-C5AB0DC85B11')).bytes,
              );
              client.add(utf8.encode(
                'HTTP/1.1 101 Switching Protocols\r\n'
                'Upgrade: websocket\r\n'
                'Connection: Upgrade\r\n'
                'Sec-WebSocket-Accept: $accept\r\n\r\n',
              ));
              buf.removeRange(0, headerEnd + 4);
              upgraded = true;
            }
            if (upgraded && !helloReplied) {
              final String? frameText = _tryDecodeClientWsTextFrame(buf);
              if (frameText != null) {
                helloReplied = true;
                final Map<String, Object?> hello =
                    jsonDecode(frameText) as Map<String, Object?>;
                client.add(_encodeServerWsTextFrame(jsonEncode(<String, Object?>{
                  'id': hello['id'],
                  'ok': true,
                  'device_id': 'half-open-primary',
                })));
                buf.clear();
              }
            }
          });
        });

        final Completer<void> disconnected = Completer<void>();
        final PrimaryConnectionConfig cfg = PrimaryConnectionConfig(
          host: InternetAddress.loopbackIPv4.address,
          port: rawServer.port,
          scheme: 'http',
          authToken: 'tok-half-open',
        );
        final HttpWsPrimaryTransport transport = HttpWsPrimaryTransport(
          connectionId: 2,
          config: cfg,
          endpoint: cfg.toEndpoint(),
          wsPingInterval: const Duration(milliseconds: 120),
          onDisconnected: () {
            if (!disconnected.isCompleted) disconnected.complete();
          },
        );
        addTearDown(() async {
          await transport.closeGracefully();
          for (final Socket s in acceptedSockets) {
            s.destroy();
          }
        });

        await transport.sendRegister(<String, Object?>{'device_form_factor': 'phone'});
        expect(transport.isWsPushReady, isTrue);
        expect(
          transport.activeWsPingInterval,
          equals(const Duration(milliseconds: 120)),
        );
        await disconnected.future.timeout(const Duration(seconds: 3));
      }, _RealHttpOverrides());
    });
  });

  group('BF-684 PT-684-3 (MOB-3): starting phase pre-output label', () {
    test('TurnStreamSnapshot.phaseLabel maps starting to 正在启动引擎…', () {
      const TurnStreamSnapshot snap = TurnStreamSnapshot(
        convId: 1,
        botId: 101,
        turnId: 1,
        active: true,
        phase: 'starting',
        startedAtMs: 1700000000000,
      );
      expect(snap.phaseLabel, equals('正在启动引擎…'));
    });

    testWidgets('LiveTurnStreamBubble renders starting as pre-output 正在启动引擎…', (WidgetTester tester) async {
      final int nowMs = DateTime.now().millisecondsSinceEpoch;
      await tester.pumpWidget(
        ProviderScope(
          child: MaterialApp(
            home: Scaffold(
              body: LiveTurnStreamBubble(
                botName: '便携端研发',
                snapshot: TurnStreamSnapshot(
                  convId: 98343,
                  botId: 86894,
                  turnId: 88,
                  active: true,
                  phase: 'starting',
                  startedAtMs: nowMs,
                ),
              ),
            ),
          ),
        ),
      );
      await tester.pump();
      expect(find.textContaining('正在启动引擎…'), findsOneWidget);
      expect(find.textContaining('正在思考中'), findsNothing);
      expect(find.textContaining('处理中…'), findsNothing);
    });
  });
}
