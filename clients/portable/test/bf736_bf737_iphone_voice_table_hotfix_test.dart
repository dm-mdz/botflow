import 'dart:async';
import 'dart:io';
import 'dart:math' as math;
import 'dart:typed_data';

import 'package:flutter/foundation.dart'
    show TargetPlatform, debugDefaultTargetPlatformOverride;
// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/plat/audio_record_channel.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/chat_state.dart';
import 'package:botflow_portable/shared/widgets/chat_scroll_pin.dart';
import 'package:botflow_portable/shared/widgets/chat_widgets.dart';
import 'package:botflow_portable/shared/widgets/voice_record_button.dart';

import 'support/test_fixtures.dart';

Uint8List _sinePcm16(int durationMs, {required double rms, double freqHz = 440.0}) {
  final int samples = (16000 * durationMs) ~/ 1000;
  final Uint8List out = Uint8List(samples * 2);
  final ByteData bd = ByteData.sublistView(out);
  final double amp = (rms * math.sqrt2 * 32767.0).clamp(0.0, 32760.0);
  for (int i = 0; i < samples; i += 1) {
    final int s = (math.sin(2.0 * math.pi * freqHz * i / 16000.0) * amp)
        .round()
        .clamp(-32768, 32767);
    bd.setInt16(i * 2, s, Endian.little);
  }
  return out;
}

class _SpyHistoryChatNotifier extends ChatNotifier {
  _SpyHistoryChatNotifier(super.initial);

  int loadHistoryCalls = 0;
  final List<int> requestedBeforeSeqs = <int>[];

  @override
  Future<bool> loadHistory({
    required int convId,
    int beforeSeq = 0,
    int limit = 50,
    String botDisplayName = 'Bot',
  }) async {
    loadHistoryCalls += 1;
    requestedBeforeSeqs.add(beforeSeq);
    // Mimic real 5911 older-page arrival which grows maxScrollExtent above current viewport.
    await Future<void>.microtask(() {});
    if (!mounted) return false;
    final List<ChatMessage> existing =
        state.messagesByConv[convId] ?? const <ChatMessage>[];
    final List<ChatMessage> prepended = List<ChatMessage>.generate(
      12,
      (int i) {
        final int seq = math.max(1, beforeSeq - 12 + i);
        return ChatMessage(
          convId: convId,
          convSeq: seq,
          msgId: convId * 1000 + seq,
          clientMsgId: 'older_${convId}_$seq',
          senderName: 'Bot',
          isUser: false,
          content: '历史回补消息 #$seq\n撑开顶部高度',
          createdAtMs: 1700000000000 + seq * 1000,
        );
      },
    );
    state = state.copyWith(
      messagesByConv: Map<int, List<ChatMessage>>.from(state.messagesByConv)
        ..[convId] = <ChatMessage>[...prepended, ...existing],
    );
    return true;
  }
}

/// Simulates a native EventChannel + MethodChannel bridge where `sub.cancel()`
/// executes asynchronously (gated by [nextCancelGate]) and mirrors iOS
/// `BfAudioRecordBridge.onCancel`: if an old cancel completes AFTER a newer
/// `listen`, it clears the active sink and kills Session B's PCM stream!
class _StrictOrderAudioBridge implements AudioRecordBridge {
  final List<String> ops = <String>[];
  int _listenSeq = 0;
  int _startSeq = 0;
  int _stopSeq = 0;
  int _activeSinkGen = 0;
  bool _sinkAlive = false;
  bool throwOnNextStart = false;
  Completer<void>? nextStartGate;
  Completer<void>? nextCancelGate;

  StreamController<AudioPcmChunk>? _activeCtrl;

  @override
  Future<bool> hasPermission() async => true;

  @override
  Future<bool> requestPermission() async => true;

  @override
  Future<void> start({int sampleRate = AudioRecordChannel.defaultSampleRate}) async {
    _startSeq += 1;
    final int seq = _startSeq;
    ops.add('start#$seq');
    final Completer<void>? gate = nextStartGate;
    nextStartGate = null;
    if (gate != null) {
      await gate.future;
    }
    if (throwOnNextStart) {
      throwOnNextStart = false;
      throw const AudioRecordException(
        code: 'ERR_START_FAILED',
        message: 'simulated native start failure',
      );
    }
  }

