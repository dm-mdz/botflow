// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/shared/diag/client_diag_ring.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/chat_push_helpers.dart';
import 'package:botflow_portable/shared/state/chat_state.dart';
import 'package:botflow_portable/shared/state/presence_state.dart';
import 'package:botflow_portable/shared/state/primary_session_controller.dart';
import 'package:botflow_portable/shared/state/server_clock.dart';
import 'package:botflow_portable/shared/widgets/chat_stream_and_process.dart';
import 'package:botflow_portable/shared/widgets/live_phase_status_line.dart';

import 'support/test_fixtures.dart';

class _NoopRpcClient implements PortableRpcClient {
  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
    int flags = 0,
  }) async =>
      const <String, Object?>{'ok': true};

  @override
  Future<Map<String, Object?>> callSensitive(
    int linkId,
    String method,
    Map<String, Object?> params,
  ) =>
      call(method, params, linkId: linkId);
}

void main() {
  setUp(() {
    ServerClock.instance.reset();
    clientDiagRing.reset();
  });

  tearDown(() {
    ServerClock.instance.reset();
  });

  group('[BF-673][BF-674] Portable Dual-Domain Clock Calibration & Sync', () {
    test(
      'PT1: dual-domain ServerClock isolates interleaved Mac(0s)+linux-host-01(+66s) streams with 0 global pollution, legacy elapsed fallback & reset on disconnect/connect',
      () async {
        const int localNow = 1766200000000;
        final ClientDiagRing diag = ClientDiagRing();
        final ServerClock clock = ServerClock(
          clock: () => DateTime.fromMillisecondsSinceEpoch(localNow),
        );

        // 1) Connected host (Mac, 0s offset) observed from top-level snapshot/5929.
        clock.observeHostServerClock(localNow, localNowMs: localNow, diagRing: diag);
        expect(clock.isCalibrated, isTrue);
        expect(clock.hostClockOffsetMs, 0);

        // 2) Interleaved concurrent streams:
        //    - Mac stream: running 15s (server_now_ms = localNow, turn_started_ms = localNow - 15000)
        //    - linux-host-01 stream (+66s host wall clock skew!): running 12s
        //      (server_now_ms = localNow + 66000, turn_started_ms = localNow + 66000 - 12000)
        final macRes = clock.resolveStreamLocalAnchorStartMs(
          turnStartedMs: localNow - 15000,
          itemServerNowMs: localNow,
          localNowMs: localNow,
        );
        final linuxHostRes = clock.resolveStreamLocalAnchorStartMs(
          turnStartedMs: localNow + 66000 - 12000,
          itemServerNowMs: localNow + 66000,
          localNowMs: localNow,
        );

        // Both compute exact 0s-error client local anchors!
        expect(localNow - macRes.anchorStartMs, 15000);
        expect(macRes.authoritative, isTrue);
        expect(localNow - linuxHostRes.anchorStartMs, 12000);
        expect(linuxHostRes.authoritative, isTrue);

        // CRITICAL P0-1: Global hostClockOffsetMs MUST remain 0 (0 pollution from linux-host-01 +66s stream!)
        expect(clock.hostClockOffsetMs, 0);

        // 3) Connected host desktop-win-01 (-4s) top-level calibration + 60s CLK_SYNC DFX.
        clock.observeHostServerClock(localNow - 4000, localNowMs: localNow, diagRing: diag);
        expect(clock.hostClockOffsetMs, -4000);
        final List<ClientDiagEntry> clkEntries = diag
            .entriesSnapshot()
            .where((ClientDiagEntry e) => e.ev == 'CLK_SYNC')
            .toList();
        expect(clkEntries, isNotEmpty);
        expect(clkEntries.first.fields.containsKey('ms'), isTrue);
        expect(clkEntries.first.fields.containsKey('stale_ms'), isTrue);

        // 4) Legacy core fallback (no server_now_ms, has elapsed_ms = 23000) anchors cleanly.
        final ServerClock legacyClock = ServerClock(
          clock: () => DateTime.fromMillisecondsSinceEpoch(localNow),
        );
        final legacyRes = legacyClock.resolveStreamLocalAnchorStartMs(
          elapsedMs: 23000,
          localNowMs: localNow,
        );
        expect(localNow - legacyRes.anchorStartMs, 23000);
        expect(legacyRes.authoritative, isTrue);

        // 5) Optimistic local start (off by 66s) gets hard-aligned on authoritative sample,
        //    while small <2000ms jitter smooths without backward jump in computeMonotonicElapsedMs.
        final hardRealign = clock.resolveStreamLocalAnchorStartMs(
          turnStartedMs: localNow + 66000 - 10000,
          itemServerNowMs: localNow + 66000,
          existingAnchorMs: localNow, // optimistic start 0s ago
          existingAuthoritative: false,
          sameTurn: true,
          localNowMs: localNow,
        );
        expect(localNow - hardRealign.anchorStartMs, 10000);

        final int noBackward = clock.computeMonotonicElapsedMs(
          startedAtMs: localNow - 9400, // 600ms jitter behind prevDisplayed=10000
          nowMs: localNow,
          prevDisplayedMs: 10000,
          sameTurn: true,
        );
        expect(noBackward, 10000);

        // 6) PrimarySessionController.disconnectAndClear() resets global ServerClock.instance!
        ServerClock.instance.observeHostServerClock(localNow + 5000, localNowMs: localNow);
        expect(ServerClock.instance.isCalibrated, isTrue);
        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(rpcClient: _NoopRpcClient()),
        );
        addTearDown(container.dispose);
        final PrimarySessionController ctrl =
            container.read(primarySessionControllerProvider);
        await ctrl.disconnectAndClear();
        expect(ServerClock.instance.isCalibrated, isFalse);
        expect(ServerClock.instance.hostClockOffsetMs, 0);
      },
    );

    test(
      'PT2: PresenceNotifier.resetSeqs clears bootEpoch=0 & logs PRES_WATERMARK_RESET; state=null noise frames are dropped',
      () {
        final PresenceNotifier notifier = PresenceNotifier(
          const PresenceState(
            entries: <int, BotPresenceEntry>{
              9: BotPresenceEntry(
                botId: 9,
                status: BotPresenceStatus.streaming,
                presenceSeq: 7282,
                execDeviceId: 'dev_mac',
                bootEpoch: 1797778428701,
                presenceCode: BotPresenceCode.thinking,
                activeConvId: 101,
                canStop: true,
              ),
            },
          ),
        );
        addTearDown(notifier.dispose);

        // 1) S8 noise frame {bot_id:9, presence_seq:9999, state:null, conv_id:0} MUST be dropped!
        final bool noiseApplied = notifier.applyPushJson(const <String, Object?>{
          'bot_id': 9,
          'presence_seq': 9999,
          'state': null,
          'state_name': null,
          'conv_id': 0,
        });
        expect(noiseApplied, isFalse);
        expect(notifier.state.forBot(9)?.status, BotPresenceStatus.streaming);
        expect(notifier.state.forBot(9)?.presenceCode, BotPresenceCode.thinking);
        expect(notifier.state.forBot(9)?.presenceSeq, 7282);

        // 2) resetSeqs() clears BOTH presenceSeq AND bootEpoch to 0 and emits DFX anchor.
        notifier.resetSeqs();
        final BotPresenceEntry? afterReset = notifier.state.forBot(9);
        expect(afterReset, isNotNull);
        expect(afterReset!.presenceSeq, 0);
        expect(afterReset.bootEpoch, 0);
        expect(
          clientDiagRing
              .entriesSnapshot()
              .any((ClientDiagEntry e) => e.ev == 'PRES_WATERMARK_RESET'),
          isTrue,
        );

        // 3) Low-seq fresh push (seq=1) after resetSeqs() is accepted & feeds host clock.
        const int hostNow = 1766200010000;
        final bool accepted = notifier.applyPushJson(const <String, Object?>{
          'bot_id': 9,
          'presence_seq': 1,
          'boot_epoch': 100,
          'state_name': 'IDLE',
          'exec_device_id': '',
          'server_now_ms': hostNow,
        });
        expect(accepted, isTrue);
        expect(notifier.state.forBot(9)?.status, BotPresenceStatus.idle);
        expect(notifier.state.forBot(9)?.execDeviceId, '');
        expect(ServerClock.instance.isCalibrated, isTrue);
      },
    );

    testWidgets(
      'PT3: LivePhaseStatusLine aligns skewed (+66s) turn_started_ms+server_now_ms within <=1s without tripping 120s watchdog, and applyResumeResponse distinguishes turn_id=0 by turnUid',
      (WidgetTester tester) async {
        final int localNow = DateTime.now().millisecondsSinceEpoch;
        // Remote execution host (linux-host-01) wall clock is +66s ahead of phone; turn ran 14s so far.
        final int remoteServerNow = localNow + 66000;
        final int remoteTurnStarted = remoteServerNow - 14000;

        // 1) Live push via reduceTurnStreamPush converts co-origin (turn_started_ms, server_now_ms)
        //    into local anchor ~14s ago, overriding any optimistic local start!
        final TurnStreamSnapshot optimistic = TurnStreamSnapshot(
          convId: 501,
          botId: 77,
          turnId: 0,
          turnUid: 'turn-uid-remote-a',
          active: true,
          phase: 'connecting',
          startedAtMs: localNow, // optimistic 0s
        );
        final TurnStreamSnapshot? calibrated = reduceTurnStreamPush(
          existing: optimistic,
          payload: <String, Object?>{
            'conv_id': 501,
            'bot_id': 77,
            'turn_id': 0,
            'turn_uid': 'turn-uid-remote-a',
            'kind': 'thinking',
            'delta': '分析中',
            'turn_started_ms': remoteTurnStarted,
            'server_now_ms': remoteServerNow,
          },
          nowMs: localNow,
        );
        expect(calibrated, isNotNull);
        expect(calibrated!.hasAuthoritativeStart, isTrue);
        expect((localNow - calibrated.startedAtMs - 14000).abs(), lessThanOrEqualTo(1000));
        // P0-1: Global host clock MUST NOT be polluted by per-stream remote server_now_ms!
        expect(ServerClock.instance.isCalibrated, isFalse);

        // 2) Render LivePhaseStatusLine with calibrated snapshot -> displays ~14s (<=1s error)
        //    and ticker remains ACTIVE (local-domain silence ~0s << 120s watchdog!).
        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(rpcClient: _NoopRpcClient()),
        );
        addTearDown(container.dispose);

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              home: Scaffold(
                body: LivePhaseStatusLine(snapshot: calibrated),
              ),
            ),
          ),
        );
        await tester.pump();
        final LivePhaseStatusLineState state = tester.state<LivePhaseStatusLineState>(
          find.byType(LivePhaseStatusLine),
        );
        expect(state.hasActiveTimer, isTrue);
        expect(find.textContaining('14s'), findsOneWidget);

        // 3) applyResumeResponse: two follower streams with turn_id=0 and DIFFERENT turn_uid
        //    do NOT collide as same turn (second turnUid replaces cleanly even with lower block_seq!).
        final StreamTimelineNotifier timeline =
            StreamTimelineNotifier(const StreamTimelineState.empty());
        addTearDown(timeline.dispose);

        final List<ResumedStreamRecord> first = timeline.applyResumeResponse(
          <String, Object?>{
            'server_now_ms': localNow,
            'active_streams': <Object?>[
              <String, Object?>{
                'conv_id': 601,
                'bot_id': 77,
                'turn_id': 0,
                'turn_uid': 'uid-turn-A',
                'phase': 'streaming',
                'block_seq': 50,
                'text': '旧轮较长文本内容',
                'turn_started_ms': remoteTurnStarted,
                'server_now_ms': remoteServerNow,
              },
            ],
          },
          localNowMs: localNow,
        );
        expect(first.single.turnUid, 'uid-turn-A');
        expect((localNow - first.single.startedAtMs - 14000).abs(), lessThanOrEqualTo(50));

        // New follower turn on same conv_id=601 with turn_id=0, different turn_uid='uid-turn-B'
        // and smaller block_seq=1 + shorter text MUST be applied (NOT rejected as stale same-turn)!
        final List<ResumedStreamRecord> second = timeline.applyResumeResponse(
          <String, Object?>{
            'server_now_ms': localNow,
            'active_streams': <Object?>[
              <String, Object?>{
                'conv_id': 601,
                'bot_id': 77,
                'turn_id': 0,
                'turn_uid': 'uid-turn-B',
                'phase': 'thinking',
                'block_seq': 1,
                'text': '',
                'turn_started_ms': localNow - 3000,
                'server_now_ms': localNow,
              },
            ],
          },
          localNowMs: localNow,
        );
        expect(second.length, 1);
        expect(second.single.turnUid, 'uid-turn-B');
        expect(timeline.snapshotState.liveForConv(601)?.turnUid, 'uid-turn-B');
      },
    );

    test(
      'PT4 [R1 P1-1]: 5929 resume batch with thinking+delta never double-subtracts hostClockOffsetMs under +66s (linux-host-01) or -4s (desktop-win-01)',
      () {
        for (final int hostSkewMs in const <int>[66000, -4000]) {
          ServerClock.instance.reset();
          const int localNow = 1766200000000;
          final int hostServerNow = localNow + hostSkewMs;
          final int turnStartedOnHost = hostServerNow - 14000; // exact 14s elapsed

          final StreamTimelineNotifier timeline =
              StreamTimelineNotifier(const StreamTimelineState.empty());
          final ChatNotifier chat = ChatNotifier(const ChatState.empty());
          addTearDown(timeline.dispose);
          addTearDown(chat.dispose);

          final List<ResumedStreamRecord> recs = timeline.applyResumeResponse(
            <String, Object?>{
              'server_now_ms': hostServerNow,
              'active_streams': <Object?>[
                <String, Object?>{
                  'conv_id': 701,
                  'bot_id': 88,
                  'turn_id': 42,
                  'turn_uid': 'uid-resume-$hostSkewMs',
                  'phase': 'streaming',
                  'thinking': '正在推理',
                  'text': '已开始输出',
                  'turn_started_ms': turnStartedOnHost,
                  'server_now_ms': hostServerNow,
                  'block_seq': 3,
                },
              ],
            },
            localNowMs: localNow,
          );
          expect(recs.length, 1);
          expect(ServerClock.instance.hostClockOffsetMs, hostSkewMs);

          final List<Map<String, Object?>> batch = buildResumeTurnStreamPayloads(
            rec: recs.single,
            prevText: '',
            prevThink: '',
          );
          expect(batch.length, 3); // phase + thinking + delta
          for (final Map<String, Object?> frame in batch) {
            expect(frame['local_anchor_start'], isTrue);
          }

          chat.applyTurnStreamBatch(batch);
          final TurnStreamSnapshot? snap = chat.state.streamFor(701);
          expect(snap, isNotNull);
          expect(snap!.hasAuthoritativeStart, isTrue);
          // MUST stay exact 14000ms (zero double-subtraction of +66000 or -4000!).
          expect((localNow - snap.startedAtMs - 14000).abs(), lessThanOrEqualTo(50));
        }
      },
    );

    test(
      'PT5 [R1 P1-2]: ChatStreamFrameBatcher preserves turn_started_ms/server_now_ms/turn_uid across <16ms coalescing & separates distinct turn_uid when turn_id=0',
      () {
        const int localNow = 1766200000000;
        // Connected to Mac (offset=0, calibrated=true) while streaming remote linux-host-01 (+66s, 14s elapsed).
        ServerClock.instance.observeHostServerClock(localNow, localNowMs: localNow);
        expect(ServerClock.instance.hostClockOffsetMs, 0);

        final int remoteServerNow = localNow + 66000;
        final int remoteTurnStarted = remoteServerNow - 14000;

        TurnStreamSnapshot? cur;
        final List<Map<String, Object?>> flushed = <Map<String, Object?>>[];
        final ChatStreamFrameBatcher batcher = ChatStreamFrameBatcher(
          onFlushBatch: (Map<String, Object?> payload, int ts) {
            flushed.add(payload);
            cur = reduceTurnStreamPush(existing: cur, payload: payload, nowMs: ts);
          },
        );
        addTearDown(batcher.dispose);

        // Token 1 flushes immediately (leading-edge) -> startedAtMs = localNow - 14000.
        batcher.enqueueOrFlush(
          convId: 801,
          kind: 'delta',
          nowMs: localNow,
          payload: <String, Object?>{
            'conv_id': 801,
            'bot_id': 9,
            'turn_id': 0,
            'turn_uid': 'uid-linux-host-01-1',
            'kind': 'delta',
            'delta': 'A',
            'turn_started_ms': remoteTurnStarted,
            'started_at_ms': remoteTurnStarted,
            'server_now_ms': remoteServerNow,
          },
        );
        expect(cur, isNotNull);
        expect((localNow - cur!.startedAtMs - 14000).abs(), lessThanOrEqualTo(50));

        // Token 2 arrives 5ms later (<16ms -> coalesced in PendingStreamDeltaBatch!).
        batcher.enqueueOrFlush(
          convId: 801,
          kind: 'delta',
          nowMs: localNow + 5,
          payload: <String, Object?>{
            'conv_id': 801,
            'bot_id': 9,
            'turn_id': 0,
            'turn_uid': 'uid-linux-host-01-1',
            'kind': 'delta',
            'delta': 'B',
            'turn_started_ms': remoteTurnStarted,
            'started_at_ms': remoteTurnStarted,
            'server_now_ms': remoteServerNow + 5,
          },
        );
        // Token 3 arrives 8ms later with turn_id=0 and DIFFERENT turn_uid='uid-linux-host-01-2'!
        // MUST synchronously flush uid-linux-host-01-1 first and keep uid-linux-host-01-2 separate!
        batcher.enqueueOrFlush(
          convId: 801,
          kind: 'delta',
          nowMs: localNow + 8,
          payload: <String, Object?>{
            'conv_id': 801,
            'bot_id': 9,
            'turn_id': 0,
            'turn_uid': 'uid-linux-host-01-2',
            'kind': 'delta',
            'delta': 'C',
            'turn_started_ms': localNow - 2000,
            'server_now_ms': localNow + 8,
          },
        );
        batcher.flushAll();

        // Expect 3 distinct flushed payloads (A, B for uid-linux-host-01-1, C for uid-linux-host-01-2).
        expect(flushed.length, 3);
        expect(flushed[1]['turn_uid'], 'uid-linux-host-01-1');
        expect(flushed[1]['server_now_ms'], remoteServerNow + 5);
        expect(flushed[1]['turn_started_ms'], remoteTurnStarted);
        expect(flushed[2]['turn_uid'], 'uid-linux-host-01-2');

        // Also verify standalone coalesced flush of uid-linux-host-01-1 NEVER collapses startedAtMs to future/0s!
        final TurnStreamSnapshot? afterToken2 = reduceTurnStreamPush(
          existing: reduceTurnStreamPush(existing: null, payload: flushed[0], nowMs: localNow),
          payload: flushed[1],
          nowMs: localNow + 5,
        );
        expect((localNow + 5 - afterToken2!.startedAtMs - 14005).abs(), lessThanOrEqualTo(50));
      },
    );

    testWidgets(
      'PT6 [R1 P2-1]: LiveTurnStreamBubble clamps <2000ms jitter monotonically & StreamTimelineNotifier stores calibrated anchor',
      (WidgetTester tester) async {
        final int localNow = DateTime.now().millisecondsSinceEpoch;
        final int remoteServerNow = localNow + 66000;
        final int remoteTurnStarted = remoteServerNow - 15000;

        // 1) StreamTimelineNotifier._applyTurnStreamPushNow stores client-local anchor (~15s ago).
        final StreamTimelineNotifier timeline =
            StreamTimelineNotifier(const StreamTimelineState.empty());
        addTearDown(timeline.dispose);
        timeline.applyTurnStreamPush(
          <String, Object?>{
            'conv_id': 901,
            'bot_id': 77,
            'turn_id': 0,
            'turn_uid': 'uid-p2-1',
            'kind': 'thinking',
            'delta': '检查中',
            'turn_started_ms': remoteTurnStarted,
            'server_now_ms': remoteServerNow,
          },
          nowMs: localNow,
        );
        final ResumedStreamRecord? liveRec = timeline.snapshotState.liveForConv(901);
        expect(liveRec, isNotNull);
        expect(liveRec!.hasAuthoritativeStart, isTrue);
        expect((localNow - liveRec.startedAtMs - 15000).abs(), lessThanOrEqualTo(50));

        // 2) LiveTurnStreamBubble clamps <2000ms backward jitter monotonically (stays at 15s, not 14s).
        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(rpcClient: _NoopRpcClient()),
        );
        addTearDown(container.dispose);

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              home: Scaffold(
                body: LiveTurnStreamBubble(
                  botName: 'Bot',
                  snapshot: TurnStreamSnapshot(
                    convId: 901,
                    botId: 77,
                    turnId: 0,
                    turnUid: 'uid-p2-1',
                    active: true,
                    phase: 'thinking',
                    startedAtMs: localNow - 15000,
                    hasAuthoritativeStart: true,
                  ),
                ),
              ),
            ),
          ),
        );
        await tester.pump();
        expect(find.textContaining('15s'), findsOneWidget);

        // Update with a 600ms backward jitter on the SAME turn -> MUST clamp at 15s!
        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              home: Scaffold(
                body: LiveTurnStreamBubble(
                  botName: 'Bot',
                  snapshot: TurnStreamSnapshot(
                    convId: 901,
                    botId: 77,
                    turnId: 0,
                    turnUid: 'uid-p2-1',
                    active: true,
                    phase: 'thinking',
                    startedAtMs: localNow - 14400,
                    hasAuthoritativeStart: true,
                  ),
                ),
              ),
            ),
          ),
        );
        await tester.pump();
        expect(find.textContaining('15s'), findsOneWidget);
      },
    );
  });
}
