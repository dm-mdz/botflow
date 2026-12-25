import 'dart:async';
import 'dart:convert';
import 'dart:math' as math;
import 'dart:typed_data';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/plat/voice_vad_detector.dart';
import 'package:botflow_portable/shared/proto/gen/rpc.gen.dart';
import 'package:botflow_portable/shared/proto/gen/wire.gen.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/chat_state.dart';
import 'package:botflow_portable/shared/state/cluster_state.dart';
import 'package:botflow_portable/shared/state/presence_state.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/theme/bf_ui_primitives.dart';
import 'package:botflow_portable/shared/widgets/asr_settings_card.dart';
import 'package:botflow_portable/shared/widgets/markdown_block_cache.dart';
import 'package:botflow_portable/shared/widgets/phone_composer_chrome.dart';
import 'package:botflow_portable/shared/widgets/tool_step_classifier.dart';
import 'support/test_fixtures.dart';

/// Generates real 16kHz PCM16LE sine-wave bytes at normalized target [rms].
Uint8List _sinePcm16(int durationMs, {required double rms, double freqHz = 440.0}) {
  final int samples = (16000 * durationMs) ~/ 1000;
  final Uint8List out = Uint8List(samples * 2);
  final ByteData bd = ByteData.sublistView(out);
  final double amp = (rms * math.sqrt(2) * 32767.0).clamp(0.0, 32760.0);
  for (int i = 0; i < samples; i += 1) {
    final int s = (math.sin(2.0 * math.pi * freqHz * i / 16000.0) * amp).round();
    bd.setInt16(i * 2, s.clamp(-32768, 32767), Endian.little);
  }
  return out;
}

class _RecordedCall {
  const _RecordedCall(this.method, this.params, {this.sensitive = false});

  final String method;
  final Map<String, Object?> params;
  final bool sensitive;
}

class _StubRpc implements PortableRpcClient {
  final List<_RecordedCall> calls = <_RecordedCall>[];
  FutureOr<Map<String, Object?>> Function(String method, Map<String, Object?> params)?
      handler;

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
    int flags = 0,
  }) async {
    calls.add(_RecordedCall(method, Map<String, Object?>.from(params)));
    if (handler != null) {
      return await handler!(method, params);
    }
    return const <String, Object?>{'ok': true};
  }

  @override
  Future<Map<String, Object?>> callSensitive(
    int linkId,
    String method,
    Map<String, Object?> params,
  ) async {
    calls.add(
      _RecordedCall(method, Map<String, Object?>.from(params), sensitive: true),
    );
    if (handler != null) {
      return await handler!(method, params);
    }
    return const <String, Object?>{'ok': true};
  }
}

class _FakeBridgeTransport implements PrimaryTransport {
  _FakeBridgeTransport(this.connectionId, this.endpoint, this.onRpc);

  @override
  final int connectionId;
  @override
  final PrimaryEndpoint endpoint;
  final Future<Map<String, Object?>> Function(String method, Map<String, Object?> params)
      onRpc;
  bool _closed = false;

  @override
  bool get isClosed => _closed;

  @override
  String get peerSpkiFingerprint => endpoint.spkiFingerprint;

  @override
  Future<void> closeGracefully() async {
    _closed = true;
  }

  @override
  Future<void> sendRegister(Map<String, Object?> payload) async {}

  @override
  Future<Map<String, Object?>> sendRpc({
    required int linkId,
    required String method,
    required Map<String, Object?> params,
    required int frameFlags,
  }) =>
      onRpc(method, params);
}