  @override
  Future<void> stop() async {
    _stopSeq += 1;
    ops.add('stop#$_stopSeq');
  }

  void pushPcm(int durationMs, {required double rms}) {
    if (!_sinkAlive || _activeCtrl == null || _activeCtrl!.isClosed) {
      return;
    }
    _activeCtrl!.add(
      AudioPcmChunk(
        bytes: _sinePcm16(durationMs, rms: rms),
        rms: rms,
        durationMs: durationMs,
      ),
    );
  }

  @override
  Stream<AudioPcmChunk> get pcmStream => _TrackedCancelStream(this);

  StreamSubscription<AudioPcmChunk> _attachListener(
    void Function(AudioPcmChunk event)? onData, {
    Function? onError,
    void Function()? onDone,
    bool? cancelOnError,
  }) {
    _listenSeq += 1;
    final int mySeq = _listenSeq;
    ops.add('listen#$mySeq');
    _activeSinkGen = mySeq;
    _sinkAlive = true;
    final StreamController<AudioPcmChunk> ctrl =
        StreamController<AudioPcmChunk>.broadcast();
    _activeCtrl = ctrl;
    final StreamSubscription<AudioPcmChunk> inner = ctrl.stream.listen(
      onData,
      onError: onError,
      onDone: onDone,
      cancelOnError: cancelOnError,
    );
    return _AsyncCancelSubscription(
      inner: inner,
      onCancelAsync: () async {
        ops.add('cancel_begin#$mySeq');
        final Completer<void>? gate = nextCancelGate;
        nextCancelGate = null;
        if (gate != null) {
          await gate.future;
        }
        // Mirror native BfAudioRecordBridge.onCancel: clears eventSink unconditionally!
        _sinkAlive = false;
        if (_activeSinkGen == mySeq) {
          _activeCtrl = null;
        }
        await ctrl.close();
        ops.add('cancel_done#$mySeq');
      },
    );
  }
}

class _TrackedCancelStream extends Stream<AudioPcmChunk> {
  _TrackedCancelStream(this._bridge);
  final _StrictOrderAudioBridge _bridge;

  @override
  bool get isBroadcast => true;

  @override
  StreamSubscription<AudioPcmChunk> listen(
    void Function(AudioPcmChunk event)? onData, {
    Function? onError,
    void Function()? onDone,
    bool? cancelOnError,
  }) =>
      _bridge._attachListener(
        onData,
        onError: onError,
        onDone: onDone,
        cancelOnError: cancelOnError,
      );
}

class _AsyncCancelSubscription implements StreamSubscription<AudioPcmChunk> {
  _AsyncCancelSubscription({
    required this.inner,
    required this.onCancelAsync,
  });

  final StreamSubscription<AudioPcmChunk> inner;
  final Future<void> Function() onCancelAsync;
  bool _cancelled = false;

  static final Future<void> _nullCancelFuture =
      const Stream<Never>.empty().listen(null).cancel();

  @override
  Future<void> cancel() async {
    if (_cancelled) return;
    _cancelled = true;
    final Future<void> f = inner.cancel();
    if (!identical(f, _nullCancelFuture)) {
      await f;
    }
    await onCancelAsync();
  }

  @override
  void onData(void Function(AudioPcmChunk data)? handleData) =>
      inner.onData(handleData);

  @override
  void onDone(void Function()? handleDone) => inner.onDone(handleDone);

  @override
  void onError(Function? handleError) => inner.onError(handleError);

  @override
  void pause([Future<void>? resumeSignal]) => inner.pause(resumeSignal);

  @override
  void resume() => inner.resume();

  @override
  bool get isPaused => inner.isPaused;

  @override
  Future<E> asFuture<E>([E? futureValue]) => inner.asFuture<E>(futureValue);
}

class _FakeBuildContext extends Fake implements BuildContext {}

