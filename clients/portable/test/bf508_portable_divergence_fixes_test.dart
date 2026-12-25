import 'dart:async';
import 'dart:convert';
import 'dart:io';
import 'dart:typed_data';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/shared/proto/http_ws_transport.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/account_state.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/chat_state.dart';
import 'package:botflow_portable/shared/state/workspace_models.dart';
import 'package:botflow_portable/shared/widgets/chat_stream_and_process.dart';
import 'package:botflow_portable/shared/widgets/phone_chat_message_row.dart';
import 'package:botflow_portable/shared/widgets/turn_timeline_view.dart';

class _RealHttpOverrides extends HttpOverrides {}

class _ControllableTransport implements PrimaryTransport {
  _ControllableTransport({
    required this.connectionId,
    required this.endpoint,
    this.registerGate,
    this.throwOnRegister = false,
  });

  @override
  final int connectionId;
  @override
  final PrimaryEndpoint endpoint;
  final Completer<void>? registerGate;
  final bool throwOnRegister;

  bool _closed = false;
  int closeCount = 0;

  @override
  bool get isClosed => _closed;

  @override
  String get peerSpkiFingerprint => endpoint.spkiFingerprint;

  @override
  Future<void> sendRegister(Map<String, Object?> payload) async {
    if (registerGate != null) {
      await registerGate!.future;
    }
    if (throwOnRegister) {
      throw StateError('register failed on conn $connectionId');
    }
  }

  @override
  Future<Map<String, Object?>> sendRpc({
    required int linkId,
    required String method,
    required Map<String, Object?> params,
    required int frameFlags,
  }) async =>
      <String, Object?>{'ok': true};

  @override
  Future<void> closeGracefully() async {
    _closed = true;
    closeCount += 1;
  }
}

const BotItem _testBot = BotItem(
  id: 508,
  projId: 1,
  name: 'AuditBot',
  roleTitle: '研发',
  vendorId: 'claude',
  modelId: 'claude-sonnet-4-5',
  reasoningTier: 'medium',
  permMode: 'default',
  execDeviceId: 'dev-1',
  bindEpoch: 1,
  accentColorValue: 0xFF00A884,
  isManager: false,
  groupId: 0,
);