void main() {
  group('BF-628 Rev3 Portable VAD (20ms sub-frame, hysteresis, 80ms final, 16s cap)', () {
    test('V-02: first utterance short 100ms command + manual stop commits via 100ms (>=3200B) final guard', () {
      final List<RecordedAudioSegment> segs = <RecordedAudioSegment>[];
      final VoiceVadDetector vad = VoiceVadDetector(onSegmentReady: segs.add);

      // 300ms quiet pre-roll + 100ms voiced command ("好") on first utterance (seq == 0).
      vad.ingestPcmFrame(
        pcmBytes: _sinePcm16(300, rms: 0.002),
        rms: 0.002,
        sampleRate: 16000,
        chunkMs: 300,
      );
      vad.ingestPcmFrame(
        pcmBytes: _sinePcm16(100, rms: 0.12),
        rms: 0.12,
        sampleRate: 16000,
        chunkMs: 100,
      );

      final String? emptyReason = vad.finishOnStop(emitFinal: true);
      expect(emptyReason, isNull);
      expect(segs.length, equals(1));
      expect(segs.first.isFinal, isTrue);
      expect(segs.first.durationMs, equals(400));
    });

    test('V-05 (BF-679 Yiwei 1:1): sub-threshold quiet room (< level 8) stays silent while soft speech triggers cleanly', () {
      final List<RecordedAudioSegment> segs = <RecordedAudioSegment>[];
      final VoiceVadDetector vad = VoiceVadDetector(onSegmentReady: segs.add);

      for (int i = 0; i < 20; i += 1) {
        vad.ingestPcmFrame(
          pcmBytes: _sinePcm16(100, rms: 0.002, freqHz: 120),
          rms: 0.002,
          sampleRate: 16000,
          chunkMs: 100,
        );
      }
      expect(vad.hasSpoken, isFalse);
      expect(VoiceVadDetector.calcYiweiAudioLevel(0.002), lessThan(VoiceVadDetector.yiweiLevelThreshold));

      // Quiet far-field speech (0.025 RMS -> Yiwei level ~75 >= 8) triggers cleanly.
      vad.ingestPcmFrame(
        pcmBytes: _sinePcm16(200, rms: 0.025),
        rms: 0.025,
        sampleRate: 16000,
        chunkMs: 200,
      );
      expect(vad.hasSpoken, isTrue);
      expect(vad.finishOnStop(emitFinal: true), isNull);
      expect(segs.length, equals(1));
    });

    test('V-06 (BF-679 Yiwei 1:1): 1.0s speech commits cleanly at 890ms trailing silence', () {
      final List<RecordedAudioSegment> segs = <RecordedAudioSegment>[];
      final VoiceVadDetector vad = VoiceVadDetector(onSegmentReady: segs.add);

      vad.ingestPcmFrame(
        pcmBytes: _sinePcm16(1000, rms: 0.12),
        rms: 0.12,
        sampleRate: 16000,
        chunkMs: 1000,
      );
      vad.ingestPcmFrame(
        pcmBytes: _sinePcm16(800, rms: 0.002),
        rms: 0.002,
        sampleRate: 16000,
        chunkMs: 800,
      );
      expect(segs, isEmpty);
      expect(vad.trailingSilenceMs, equals(800));

      vad.ingestPcmFrame(
        pcmBytes: _sinePcm16(100, rms: 0.002),
        rms: 0.002,
        sampleRate: 16000,
        chunkMs: 100,
      );
      expect(segs.length, equals(1));
      expect(segs.first.isFinal, isFalse);
    });

    test('V-07 (BF-736 Yiwei_C 1:1 single-frame silence reset): 1x20ms voiced frame immediately resets trailingSilenceMs to 0', () {
      final List<RecordedAudioSegment> segs = <RecordedAudioSegment>[];
      final VoiceVadDetector vad = VoiceVadDetector(onSegmentReady: segs.add);

      vad.ingestPcmFrame(
        pcmBytes: _sinePcm16(1000, rms: 0.12),
        rms: 0.12,
        sampleRate: 16000,
        chunkMs: 1000,
      );
      vad.ingestPcmFrame(
        pcmBytes: _sinePcm16(500, rms: 0.002),
        rms: 0.002,
        sampleRate: 16000,
        chunkMs: 500,
      );
      expect(vad.trailingSilenceMs, equals(500));

      // Single 20ms voiced frame immediately clears trailing silence to 0 without splitting.
      vad.ingestPcmFrame(
        pcmBytes: _sinePcm16(20, rms: 0.020),
        rms: 0.020,
        sampleRate: 16000,
        chunkMs: 20,
      );
      expect(vad.trailingSilenceMs, equals(0));
      expect(vad.effectiveLevelThreshold, equals(VoiceVadDetector.yiweiLevelThreshold));
      expect(segs, isEmpty);

      // Additional 20ms voiced continuation keeps trailingSilenceMs at 0 and voicedMs advancing.
      vad.ingestPcmFrame(
        pcmBytes: _sinePcm16(20, rms: 0.020),
        rms: 0.020,
        sampleRate: 16000,
        chunkMs: 20,
      );
      expect(vad.trailingSilenceMs, equals(0));
      expect(vad.voicedMs, equals(1040));
      expect(segs, isEmpty);
    });

    test('V-08: 16s hard segment ceiling keeps emitted PCM <= 512KB and base64 < 720KiB', () {
      expect(VoiceVadDetector.maxSegmentDurationMs, equals(16000));
      expect(VoiceVadDetector.defaultMaxSegmentBytes, equals(512000));
      expect(VoiceAsrNotifier.maxPcmBytesPerSegment, equals(512000));
      expect(VoiceAsrNotifier.maxBase64CharsPerSegment, equals(720000));

      final List<RecordedAudioSegment> segs = <RecordedAudioSegment>[];
      final VoiceVadDetector vad = VoiceVadDetector(onSegmentReady: segs.add);

      for (int i = 0; i < 18; i += 1) {
        vad.ingestPcmFrame(
          pcmBytes: _sinePcm16(1000, rms: 0.12),
          rms: 0.12,
          sampleRate: 16000,
          chunkMs: 1000,
        );
      }
      expect(segs.length, equals(1));
      expect(segs.first.pcmBytes.length, lessThanOrEqualTo(512000));
      expect(base64Encode(segs.first.pcmBytes).length, lessThan(720000));
    });
  });

  group('BF-628 Rev3 Proxy Fields (5720..5723), Failover Toast, Layer-2 & Settings UI', () {
    test('V-09/V-10: 5720..5723 proxy fields, Layer-1 failover toast, and offline/overflow errors', () async {
      final _StubRpc rpc = _StubRpc()
        ..handler = (String method, Map<String, Object?> params) {
          if (method == 'voice.asr.config.get') {
            return <String, Object?>{
              'ok': true,
              'enabled': true,
              'mode': 'local',
              'endpoint_url': 'http://127.0.0.1:8765/v1/audio/transcriptions',
              'model': 'sensevoice-v2',
              'language': 'zh',
              'proxy_device_id': 'dev_mac',
              'proxy_policy': 'auto_failover',
              'fallback_device_ids': <Object?>['dev_win'],
              'active_proxy_device_id': 'dev_mac',
              'proxy_candidates': <Object?>[
                <String, Object?>{
                  'device_id': 'dev_mac',
                  'name': 'MacMini',
                  'online': true,
                  'is_primary': true,
                  'is_local': true,
                  'has_api_key': false,
                  'local_asr_ready': true,
                },
                <String, Object?>{
                  'device_id': 'dev_win',
                  'name': 'desktop-win-01',
                  'online': true,
                  'is_primary': false,
                  'is_local': false,
                  'has_api_key': true,
                  'local_asr_ready': true,
                },
              ],
            };
          }
          if (method == 'voice.asr.config.set') {
            return <String, Object?>{
              'ok': true,
              ...params,
            };
          }
          if (method == 'voice.asr.test') {
            return <String, Object?>{
              'ok': true,
              'latency_ms': 42,
              'executed_on_device_id': 'dev_win',
              'failover_used': true,
              'failover_from_device_id': 'dev_mac',
            };
          }
          if (method == 'voice.asr.transcribe') {
            if (params['proxy_device_id'] == 'trigger_overflow') {
              return <String, Object?>{'ok': false, 'error_code': 1, 'error': 'DM_OVERFLOW'};
            }
            return <String, Object?>{
              'ok': true,
              'text': '切换成功测试',
              'executed_on_device_id': 'dev_win',
              'failover_used': true,
              'failover_from_device_id': 'dev_mac',
            };
          }
          return const <String, Object?>{'ok': true};
        };

      final VoiceAsrNotifier notifier =
          VoiceAsrNotifier(const VoiceAsrState.empty(), rpc: rpc);
      final VoiceAsrConfig? cfg = await notifier.loadConfig();
      expect(cfg, isNotNull);
      expect(cfg!.proxyDeviceId, equals('dev_mac'));
      expect(cfg.proxyPolicy, equals('auto_failover'));
      expect(cfg.fallbackDeviceIds, equals(<String>['dev_win']));
      expect(cfg.proxyCandidates.length, equals(2));

      // 5721 saveConfig sends sensitive frame with proxy fields.
      final bool saved = await notifier.saveConfig(
        proxyDeviceId: 'dev_win',
        proxyPolicy: 'pinned',
      );
      expect(saved, isTrue);
      final _RecordedCall setCall =
          rpc.calls.lastWhere((_RecordedCall c) => c.method == 'voice.asr.config.set');
      expect(setCall.sensitive, isTrue);
      expect(setCall.params['proxy_device_id'], equals('dev_win'));
      expect(setCall.params['proxy_policy'], equals('pinned'));

      // 5722 testConnection parses failover telemetry.
      final VoiceAsrTestResult testRes =
          await notifier.testConnection(proxyDeviceId: 'dev_mac');
      expect(testRes.ok, isTrue);
      expect(testRes.executedOnDeviceId, equals('dev_win'));
      expect(testRes.failoverUsed, isTrue);
      expect(testRes.failoverFromDeviceId, equals('dev_mac'));

      // 5723 transcribe produces failover toast & updates activeProxyDeviceId.
      final VoiceAsrTranscribeResult tr = await notifier.transcribePcm16Bytes(
        Uint8List(3200),
        proxyDeviceId: 'dev_mac',
        segSeq: 1,
      );
      expect(tr.ok, isTrue);
      expect(tr.failoverUsed, isTrue);
      expect(tr.failoverNotice, contains('MacMini'));
      expect(tr.failoverNotice, contains('desktop-win-01'));
      expect(notifier.state.config.activeProxyDeviceId, equals('dev_win'));

      // DM_OVERFLOW surfaces clear guidance instead of silent drop.
      final VoiceAsrTranscribeResult ov = await notifier.transcribePcm16Bytes(
        Uint8List(3200),
        proxyDeviceId: 'trigger_overflow',
        segSeq: 2,
      );
      expect(ov.ok, isFalse);
      expect(ov.errorMessage, contains('960 KiB'));
    });

    test('V-11: Layer-2 PrimaryConnector disconnect failover replays once idempotently and never retries 401', () async {
      int transcribeAttempts = 0;
      int failoverCalls = 0;
      final _StubRpc rpc = _StubRpc()
        ..handler = (String method, Map<String, Object?> params) {
          if (method == 'voice.asr.transcribe') {
            transcribeAttempts += 1;
            if (transcribeAttempts == 1) {
              throw Exception('SocketException: connection closed');
            }
            if (params['prompt'] == 'auth_err') {
              throw Exception('HTTP 401 Unauthorized');
            }
            return <String, Object?>{
              'ok': true,
              'text': '切核重放成功',
              'executed_on_device_id': 'dev_win',
            };
          }
          return const <String, Object?>{'ok': true};
        };

      final VoiceAsrNotifier notifier = VoiceAsrNotifier(
        const VoiceAsrState.empty(),
        rpc: rpc,
        onCoreFailover: () async {
          failoverCalls += 1;
          return (switched: true, hostName: 'desktop-win-01', deviceId: 'dev_win');
        },
      );

      final VoiceAsrTranscribeResult res = await notifier.transcribePcm16Bytes(
        Uint8List(3200),
        segSeq: 7,
      );
      expect(res.ok, isTrue);
      expect(res.text, equals('切核重放成功'));
      expect(res.failoverUsed, isTrue);
      expect(res.failoverNotice, contains('desktop-win-01'));
      expect(failoverCalls, equals(1));
      expect(transcribeAttempts, equals(2));
      expect(notifier.pendingFailoverSegmentCount, equals(0));

      // 401 auth error must NOT trigger Layer-2 core failover!
      final VoiceAsrTranscribeResult authFail = await notifier.transcribePcm16Bytes(
        Uint8List(3200),
        prompt: 'auth_err',
        segSeq: 8,
      );
      expect(authFail.ok, isFalse);
      expect(failoverCalls, equals(1));
    });

    testWidgets('AsrSettingsCard renders proxy host selector, policy toggle & active proxy status', (WidgetTester tester) async {
      final _StubRpc rpc = _StubRpc()
        ..handler = (String method, Map<String, Object?> params) =>
            <String, Object?>{'ok': true, ...params};

      final ProviderContainer container = ProviderContainer(
        overrides: buildTestFixtureOverrides(
          rpcClient: rpc,
          extra: <Override>[
            voiceAsrProvider.overrideWith(
              (Ref ref) => VoiceAsrNotifier(
                const VoiceAsrState(
                  loaded: true,
                  config: VoiceAsrConfig(
                    enabled: true,
                    mode: 'local',
                    proxyDeviceId: 'dev_mac',
                    proxyPolicy: 'auto_failover',
                    activeProxyDeviceId: 'dev_mac',
                    proxyCandidates: <VoiceProxyCandidate>[
                      VoiceProxyCandidate(
                        deviceId: 'dev_mac',
                        name: 'MacMini',
                        online: true,
                        isPrimary: true,
                        isLocal: true,
                        localAsrReady: true,
                      ),
                    ],
                  ),
                ),
                rpc: rpc,
              ),
            ),
            clusterProvider.overrideWith(
              (Ref ref) => ClusterNotifier(
                const ClusterState(
                  clusterEpoch: 1,
                  primaryDeviceId: 'dev_mac',
                  nodes: <ClusterNode>[
                    ClusterNode(
                      deviceId: 'dev_mac',
                      displayName: 'MacMini',
                      osLabel: 'macOS',
                      nodeTier: 10,
                      formFactor: DeviceFormFactor.desktop,
                      online: true,
                      rttMs: 1,
                      isPrimary: true,
                    ),
                    ClusterNode(
                      deviceId: 'dev_iphone',
                      displayName: 'iPhone13',
                      osLabel: 'iOS',
                      nodeTier: 1,
                      formFactor: DeviceFormFactor.phone,
                      online: true,
                      rttMs: 1,
                    ),
                  ],
                  managedByBot: <int, Set<String>>{},
                  auditEntries: <CrossDeviceAuditEntry>[],
                ),
                rpc: rpc,
              ),
            ),
          ],
        ),
      );
      addTearDown(container.dispose);

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: MaterialApp(
            theme: buildBotFlowTheme(Brightness.light),
            home: const Scaffold(
              body: SingleChildScrollView(child: AsrSettingsCard()),
            ),
          ),
        ),
      );
      await tester.pumpAndSettle();

      expect(find.byKey(const Key('settings_asr_proxy_device')), findsOneWidget);
      expect(find.byKey(const Key('settings_asr_proxy_policy')), findsOneWidget);
      expect(find.byKey(const Key('settings_asr_active_proxy')), findsOneWidget);
      expect(find.textContaining('当前生效代理：MacMini'), findsOneWidget);
      expect(find.textContaining('iPhone13'), findsNothing);
    });
  });

  group('BF-630 Rev3 Splits (tool_step_classifier, markdown_block_cache, ChatVisibilityGate & turn_uid)', () {
    test('tool_step_classifier prioritizes [终端] > [MCP] > [编辑]/[读取]/[搜索]/[目录]', () {
      expect(
        classifyToolStep('OUT=/tmp/a\nxcrun devicectl list; ls -la "\$OUT"').badgeLabel,
        equals('终端'),
      );
      expect(classifyToolStep('botflow_task_list').badgeLabel, equals('MCP'));
      expect(classifyToolStep('call_mcp_tool').badgeLabel, equals('MCP'));
      expect(
        summarizeToolCommandLine('OUT=/tmp/x\nadb screencap -p /sdcard/a.png\nls -la'),
        equals('adb screencap -p /sdcard/a.png'),
      );
    });

    test('MarkdownBlockCache reuses settled prefix blocks in O(1) while streaming tail', () {
      MarkdownBlockCache.clearAstCache();
      final String doc1 = '# Title\n\nParagraph settled.\n\nStreaming delta 1';
      final String doc2 = '# Title\n\nParagraph settled.\n\nStreaming delta 1 + more';

      MarkdownBlockCache.parseCachedNodes(doc1, streaming: true);
      final int parsesAfterFirst = MarkdownBlockCache.debugBlockParseCount;
      expect(parsesAfterFirst, equals(3));

      MarkdownBlockCache.parseCachedNodes(doc2, streaming: true);
      // Only the 1 active trailing block re-parsed; settled prefix blocks hit LRU!
      expect(MarkdownBlockCache.debugBlockParseCount, equals(parsesAfterFirst + 1));
      expect(
        MarkdownBlockCache.debugAstCacheLength,
        lessThanOrEqualTo(MarkdownBlockCache.maxAstCacheEntries),
      );
    });

    test('ChatVisibilityGate gates timelineNotifier + chatNotifier + TOPIC_MSG + reconnect 5929', () async {
      final List<String> rpcMethods = <String>[];
      final List<Map<String, Object?>> resumeParams = <Map<String, Object?>>[];
      final PrimaryConnector connector = PrimaryConnector(
        transportFactory: (PrimaryEndpoint ep, int connId) async =>
            _FakeBridgeTransport(connId, ep, (String method, Map<String, Object?> params) async {
          rpcMethods.add(method);
          if (method == 'chat.stream.resume') {
            resumeParams.add(Map<String, Object?>.from(params));
          }
          if (method == 'chat.snapshot') {
            return <String, Object?>{
              'ok': true,
              'conversations': <Object?>[
                <String, Object?>{'id': 101},
                <String, Object?>{'id': 202},
              ],
            };
          }
          return const <String, Object?>{'ok': true, 'items': <Object?>[]};
        }),
        ed25519Verifier: ({required publicKey, required message, required signatureHex}) => true,
        trustedGroupPublicKey: Uint8List(32),
      );
      addTearDown(connector.dispose);

      await connector.connect(
        const PrimaryEndpoint(
          host: '127.0.0.1',
          port: 41689,
          spkiFingerprint: 'fp',
          deviceId: 'dev_mac',
        ),
        isTablet: false,
      );

      final ChatNotifier chat = ChatNotifier(const ChatState.empty(), rpc: connector);
      final WorkspaceNotifier ws = WorkspaceNotifier(const WorkspaceState.empty());
      final PresenceNotifier presence = PresenceNotifier(const PresenceState.empty());
      final StreamTimelineNotifier timeline =
          StreamTimelineNotifier(const StreamTimelineState.empty());
      final VoiceAsrNotifier voiceAsr =
          VoiceAsrNotifier(const VoiceAsrState.empty(), rpc: connector);
      final ChatVisibilityGate gate = ChatVisibilityGate();

      final void Function() unbind = bindPrimaryConnectorPushBridge(
        connector: connector,
        chatNotifier: chat,
        workspaceNotifier: ws,
        presenceNotifier: presence,
        timelineNotifier: timeline,
        voiceAsrNotifier: voiceAsr,
        visibilityGate: gate,
        readChatState: () => chat.state,
      );
      addTearDown(unbind);

      // Foreground conv = 101; background conv = 202.
      gate.setChatForegroundVisible(true, convId: 101);
      await connector.dispatchPushEnvelope(
        topic: BfTopics.topicTurnStream,
        seq: 1,
        payload: const <String, Object?>{
          'conv_id': 202,
          'bot_id': 9,
          'turn_id': 0,
          'turn_uid': 'tu_bg_1',
          'kind': 'delta',
          'delta': 'background noise',
        },
      );
      chat.flushPendingStreamDeltas();
      timeline.flushPendingDeltas();

      // Presence updated, BOTH chatNotifier & timelineNotifier skipped, needsHydrate marked!
      expect(presence.state.forBot(9)?.presenceCode, equals(BotPresenceCode.streaming));
      expect(chat.state.streamsByConv.containsKey(202), isFalse);
      expect(timeline.snapshotState.liveByConv.containsKey(202), isFalse);
      expect(gate.needsHydrate(202), isTrue);

      // Background TOPIC_MSG triggers 0 loadHistory calls!
      rpcMethods.clear();
      await connector.dispatchPushEnvelope(
        topic: BfTopics.topicMsg,
        seq: 2,
        payload: const <String, Object?>{
          'event': 'msg_created',
          'conv_id': 202,
          'msg_id': 501,
        },
      );
      await Future<void>.delayed(Duration.zero);
      expect(rpcMethods.contains('chat.msg.history'), isFalse);

      // Leaving fullscreen chat -> reconnect/replay_gap fires 0 calls to 5929!
      gate.setChatForegroundVisible(false);
      resumeParams.clear();
      await connector.recoverFromSnapshot(reason: 'reconnect');
      await Future<void>.delayed(Duration.zero);
      expect(resumeParams, isEmpty);

      // Opening foreground conv 101 -> reconnect/replay_gap fires ONLY conv_id: 101!
      gate.setChatForegroundVisible(true, convId: 101);
      await connector.recoverFromSnapshot(reason: 'replay_gap');
      await Future<void>.delayed(Duration.zero);
      expect(resumeParams.length, equals(1));
      expect(resumeParams.first['conv_id'], equals(101));

      // TOPIC_TOOL_STATE voice.asr.config_updated triggers 5720 refresh.
      rpcMethods.clear();
      await connector.dispatchPushEnvelope(
        topic: BfTopics.topicToolState,
        seq: 3,
        payload: const <String, Object?>{'event': 'voice.asr.config_updated'},
      );
      await Future<void>.delayed(Duration.zero);
      expect(rpcMethods.contains('voice.asr.config.get'), isTrue);

      // turn_uid prevents turn_id == 0 cross-turn collision.
      chat.applyTurnStreamPush(
        const <String, Object?>{
          'conv_id': 101,
          'bot_id': 1,
          'turn_id': 0,
          'turn_uid': 'tu_A',
          'kind': 'delta',
          'delta': 'Turn A',
        },
        nowMs: 1000,
      );
      chat.flushPendingStreamDeltas(101);
      expect(chat.state.streamsByConv[101]?.content, equals('Turn A'));
      chat.applyTurnStreamPush(
        const <String, Object?>{
          'conv_id': 101,
          'bot_id': 1,
          'turn_id': 0,
          'turn_uid': 'tu_B',
          'kind': 'delta',
          'delta': 'Turn B',
        },
        nowMs: 2000,
      );
      chat.flushPendingStreamDeltas(101);
      expect(chat.state.streamsByConv[101]?.content, equals('Turn B'));
      expect(chat.state.streamsByConv[101]?.turnUid, equals('tu_B'));
    });

    testWidgets('01:00 + Option A Pure-Icon Composer Redline intact (cornerDownLeft queue + arrowUp send, 0 text)', (WidgetTester tester) async {
      await tester.pumpWidget(
        MaterialApp(
          home: Scaffold(
            body: ChatComposerActionButtons(
              isBusy: true,
              hasDraftInput: true,
              supportsSteer: true,
              isDark: false,
              compactMobile: true,
              onStopTurn: () {},
              onSubmitPrimary: () {},
              onSubmitQueue: () {},
            ),
          ),
        ),
      );
      final Finder sendBtn = find.byKey(const Key('composer_send_btn'));
      final Finder queueBtn = find.byKey(const Key('composer_queue_btn'));
      expect(sendBtn, findsOneWidget);
      expect(queueBtn, findsOneWidget);
      expect(find.descendant(of: sendBtn, matching: find.byType(Text)), findsNothing);
      expect(find.descendant(of: queueBtn, matching: find.byType(Text)), findsNothing);
      final BfLinearIcon sendIcon = tester.widget<BfLinearIcon>(
        find.descendant(of: sendBtn, matching: find.byType(BfLinearIcon)),
      );
      final BfLinearIcon queueIcon = tester.widget<BfLinearIcon>(
        find.descendant(of: queueBtn, matching: find.byType(BfLinearIcon)),
      );
      expect(sendIcon.kind, equals(BfIconKind.arrowUp));
      expect(queueIcon.kind, equals(BfIconKind.cornerDownLeft));
    });
  });
}