List<ChatMessage> _buildMidChatWithWideTable(int convId) {
  const String wideTableMd = '''
以下为跨端核验状态汇总：

| 平台端 | 构建产物名称 | 签名证书与指纹校验 | 内存基线 | 实机验收状态 | 备注与说明字段 |
| --- | --- | --- | --- | --- | --- |
| iPhone | BotFlow-iOS-Release-Signed.ipa | Apple Distribution TEAMID0000 Verified | 48.2 MB | PASS 0 P0 / 0 P1 | 支持横滑宽表 |
| Android | BotFlow-Android-Release-arm64.apk | Official Release Keystore SHA256 OK | 52.7 MB | PASS 0 P0 / 0 P1 | 双端零跳动 |
| macOS | BotFlow-macOS-arm64.dmg | Developer ID Application Notarized | 89.4 MB | PASS 0 P0 / 0 P1 | 桌面主线 |

```dart
void wideHorizontalCodeLine() { final String veryLongIdentifierForHorizontalScrollTest = 'abcdefghijklmnopqrstuvwxyz_0123456789_abcdefghijklmnopqrstuvwxyz_0123456789'; print(veryLongIdentifierForHorizontalScrollTest); }
```
''';
  return List<ChatMessage>.generate(30, (int i) {
    final int seq = 51 + i; // oldestSeq = 51 > 1 so loadHistory would trigger if unguarded!
    final bool isTableMsg = i == 15;
    return ChatMessage(
      convId: convId,
      convSeq: seq,
      msgId: convId * 1000 + seq,
      clientMsgId: 'msg_${convId}_$seq',
      senderName: seq.isOdd ? '我' : '架构师',
      isUser: seq.isOdd,
      content: isTableMsg
          ? wideTableMd
          : '对话消息 #$seq\n用于撑开垂直滚动高度，确保中段位置像素大于三百逻辑像素。',
      createdAtMs: 1700000000000 + seq * 1000,
    );
  });
}