void main() {
  group('BF-508 P0-1: PrimaryConnector & HttpWsPrimaryTransport race guards', () {
    const PrimaryEndpoint ep1 = PrimaryEndpoint(
      deviceId: 'dev-1',
      host: '127.0.0.1',
      port: 41689,
      spkiFingerprint: 'aa:bb',
    );
    const PrimaryEndpoint ep2 = PrimaryEndpoint(
      deviceId: 'dev-2',
      host: '127.0.0.1',
      port: 41690,
      spkiFingerprint: 'cc:dd',
    );

    test('stale markDisconnected(expectedConnId) cannot kill newer connection', () async {
      final List<_ControllableTransport> transports = <_ControllableTransport>[];
      final PrimaryConnector connector = PrimaryConnector(
        transportFactory: (PrimaryEndpoint ep, int connId) async {
          final _ControllableTransport t = _ControllableTransport(
            connectionId: connId,
            endpoint: ep,
          );
          transports.add(t);
          return t;
        },
        ed25519Verifier: ({
          required Uint8List publicKey,
          required Uint8List message,
          required String signatureHex,
        }) =>
            true,
        trustedGroupPublicKey: Uint8List(32),
      );
      addTearDown(connector.dispose);

      expect(await connector.connect(ep1, isTablet: false), isTrue);
      expect(connector.state.activeConnectionId, 1);

      expect(await connector.connect(ep2, isTablet: false), isTrue);
      expect(connector.state.activeConnectionId, 2);
      expect(transports[0].isClosed, isTrue);

      // Late disconnect callbacks from connId 1 (both int and String) must be ignored.
      connector.markDisconnected(expectedConnId: 1);
      connector.markDisconnected(expectedConnId: '1');
      expect(connector.state.status, PrimaryConnStatus.connected);
      expect(connector.state.activeConnectionId, 2);
      expect(connector.hasScheduledReconnect, isFalse);

      // Matching connId 2 transitions to reconnecting once; duplicate callback is ignored.
      connector.markDisconnected(expectedConnId: 2, jitterFactor: 0);
      expect(connector.state.status, PrimaryConnStatus.reconnecting);
      expect(connector.state.activeConnectionId, isNull);
      expect(connector.state.reconnectAttempt, 1);
      expect(connector.hasScheduledReconnect, isTrue);

      connector.markDisconnected(expectedConnId: 2, jitterFactor: 0);
      expect(connector.state.reconnectAttempt, 1);
    });

    test('concurrent connect() supersedes older in-flight attempt & closes abandoned transport', () async {
      final Completer<void> slowRegisterGate = Completer<void>();
      final List<_ControllableTransport> transports = <_ControllableTransport>[];
      final PrimaryConnector connector = PrimaryConnector(
        transportFactory: (PrimaryEndpoint ep, int connId) async {
          final _ControllableTransport t = _ControllableTransport(
            connectionId: connId,
            endpoint: ep,
            registerGate: connId == 1 ? slowRegisterGate : null,
          );
          transports.add(t);
          return t;
        },
        ed25519Verifier: ({
          required Uint8List publicKey,
          required Uint8List message,
          required String signatureHex,
        }) =>
            true,
        trustedGroupPublicKey: Uint8List(32),
      );
      addTearDown(connector.dispose);

      final Future<bool> firstConnect = connector.connect(ep1, isTablet: false);
      await Future<void>.delayed(Duration.zero);

      // Second connect supersedes first while first is stuck in sendRegister.
      final bool secondOk = await connector.connect(ep2, isTablet: false);
      expect(secondOk, isTrue);
      expect(connector.state.activeConnectionId, 2);
      expect(connector.state.currentEndpoint?.deviceId, 'dev-2');

      // Now unblock first connect: it must close its abandoned transport & not overwrite conn 2.
      slowRegisterGate.complete();
      expect(await firstConnect, isFalse);
      expect(transports[0].isClosed, isTrue);
      expect(transports[1].isClosed, isFalse);
      expect(connector.state.status, PrimaryConnStatus.connected);
      expect(connector.state.activeConnectionId, 2);
    });

    test('sendRegister failure closes fresh transport cleanly without leaking orphan', () async {
      final List<_ControllableTransport> transports = <_ControllableTransport>[];
      final PrimaryConnector connector = PrimaryConnector(
        transportFactory: (PrimaryEndpoint ep, int connId) async {
          final _ControllableTransport t = _ControllableTransport(
            connectionId: connId,
            endpoint: ep,
            throwOnRegister: true,
          );
          transports.add(t);
          return t;
        },
        ed25519Verifier: ({
          required Uint8List publicKey,
          required Uint8List message,
          required String signatureHex,
        }) =>
            true,
        trustedGroupPublicKey: Uint8List(32),
      );
      addTearDown(connector.dispose);

      await expectLater(
        () => connector.connect(ep1, isTablet: false),
        throwsStateError,
      );
      expect(transports.length, 1);
      expect(transports.first.isClosed, isTrue);
      expect(connector.state.activeConnectionId, isNull);
    });

    test('HttpWsPrimaryTransport closes & marks _closed on WS handshake timeout, and fires onDisconnected once on drop', () async {
      await HttpOverrides.runWithHttpOverrides(() async {
      bool replyWsHello = false;
      WebSocket? serverWs;
      final HttpServer server = await HttpServer.bind(InternetAddress.loopbackIPv4, 0);
      addTearDown(() async {
        await serverWs?.close();
        await server.close(force: true);
      });

      server.listen((HttpRequest req) async {
        if (req.uri.path == '/rpc/sensitive' || req.uri.path == '/rpc') {
          await utf8.decoder.bind(req).join();
          req.response.statusCode = 200;
          req.response.write(jsonEncode(<String, Object?>{
            'id': 1,
            'ok': true,
            'result': <String, Object?>{'ok': true},
          }));
          await req.response.close();
          return;
        }
        if (req.uri.path == '/ws') {
          final WebSocket ws = await WebSocketTransformer.upgrade(req);
          serverWs = ws;
          ws.listen((Object? data) {
            if (replyWsHello && data is String) {
              final Map<String, Object?> frame =
                  (jsonDecode(data) as Map<Object?, Object?>)
                      .map((Object? k, Object? v) => MapEntry(k.toString(), v));
              ws.add(jsonEncode(<String, Object?>{
                'id': frame['id'],
                'ok': true,
              }));
            }
          });
        }
      });

      // 1. Handshake timeout must mark transport closed and not fire spurious onDisconnected.
      int timeoutDisconnects = 0;
      final PrimaryConnectionConfig timeoutCfg = PrimaryConnectionConfig(
        host: '127.0.0.1',
        port: server.port,
        connectTimeout: const Duration(milliseconds: 120),
        requestTimeout: const Duration(seconds: 2),
      );
      final HttpWsPrimaryTransport timeoutTransport = HttpWsPrimaryTransport(
        connectionId: 1,
        config: timeoutCfg,
        endpoint: timeoutCfg.toEndpoint(),
        onDisconnected: () => timeoutDisconnects += 1,
      );
      await expectLater(
        () => timeoutTransport.sendRegister(<String, Object?>{'device_form_factor': 'phone'}),
        throwsStateError,
      );
      expect(timeoutTransport.isClosed, isTrue);
      expect(timeoutDisconnects, 0);

      // 2. Successful handshake followed by server drop fires onDisconnected exactly once.
      replyWsHello = true;
      int dropDisconnects = 0;
      final Completer<void> dropCompleter = Completer<void>();
      final PrimaryConnectionConfig okCfg = PrimaryConnectionConfig(
        host: '127.0.0.1',
        port: server.port,
        connectTimeout: const Duration(seconds: 2),
        requestTimeout: const Duration(seconds: 2),
      );
      final HttpWsPrimaryTransport okTransport = HttpWsPrimaryTransport(
        connectionId: 2,
        config: okCfg,
        endpoint: okCfg.toEndpoint(),
        onDisconnected: () {
          dropDisconnects += 1;
          if (!dropCompleter.isCompleted) dropCompleter.complete();
        },
      );
      addTearDown(okTransport.closeGracefully);

      await okTransport.sendRegister(<String, Object?>{'device_form_factor': 'phone'});
      expect(okTransport.isWsPushReady, isTrue);

      await serverWs!.close();
      await dropCompleter.future.timeout(const Duration(seconds: 2));
      expect(dropDisconnects, 1);
      await okTransport.closeGracefully();
      expect(dropDisconnects, 1);
      }, _RealHttpOverrides());
    });
  });

  group('BF-508 P1-4: WebSocketMediaTransport concurrent coalescing & identity guard', () {
    test('coalesces concurrent sendFrame connects into single WS and cleanly reconnects after drop', () async {
      await HttpOverrides.runWithHttpOverrides(() async {
      int upgradeCount = 0;
      final List<WebSocket> serverSockets = <WebSocket>[];
      final List<int> binaryFrameLengths = <int>[];
      final Completer<void> fiveFramesReceived = Completer<void>();
      final Completer<void> reconnectFrameReceived = Completer<void>();

      final HttpServer server = await HttpServer.bind(InternetAddress.loopbackIPv4, 0);
      addTearDown(() async {
        for (final WebSocket ws in serverSockets) {
          await ws.close();
        }
        await server.close(force: true);
      });

      server.listen((HttpRequest req) async {
        if (req.uri.path == '/ws') {
          upgradeCount += 1;
          final int idx = upgradeCount;
          final WebSocket ws = await WebSocketTransformer.upgrade(req);
          serverSockets.add(ws);
          ws.listen((Object? data) {
            if (data is List<int>) {
              binaryFrameLengths.add(data.length);
              if (idx == 1 && binaryFrameLengths.length >= 5 && !fiveFramesReceived.isCompleted) {
                fiveFramesReceived.complete();
              }
              if (idx == 2 && !reconnectFrameReceived.isCompleted) {
                reconnectFrameReceived.complete();
              }
            }
          });
        }
      });

      final PrimaryConnectionConfig cfg = PrimaryConnectionConfig(
        host: '127.0.0.1',
        port: server.port,
        connectTimeout: const Duration(seconds: 2),
      );
      final WebSocketMediaTransport media = WebSocketMediaTransport(
        deviceId: 'dev-remote-1',
        configProvider: () => cfg,
      );
      addTearDown(media.sendKillAndCloseBounded);

      // Fire 5 concurrent sendFrame calls while disconnected -> must open ONLY 1 WS.
      await Future.wait<void>(<Future<void>>[
        for (int i = 0; i < 5; i += 1)
          media.sendFrame(Uint8List.fromList(<int>[1, 2, 3, i])),
      ]);
      await fiveFramesReceived.future.timeout(const Duration(seconds: 2));
      expect(upgradeCount, 1);
      expect(binaryFrameLengths.length, 5);

      // Server drops socket 1; next sendFrame opens socket 2 cleanly.
      await serverSockets.first.close();
      await Future<void>.delayed(const Duration(milliseconds: 80));
      await media.sendFrame(Uint8List.fromList(<int>[9, 8, 7]));
      await reconnectFrameReceived.future.timeout(const Duration(seconds: 2));
      expect(upgradeCount, 2);

      await media.sendKillAndCloseBounded();
      expect(media.isClosed, isTrue);
      }, _RealHttpOverrides());
    });
  });

  group('BF-508 P1-5: LiveTurnStreamBubble heartbeat-silence watchdog', () {
    testWidgets('continues past 120s when stream_heartbeat is fresh, stops when silent >= 120s', (WidgetTester tester) async {
      final int nowMs = DateTime.now().millisecondsSinceEpoch;
      final int started135sAgo = nowMs - 135000;

      // 1. Fresh heartbeat 5s ago -> must NOT freeze at 2m 0s and must keep active timer.
      final ChatNotifier freshChat = ChatNotifier(const ChatState.empty());
      freshChat.applyTurnStreamPush(
        <String, Object?>{
          'conv_id': 701,
          'bot_id': 508,
          'turn_id': 1,
          'kind': 'phase',
          'phase': 'thinking',
          'started_at_ms': started135sAgo,
        },
        nowMs: started135sAgo,
      );
      freshChat.applyTurnStreamPush(
        <String, Object?>{
          'conv_id': 701,
          'turn_id': 1,
          'event': 'stream_heartbeat',
        },
        nowMs: nowMs - 5000,
      );

      final TurnStreamSnapshot freshSnap = freshChat.state.streamsByConv[701]!;
      await tester.pumpWidget(
        ProviderScope(
          overrides: <Override>[
            chatProvider.overrideWith((Ref ref) => freshChat),
          ],
          child: MaterialApp(
            home: Scaffold(
              body: LiveTurnStreamBubble(
                snapshot: freshSnap,
                botName: 'AuditBot',
              ),
            ),
          ),
        ),
      );
      await tester.pump();

      final Text labelWidget =
          tester.widget<Text>(find.byKey(const Key('live_turn_phase_label')));
      expect(labelWidget.data, contains('2m 1'));
      final LiveTurnStreamBubbleState freshState =
          tester.state<LiveTurnStreamBubbleState>(find.byType(LiveTurnStreamBubble));
      expect(freshState.hasActiveTimer, isTrue);

      // 2. Silent for >= 120s (no heartbeat since startedAtMs 135s ago) -> watchdog stops timer.
      final ChatNotifier silentChat = ChatNotifier(const ChatState.empty());
      silentChat.applyTurnStreamPush(
        <String, Object?>{
          'conv_id': 702,
          'bot_id': 508,
          'turn_id': 2,
          'kind': 'phase',
          'phase': 'thinking',
          'started_at_ms': started135sAgo,
        },
        nowMs: started135sAgo,
      );
      final TurnStreamSnapshot silentSnap = silentChat.state.streamsByConv[702]!;
      await tester.pumpWidget(
        ProviderScope(
          overrides: <Override>[
            chatProvider.overrideWith((Ref ref) => silentChat),
          ],
          child: MaterialApp(
            home: Scaffold(
              body: LiveTurnStreamBubble(
                snapshot: silentSnap,
                botName: 'AuditBot',
              ),
            ),
          ),
        ),
      );
      await tester.pump();

      final LiveTurnStreamBubbleState silentState =
          tester.state<LiveTurnStreamBubbleState>(find.byType(LiveTurnStreamBubble));
      expect(silentState.hasActiveTimer, isFalse);
    });
  });

  group('BF-508 P1-6: TurnProcessCollapsePanel auto-collapse & single completion ticker with fallback', () {
    testWidgets('auto-collapses when streaming finishes unless user manually toggled', (WidgetTester tester) async {
      const List<StreamTimelineBlock> runningBlocks = <StreamTimelineBlock>[
        StreamTimelineBlock(
          seq: 1,
          kind: 'tool',
          toolId: 't1',
          name: 'read_file',
          status: 'running',
          summary: 'main.dart',
        ),
      ];
      const List<StreamTimelineBlock> doneBlocks = <StreamTimelineBlock>[
        StreamTimelineBlock(
          seq: 1,
          kind: 'tool',
          toolId: 't1',
          name: 'read_file',
          status: 'done',
          summary: 'main.dart',
        ),
      ];

      // Case A: Auto-expanded while running -> auto-collapses when done.
      await tester.pumpWidget(
        const MaterialApp(
          home: Scaffold(
            body: TurnTimelineView(
              blocks: runningBlocks,
              isStreaming: true,
              msgKeyId: 'auto_case',
            ),
          ),
        ),
      );
      expect(find.byKey(const Key('turn_process_steps_body')), findsOneWidget);

      await tester.pumpWidget(
        const MaterialApp(
          home: Scaffold(
            body: TurnTimelineView(
              blocks: doneBlocks,
              isStreaming: false,
              msgKeyId: 'auto_case',
            ),
          ),
        ),
      );
      expect(find.byKey(const Key('turn_process_steps_body')), findsNothing);

      // Case B: User manually expanded -> remains expanded after streaming completes.
      await tester.pumpWidget(
        const MaterialApp(
          home: Scaffold(
            body: TurnTimelineView(
              blocks: <StreamTimelineBlock>[
                StreamTimelineBlock(seq: 1, kind: 'thinking', text: '思考过程'),
              ],
              isStreaming: true,
              msgKeyId: 'manual_case',
            ),
          ),
        ),
      );
      expect(find.byKey(const Key('turn_process_steps_body')), findsNothing);
      await tester.tap(find.byKey(const Key('turn_process_toggle')));
      await tester.pump();
      expect(find.byKey(const Key('turn_process_steps_body')), findsOneWidget);

      await tester.pumpWidget(
        const MaterialApp(
          home: Scaffold(
            body: TurnTimelineView(
              blocks: <StreamTimelineBlock>[
                StreamTimelineBlock(seq: 1, kind: 'thinking', text: '思考过程'),
              ],
              isStreaming: false,
              msgKeyId: 'manual_case',
            ),
          ),
        ),
      );
      expect(find.byKey(const Key('turn_process_steps_body')), findsOneWidget);
    });

    testWidgets('PhoneChatMessageRow & TabletChatMessageRow render single bottom ticker and fall back to createdAtMs + elapsedMs', (WidgetTester tester) async {
      const int createdMs = 1765780000000;
      const int elapsedMs = 60 * 1000; // 1 min
      const int fallbackDoneMs = createdMs + elapsedMs;
      final DateTime fakeNow =
          DateTime.fromMillisecondsSinceEpoch(fallbackDoneMs + 3 * 60 * 1000);
      final MinuteClockNotifier clock = MinuteClockNotifier(
        nowProvider: () => fakeNow,
        startPaused: true,
      );

      const ChatMessage legacyMsg = ChatMessage(
        convId: 1,
        convSeq: 4,
        clientMsgId: 'msg_legacy_508',
        senderName: 'AuditBot',
        isUser: false,
        content: '历史消息无 finishedAtMs 字段，按 createdAtMs + elapsedMs 回退。',
        createdAtMs: createdMs,
        elapsedMs: elapsedMs,
        finishedAtMs: 0,
        status: 'done',
      );

      // Phone row: single bottom ticker using fallback timestamp (3 min ago).
      await tester.pumpWidget(
        ProviderScope(
          overrides: <Override>[
            minuteClockProvider.overrideWith((Ref ref) => clock),
          ],
          child: MaterialApp(
            home: Scaffold(
              body: PhoneChatMessageRow(
                message: legacyMsg,
                senderBot: _testBot,
                account: const AccountState.empty(),
                onCopy: () {},
              ),
            ),
          ),
        ),
      );
      await tester.pump();
      expect(find.byKey(const Key('msg_completed_rel_msg_legacy_508')), findsNothing);
      expect(find.byKey(const Key('msg_completed_rel_bottom_msg_legacy_508')), findsOneWidget);
      expect(find.text('已完成 · 3 分钟前'), findsOneWidget);

      // Tablet row: single bottom ticker using fallback timestamp (3 min ago).
      await tester.pumpWidget(
        ProviderScope(
          overrides: <Override>[
            minuteClockProvider.overrideWith((Ref ref) => clock),
          ],
          child: MaterialApp(
            home: Scaffold(
              body: TabletChatMessageRow(
                message: legacyMsg,
                senderBot: _testBot,
                onCopy: () {},
              ),
            ),
          ),
        ),
      );
      await tester.pump();
      expect(find.byKey(const Key('msg_completed_rel_msg_legacy_508')), findsNothing);
      expect(find.byKey(const Key('msg_completed_rel_bottom_msg_legacy_508')), findsOneWidget);
      expect(find.text('已完成 · 3 分钟前'), findsOneWidget);
    });
  });
}