void main() {
  TestWidgetsFlutterBinding.ensureInitialized();

  group('[BF-737] Markdown table & code block horizontal scroll isolation (iPhone & Android)', () {
    testWidgets(
      'tapping/nudging wide Markdown table at pixels=0 mid-chat triggers 0 loadHistory, 0.0px vertical jump, preserves scroll-pin, and still scrolls table horizontally',
      (WidgetTester tester) async {
        debugDefaultTargetPlatformOverride = TargetPlatform.iOS;
        tester.view.physicalSize = const Size(390, 844);
        tester.view.devicePixelRatio = 1.0;
        addTearDown(() {
          debugDefaultTargetPlatformOverride = null;
          tester.view.reset();
        });

        final ChatState seed = const ChatState.empty().copyWith(
          activeConvId: 101,
          messagesByConv: <int, List<ChatMessage>>{
            101: _buildMidChatWithWideTable(101),
          },
          hasMoreHistoryByConv: const <int, bool>{101: true},
        );
        final _SpyHistoryChatNotifier chatNotifier = _SpyHistoryChatNotifier(seed);
        final ProviderContainer container = ProviderContainer(
          overrides: <Override>[
            ...buildTestFixtureOverrides(),
            chatProvider.overrideWith((_) => chatNotifier),
          ],
        );
        addTearDown(container.dispose);

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: const MaterialApp(
              home: Scaffold(
                body: ChatMessageList(convId: 101, v21MobileStyle: true),
              ),
            ),
          ),
        );
        await tester.pumpAndSettle();

        final ScrollableState verticalScrollable = tester.state<ScrollableState>(
          find
              .descendant(
                of: find.byType(ChatMessageList),
                matching: find.byType(Scrollable),
              )
              .first,
        );
        expect(verticalScrollable.position.axis, equals(Axis.vertical));
        expect(verticalScrollable.position.maxScrollExtent, greaterThan(900));

        // Scroll vertically into mid-chat until the wide Markdown table is visible at offset > 300.
        final double midTarget =
            (verticalScrollable.position.maxScrollExtent * 0.52).clamp(350.0, verticalScrollable.position.maxScrollExtent - 250.0);
        verticalScrollable.position.jumpTo(midTarget);
        await tester.pumpAndSettle();

        // Ensure the wide Markdown table is rendered on screen.
        if (find.byKey(const Key('md_table')).evaluate().isEmpty) {
          await tester.scrollUntilVisible(
            find.byKey(const Key('md_table')),
            -120,
            scrollable: find
                .descendant(
                  of: find.byType(ChatMessageList),
                  matching: find.byType(Scrollable),
                )
                .first,
          );
          await tester.pumpAndSettle();
        }
        expect(find.byKey(const Key('md_table')), findsOneWidget);
        expect(verticalScrollable.position.pixels, greaterThan(300.0));
        expect(verticalScrollable.position.extentAfter, greaterThan(180.0));
        expect(find.byKey(const Key('chat_scroll_to_bottom_btn')), findsOneWidget);
        expect(chatNotifier.loadHistoryCalls, equals(0));

        final Finder tableScrollerFinder = find.descendant(
          of: find.byKey(const Key('md_table')),
          matching: find.byType(SingleChildScrollView),
        );
        expect(tableScrollerFinder, findsOneWidget);
        final SingleChildScrollView tableScrollView =
            tester.widget<SingleChildScrollView>(tableScrollerFinder);
        expect(tableScrollView.physics, isA<ClampingScrollPhysics>());

        final ScrollableState tableScrollable = tester.state<ScrollableState>(
          find.descendant(
            of: tableScrollerFinder,
            matching: find.byType(Scrollable),
          ),
        );
        expect(tableScrollable.position.axis, equals(Axis.horizontal));
        expect(tableScrollable.position.pixels, equals(0.0));
        expect(tableScrollable.position.maxScrollExtent, greaterThan(100.0));

        final double baselineVerticalPixels = verticalScrollable.position.pixels;

        // 1) Tap inside the Markdown table at pixels=0 -> 0 loadHistory, 0.0px vertical jump!
        await tester.tap(find.byKey(const Key('md_table')));
        await tester.pumpAndSettle();
        expect(chatNotifier.loadHistoryCalls, equals(0));
        expect(verticalScrollable.position.pixels, equals(baselineVerticalPixels));
        expect(find.byKey(const Key('chat_scroll_to_bottom_btn')), findsOneWidget);

        // 2) Nudge horizontally at left edge (pixels=0, simulating finger slip on tap):
        //    must NOT trigger loadHistory, must NOT jump vertical scroll, must NOT bounce < 0!
        await tester.drag(tableScrollerFinder, const Offset(36, 0));
        await tester.pumpAndSettle();
        expect(chatNotifier.loadHistoryCalls, equals(0));
        expect(verticalScrollable.position.pixels, equals(baselineVerticalPixels));
        expect(tableScrollable.position.pixels, equals(0.0));
        expect(find.byKey(const Key('chat_scroll_to_bottom_btn')), findsOneWidget);

        // 3) Intentional horizontal scroll leftward on wide table -> table moves pixels > 0,
        //    vertical chat stays rock-solid (0.0px jump, 0 loadHistory, scroll-pin unchanged)!
        await tester.drag(tableScrollerFinder, const Offset(-140, 0));
        await tester.pumpAndSettle();
        expect(tableScrollable.position.pixels, greaterThan(50.0));
        expect(chatNotifier.loadHistoryCalls, equals(0));
        expect(verticalScrollable.position.pixels, equals(baselineVerticalPixels));
        expect(find.byKey(const Key('chat_scroll_to_bottom_btn')), findsOneWidget);

        // 4) Scroll table back to pixels=0 (left edge): still 0 loadHistory & 0.0px vertical jump!
        await tester.drag(tableScrollerFinder, const Offset(200, 0));
        await tester.pumpAndSettle();
        expect(tableScrollable.position.pixels, equals(0.0));
        expect(chatNotifier.loadHistoryCalls, equals(0));
        expect(verticalScrollable.position.pixels, equals(baselineVerticalPixels));
        expect(find.byKey(const Key('chat_scroll_to_bottom_btn')), findsOneWidget);

        // 5) Code block horizontal SingleChildScrollView also uses ClampingScrollPhysics.
        if (find.byKey(const Key('md_code_block')).evaluate().isNotEmpty) {
          final SingleChildScrollView codeScrollView =
              tester.widget<SingleChildScrollView>(
            find.descendant(
              of: find.byKey(const Key('md_code_block')),
              matching: find.byType(SingleChildScrollView),
            ),
          );
          expect(codeScrollView.physics, isA<ClampingScrollPhysics>());
        }
      },
    );

    test('ChatScrollPinController defense-in-depth ignores depth!=0 and Axis.horizontal notifications without mutating state', () {
      int clock = 1000;
      final ChatScrollPinController pin =
          ChatScrollPinController(nowMsProvider: () => clock);
      pin.onListKeyChanged('dialog:10:1');
      pin.beginInitialBottomSettle();
      expect(pin.pinned, isTrue);
      expect(pin.isSettlingToBottom, isTrue);

      // Nested (depth=1) horizontal drag at pixels=0, maxScrollExtent=400 MUST NOT unpin or cancel settle!
      final ScrollUpdateNotification nestedHoriz = ScrollUpdateNotification(
        metrics: FixedScrollMetrics(
          minScrollExtent: 0,
          maxScrollExtent: 400,
          pixels: 0,
          viewportDimension: 320,
          axisDirection: AxisDirection.right,
          devicePixelRatio: 1.0,
        ),
        context: _FakeBuildContext(),
        dragDetails: DragUpdateDetails(globalPosition: Offset.zero),
        depth: 1,
      );
      expect(pin.handleScrollNotification(nestedHoriz), isFalse);
      expect(pin.pinned, isTrue);
      expect(pin.isSettlingToBottom, isTrue);

      // Depth=0 horizontal notification also ignored.
      final ScrollUpdateNotification depth0Horiz = ScrollUpdateNotification(
        metrics: FixedScrollMetrics(
          minScrollExtent: 0,
          maxScrollExtent: 400,
          pixels: 0,
          viewportDimension: 320,
          axisDirection: AxisDirection.right,
          devicePixelRatio: 1.0,
        ),
        context: _FakeBuildContext(),
        dragDetails: DragUpdateDetails(globalPosition: Offset.zero),
      );
      expect(pin.handleScrollNotification(depth0Horiz), isFalse);
      expect(pin.pinned, isTrue);
      expect(pin.isSettlingToBottom, isTrue);

      // Nested ScrollMetricsNotification (depth=1 or horizontal) MUST return false without jumping!
      final ScrollController dummyCtrl = ScrollController();
      addTearDown(dummyCtrl.dispose);
      final ScrollMetricsNotification nestedMetrics = ScrollMetricsNotification(
        metrics: FixedScrollMetrics(
          minScrollExtent: 0,
          maxScrollExtent: 400,
          pixels: 0,
          viewportDimension: 320,
          axisDirection: AxisDirection.right,
          devicePixelRatio: 1.0,
        ),
        context: _FakeBuildContext(),
      );
      expect(pin.handleScrollMetricsNotification(nestedMetrics, dummyCtrl), isFalse);
      expect(pin.pinned, isTrue);
      expect(pin.isSettlingToBottom, isTrue);
    });
  });

  group('[BF-736] Dart audio serialized sub.cancel() & VPIO quiet-speech VAD', () {
    test('rapid stop(emitFinal: true) -> immediate Session B start awaits sub.cancel() strictly BEFORE Session B listen + start', () async {
      final _StrictOrderAudioBridge bridge = _StrictOrderAudioBridge();
      final List<RecordedAudioSegment> segsA = <RecordedAudioSegment>[];
      final List<RecordedAudioSegment> segsB = <RecordedAudioSegment>[];

      final AudioSegmentRecorder recA = AudioSegmentRecorder(
        bridge: bridge,
        onSegmentReady: segsA.add,
      );
      final AudioSegmentRecorder recB = AudioSegmentRecorder(
        bridge: bridge,
        onSegmentReady: segsB.add,
      );

      expect(await recA.start(), isTrue);
      bridge.pushPcm(400, rms: 0.08);

      // Hold Session A's async sub.cancel() behind a gate to prove serialization!
      final Completer<void> cancelGateA = Completer<void>();
      bridge.nextCancelGate = cancelGateA;

      final Future<void> stopAFuture = recA.stop(emitFinal: true);
      final Future<bool> startBFuture = recB.start();

      // Let bridge.stop() and drain microtask advance into cancel_begin#1.
      await Future<void>.delayed(const Duration(milliseconds: 20));
      expect(bridge.ops, contains('stop#1'));
      expect(bridge.ops, contains('cancel_begin#1'));
      // CRITICAL: Session B MUST NOT have called listen#2 or start#2 while cancel#1 is in flight!
      expect(bridge.ops, isNot(contains('listen#2')));
      expect(bridge.ops, isNot(contains('start#2')));

      cancelGateA.complete();
      await stopAFuture;
      expect(await startBFuture, isTrue);

      // Verify strict causal ordering: stop#1 < cancel_begin#1 < cancel_done#1 < listen#2 < start#2.
      final int idxStop1 = bridge.ops.indexOf('stop#1');
      final int idxCancelBegin1 = bridge.ops.indexOf('cancel_begin#1');
      final int idxCancelDone1 = bridge.ops.indexOf('cancel_done#1');
      final int idxListen2 = bridge.ops.indexOf('listen#2');
      final int idxStart2 = bridge.ops.indexOf('start#2');
      expect(idxStop1, greaterThanOrEqualTo(0));
      expect(idxCancelBegin1, greaterThan(idxStop1));
      expect(idxCancelDone1, greaterThan(idxCancelBegin1));
      expect(idxListen2, greaterThan(idxCancelDone1));
      expect(idxStart2, greaterThan(idxListen2));

      // Session A emitted its final segment cleanly.
      expect(segsA.length, equals(1));
      expect(segsA.first.isFinal, isTrue);

      // Session B's eventSink stayed alive -> receives PCM and emits ASR segment cleanly!
      bridge.pushPcm(400, rms: 0.08);
      bridge.pushPcm(920, rms: 0.0005);
      await Future<void>.delayed(Duration.zero);
      expect(segsB.length, equals(1));
      expect(segsB.first.pcmBytes.length, greaterThanOrEqualTo(3200));

      await recB.stop(emitFinal: false);
    });

    test('rapid stop(emitFinal: false) -> immediate Session B start awaits sub.cancel() strictly BEFORE Session B listen + start', () async {
      final _StrictOrderAudioBridge bridge = _StrictOrderAudioBridge();
      final List<RecordedAudioSegment> segsA = <RecordedAudioSegment>[];
      final List<RecordedAudioSegment> segsB = <RecordedAudioSegment>[];

      final AudioSegmentRecorder recA = AudioSegmentRecorder(
        bridge: bridge,
        onSegmentReady: segsA.add,
      );
      final AudioSegmentRecorder recB = AudioSegmentRecorder(
        bridge: bridge,
        onSegmentReady: segsB.add,
      );

      expect(await recA.start(), isTrue);
      bridge.pushPcm(400, rms: 0.08);

      final Completer<void> cancelGateA = Completer<void>();
      bridge.nextCancelGate = cancelGateA;

      final Future<void> stopAFuture = recA.stop(emitFinal: false);
      final Future<bool> startBFuture = recB.start();

      await Future<void>.delayed(const Duration(milliseconds: 20));
      expect(bridge.ops, contains('cancel_begin#1'));
      expect(bridge.ops, isNot(contains('listen#2')));
      expect(bridge.ops, isNot(contains('start#2')));

      cancelGateA.complete();
      await stopAFuture;
      expect(await startBFuture, isTrue);

      final int idxCancelDone1 = bridge.ops.indexOf('cancel_done#1');
      final int idxListen2 = bridge.ops.indexOf('listen#2');
      final int idxStart2 = bridge.ops.indexOf('start#2');
      expect(idxCancelDone1, greaterThan(0));
      expect(idxListen2, greaterThan(idxCancelDone1));
      expect(idxStart2, greaterThan(idxListen2));

      expect(segsA, isEmpty);
      bridge.pushPcm(400, rms: 0.08);
      bridge.pushPcm(920, rms: 0.0005);
      await Future<void>.delayed(Duration.zero);
      expect(segsB.length, equals(1));

      await recB.stop(emitFinal: false);
    });

    test('failed or aborted start() awaits sub.cancel() inside serialized queue before Session B starts', () async {
      final _StrictOrderAudioBridge bridge = _StrictOrderAudioBridge();
      final List<RecordedAudioSegment> segsB = <RecordedAudioSegment>[];

      // Case 1: Session A bridge.start() throws -> its cancel completes before Session B starts.
      bridge.throwOnNextStart = true;
      final Completer<void> failCancelGate = Completer<void>();
      bridge.nextCancelGate = failCancelGate;

      final AudioSegmentRecorder recA = AudioSegmentRecorder(
        bridge: bridge,
        onSegmentReady: (_) {},
      );
      final AudioSegmentRecorder recB = AudioSegmentRecorder(
        bridge: bridge,
        onSegmentReady: segsB.add,
      );

      final Future<bool> startAFuture = recA.start();
      final Future<bool> startBFuture = recB.start();

      await Future<void>.delayed(const Duration(milliseconds: 20));
      expect(bridge.ops, contains('cancel_begin#1'));
      expect(bridge.ops, isNot(contains('listen#2')));

      failCancelGate.complete();
      expect(await startAFuture, isFalse);
      expect(await startBFuture, isTrue);

      expect(
        bridge.ops.indexOf('listen#2'),
        greaterThan(bridge.ops.indexOf('cancel_done#1')),
      );

      bridge.pushPcm(400, rms: 0.08);
      bridge.pushPcm(920, rms: 0.0005);
      await Future<void>.delayed(Duration.zero);
      expect(segsB.length, equals(1));
      await recB.stop(emitFinal: false);

      // Case 2: Session C aborted mid-bridge.start() -> its cancel completes before Session D starts.
      bridge.ops.clear();
      final List<RecordedAudioSegment> segsD = <RecordedAudioSegment>[];
      final Completer<void> startGateC = Completer<void>();
      final Completer<void> abortCancelGateC = Completer<void>();
      bridge.nextStartGate = startGateC;
      bridge.nextCancelGate = abortCancelGateC;

      final AudioSegmentRecorder recC = AudioSegmentRecorder(
        bridge: bridge,
        onSegmentReady: (_) {},
      );
      final AudioSegmentRecorder recD = AudioSegmentRecorder(
        bridge: bridge,
        onSegmentReady: segsD.add,
      );

      final Future<bool> startCFuture = recC.start();
      await Future<void>.delayed(Duration.zero);
      expect(bridge.ops, contains('start#3'));
      unawaited(recC.stop(emitFinal: false));
      final Future<bool> startDFuture = recD.start();

      startGateC.complete();
      await Future<void>.delayed(const Duration(milliseconds: 20));
      expect(bridge.ops, contains('cancel_begin#3'));
      expect(bridge.ops, isNot(contains('listen#4')));

      abortCancelGateC.complete();
      expect(await startCFuture, isFalse);
      expect(await startDFuture, isTrue);
      expect(
        bridge.ops.indexOf('listen#4'),
        greaterThan(bridge.ops.indexOf('cancel_done#3')),
      );

      bridge.pushPcm(400, rms: 0.08);
      bridge.pushPcm(920, rms: 0.0005);
      await Future<void>.delayed(Duration.zero);
      expect(segsD.length, equals(1));
      await recD.stop(emitFinal: false);
    });

    test('VoiceVadDetector does not starve realistic quiet speech after VPIO startup zeros or transient room noise', () {
      // 1) 300ms VPIO zero-startup followed by quiet speech (rms=0.005 -> level ~32) + 900ms silence.
      final List<RecordedAudioSegment> segs1 = <RecordedAudioSegment>[];
      final VoiceVadDetector vad1 = VoiceVadDetector(onSegmentReady: segs1.add);
      vad1.ingestPcmFrame(
        pcmBytes: _sinePcm16(300, rms: 0.0),
        rms: 0.0,
        sampleRate: 16000,
        chunkMs: 300,
      );
      vad1.ingestPcmFrame(
        pcmBytes: _sinePcm16(600, rms: 0.005),
        rms: 0.005,
        sampleRate: 16000,
        chunkMs: 600,
      );
      vad1.ingestPcmFrame(
        pcmBytes: _sinePcm16(920, rms: 0.0005),
        rms: 0.0005,
        sampleRate: 16000,
        chunkMs: 920,
      );
      expect(segs1.length, equals(1));

      // 2) 0ms onset delay + fixed threshold=8 + 20ms chunk parity (zero adaptive climb).
      final List<RecordedAudioSegment> segs2 = <RecordedAudioSegment>[];
      final VoiceVadDetector vad2 = VoiceVadDetector(onSegmentReady: segs2.add);
      vad2.ingestPcmFrame(
        pcmBytes: _sinePcm16(20, rms: 0.006),
        rms: 0.006,
        sampleRate: 16000,
        chunkMs: 20,
      );
      expect(vad2.hasSpoken, isTrue);
      expect(vad2.voicedMs, equals(20));
      expect(vad2.noiseFloorLevel, equals(0.0));
      expect(vad2.noiseFloorSeeded, isTrue);
      expect(vad2.effectiveLevelThreshold, equals(VoiceVadDetector.yiweiLevelThreshold));
      vad2.ingestPcmFrame(
        pcmBytes: _sinePcm16(580, rms: 0.006),
        rms: 0.006,
        sampleRate: 16000,
        chunkMs: 580,
      );
      vad2.ingestPcmFrame(
        pcmBytes: _sinePcm16(920, rms: 0.0005),
        rms: 0.0005,
        sampleRate: 16000,
        chunkMs: 920,
      );
      expect(segs2.length, equals(1));
    });

    test('BF-736 full fix contracts: 20ms chunking, 3:1 48kHz fast-path, AGC=0, zero MaskFilter.blur & repaint-listenable wave button', () {
      final String swiftSrc =
          File('ios/Runner/BfAudioRecordBridge.swift').readAsStringSync();
      expect(swiftSrc, contains('chunkSamples16k = 320'));
      expect(
        swiftSrc,
        contains('kAUVoiceIOProperty_VoiceProcessingEnableAGC, kAudioUnitScope_Global, 0, UInt32(0)'),
      );
      expect(swiftSrc, contains('useFast48kPath'));
      expect(swiftSrc, contains('sum / 3'));
      expect(swiftSrc, contains('bf_voice_diag.log'));

      final String glowSrc =
          File('lib/shared/widgets/voice_capsule_glow_painter.dart')
              .readAsStringSync();
      expect(glowSrc, isNot(contains('MaskFilter.blur')));

      final String btnSrc =
          File('lib/shared/widgets/voice_record_button.dart').readAsStringSync();
      expect(btnSrc, isNot(contains('AnimatedContainer')));
      expect(btnSrc, contains('repaint: _animTick'));
      expect(btnSrc, contains('onEmptyAudio:'));
      expect(btnSrc, contains('说话时间过短，已自动取消'));
      expect(btnSrc, contains('未检测到有效语音，已取消'));
    });

    testWidgets('VoiceRecordButton onEmptyAudio surfaces user notice for silent and too_short stops',
        (WidgetTester tester) async {
      final _StrictOrderAudioBridge bridge = _StrictOrderAudioBridge();
      final List<String> notices = <String>[];
      final ProviderContainer container = ProviderContainer(
        overrides: buildTestFixtureOverrides(
          extra: <Override>[
            audioRecordChannelProvider.overrideWithValue(bridge),
            voiceAsrProvider.overrideWith(
              (Ref ref) => VoiceAsrNotifier(
                const VoiceAsrState(
                  loaded: true,
                  config: VoiceAsrConfig(enabled: true),
                ),
                rpc: TestPortableRpcClient(),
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
            home: Scaffold(
              body: VoiceRecordButton(
                compactMobile: true,
                onInsertTranscript: (_) {},
                onNotice: notices.add,
              ),
            ),
          ),
        ),
      );

      // Case 1: Stop after pure silence -> '未检测到有效语音，已取消'
      await tester.tap(find.byKey(const Key('composer_voice_record_btn')));
      await tester.pump();
      await tester.pump(const Duration(milliseconds: 50));
      expect(bridge.ops, contains('start#1'));
      bridge.pushPcm(120, rms: 0.0002);
      await tester.pump();
      await tester.tap(find.byKey(const Key('composer_voice_record_btn')));
      await tester.pump();
      await tester.pump(const Duration(milliseconds: 300));
      await tester.pump();
      expect(
        bridge.ops,
        equals(<String>['listen#1', 'start#1', 'stop#1', 'cancel_begin#1', 'cancel_done#1']),
      );
      expect(notices, equals(<String>['未检测到有效语音，已取消']));

      // Case 2: Stop after 40ms speech (< 100ms manual floor) -> '说话时间过短，已自动取消'
      await tester.tap(find.byKey(const Key('composer_voice_record_btn')));
      await tester.pump();
      await tester.pump(const Duration(milliseconds: 50));
      bridge.pushPcm(40, rms: 0.08);
      await tester.pump();
      await tester.tap(find.byKey(const Key('composer_voice_record_btn')));
      await tester.pump();
      await tester.pump(const Duration(milliseconds: 300));
      await tester.pump();
      expect(
        notices,
        equals(<String>['未检测到有效语音，已取消', '说话时间过短，已自动取消']),
      );
    });
  });
}
