import 'dart:async';
import 'dart:convert';

import 'package:flutter/foundation.dart'
    show TargetPlatform, debugDefaultTargetPlatformOverride;
// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/layouts/phone/phone_voice_command_sheet.dart';
import 'package:botflow_portable/plat/audio_record_channel.dart';
import 'package:botflow_portable/plat/secure_storage_channel.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/widgets/asr_settings_card.dart';
import 'package:botflow_portable/shared/widgets/voice_record_button.dart';

import 'support/test_fixtures.dart';

/// Legacy mock implementing ONLY the untouched 5-method [AudioRecordBridge]
/// contract (MUST compile & run with 0 edits, proving non-breaking `BF-718`).
class _LegacyAudioBridgeMock implements AudioRecordBridge {
  final StreamController<AudioPcmChunk> _ctrl =
      StreamController<AudioPcmChunk>.broadcast();
  int startCount = 0;

  @override
  Future<bool> hasPermission() async => true;

  @override
  Future<bool> requestPermission() async => true;

  @override
  Future<void> start({int sampleRate = AudioRecordChannel.defaultSampleRate}) async {
    startCount += 1;
  }

  @override
  Future<void> stop() async {}

  @override
  Stream<AudioPcmChunk> get pcmStream => _ctrl.stream;

  Future<void> dispose() => _ctrl.close();
}

/// Configurable test bridge implementing BOTH [AudioRecordBridge] and
/// [AudioRecordOsNsConfigurable] to capture `enableOsNoiseSuppression` forwarding.
class _SpyOsNsAudioBridge extends _LegacyAudioBridgeMock
    implements AudioRecordOsNsConfigurable {
  final List<bool> osNsValues = <bool>[];

  @override
  void setOsNoiseSuppression(bool enabled) {
    osNsValues.add(enabled);
  }
}

class _InMemorySecureStorage extends SecureStorageChannel {
  _InMemorySecureStorage() : super(channel: const MethodChannel('bf.test/mem_sec'));

  final Map<String, Uint8List> store = <String, Uint8List>{};
  Completer<Uint8List?>? pendingGet;

  @override
  Future<void> put(String key, Uint8List value) async {
    store[key] = Uint8List.fromList(value);
  }

  @override
  Future<Uint8List?> get(String key) async {
    if (pendingGet != null) {
      return pendingGet!.future;
    }
    final Uint8List? raw = store[key];
    return raw == null ? null : Uint8List.fromList(raw);
  }
}

class _EnabledAsrRpc implements PortableRpcClient {
  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
  }) async {
    if (method == 'voice.asr.config.get') {
      return const <String, Object?>{
        'ok': true,
        'enabled': true,
        'mode': 'local',
        'endpoint_url': 'http://127.0.0.1:8765/v1/audio/transcriptions',
        'model': 'sensevoice-v2',
        'language': 'auto',
      };
    }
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

void main() {
  TestWidgetsFlutterBinding.ensureInitialized();

  group('[BF-718] VoiceOsNsNotifier persistence (bf.prefs.voice_os_ns)', () {
    test('defaults true (BF-728 VPIO parity), persists 0/1 across cold restart, and guards stale load', () async {
      final _InMemorySecureStorage storage = _InMemorySecureStorage();

      final VoiceOsNsNotifier n1 = VoiceOsNsNotifier(storage: storage, autoLoad: false);
      expect(n1.state, isTrue);
      expect(await n1.setEnabled(false), isTrue);
      expect(n1.state, isFalse);
      expect(utf8.decode(storage.store[VoiceOsNsNotifier.storageKey]!), equals('0'));
      n1.dispose();

      // Simulate cold restart hydrating persisted '0' (raw RemoteIO) from storage.
      final VoiceOsNsNotifier n2 = VoiceOsNsNotifier(storage: storage, autoLoad: false);
      expect(await n2.loadFromStorage(), isFalse);
      expect(n2.state, isFalse);
      expect(await n2.setEnabled(true), isTrue);
      expect(utf8.decode(storage.store[VoiceOsNsNotifier.storageKey]!), equals('1'));
      n2.dispose();

      // Stale in-flight storage load MUST NOT overwrite a newer user toggle.
      storage.pendingGet = Completer<Uint8List?>();
      final VoiceOsNsNotifier n3 = VoiceOsNsNotifier(storage: storage, autoLoad: false);
      final Future<bool?> staleLoad = n3.loadFromStorage();
      await n3.setEnabled(true);
      storage.pendingGet!.complete(Uint8List.fromList(utf8.encode('0')));
      await staleLoad;
      expect(n3.state, isTrue);
      n3.dispose();
    });
  });

  group('[BF-718] Non-breaking AudioRecordBridge & MethodChannel enable_os_ns', () {
    test('AudioRecordChannel forwards enable_os_ns=false by default and true when configured; legacy AudioRecordBridge mock works unchanged', () async {
      final List<Map<Object?, Object?>> startArgs = <Map<Object?, Object?>>[];
      const MethodChannel testMethodChannel = MethodChannel('bf.test/audio_record_bf718');
      TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger
          .setMockMethodCallHandler(testMethodChannel, (MethodCall call) async {
        if (call.method == 'hasPermission') return true;
        if (call.method == 'start') {
          startArgs.add(Map<Object?, Object?>.from(call.arguments as Map<Object?, Object?>));
        }
        return null;
      });
      addTearDown(() {
        TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger
            .setMockMethodCallHandler(testMethodChannel, null);
      });

      final AudioRecordChannel channel = AudioRecordChannel(
        methodChannel: testMethodChannel,
        eventChannel: const EventChannel('bf.test/audio_record_bf718/events'),
      );
      await channel.start();
      channel.setOsNoiseSuppression(true);
      await channel.start();
      channel.setOsNoiseSuppression(false);
      await channel.start();

      expect(startArgs, hasLength(3));
      expect(startArgs[0]['enable_os_ns'], isFalse);
      expect(startArgs[1]['enable_os_ns'], isTrue);
      expect(startArgs[2]['enable_os_ns'], isFalse);

      // Legacy mock (implements ONLY AudioRecordBridge) compiles & runs seamlessly.
      final _LegacyAudioBridgeMock legacy = _LegacyAudioBridgeMock();
      addTearDown(legacy.dispose);
      final AudioSegmentRecorder rec = AudioSegmentRecorder(
        bridge: legacy,
        onSegmentReady: (_) {},
      );
      expect(await rec.start(enableOsNoiseSuppression: true), isTrue);
      expect(legacy.startCount, equals(1));
      await rec.stop(emitFinal: false);
    });
  });

  group('[BF-718] iOS-only AsrSettingsCard toggle vs Android hidden', () {
    testWidgets('renders settings_asr_os_ns_toggle strictly on iOS and persists to bf.prefs.voice_os_ns',
        (WidgetTester tester) async {
      debugDefaultTargetPlatformOverride = TargetPlatform.iOS;
      addTearDown(() => debugDefaultTargetPlatformOverride = null);

      final _InMemorySecureStorage storage = _InMemorySecureStorage();
      final ProviderContainer container = ProviderContainer(
        overrides: buildTestFixtureOverrides(
          rpcClient: _EnabledAsrRpc(),
          extra: <Override>[
            secureStorageChannelProvider.overrideWithValue(storage),
            voiceOsNsProvider.overrideWith(
              (Ref ref) => VoiceOsNsNotifier(storage: storage, autoLoad: false),
            ),
          ],
        ),
      );
      addTearDown(container.dispose);

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: const MaterialApp(
            home: Scaffold(body: SingleChildScrollView(child: AsrSettingsCard())),
          ),
        ),
      );
      await tester.pumpAndSettle();

      final Finder toggle = find.byKey(const Key('settings_asr_os_ns_toggle'));
      expect(toggle, findsOneWidget);
      expect(find.text('系统降噪（嘈杂环境）'), findsOneWidget);
      expect(tester.widget<Switch>(toggle).value, isTrue);

      await tester.ensureVisible(toggle);
      await tester.tap(toggle);
      await tester.pumpAndSettle();

      expect(container.read(voiceOsNsProvider), isFalse);
      expect(utf8.decode(storage.store[VoiceOsNsNotifier.storageKey]!), equals('0'));
    });

    testWidgets('hides settings_asr_os_ns_toggle completely on Android (0 no-op controls)',
        (WidgetTester tester) async {
      debugDefaultTargetPlatformOverride = TargetPlatform.android;
      addTearDown(() => debugDefaultTargetPlatformOverride = null);

      final _InMemorySecureStorage storage = _InMemorySecureStorage();
      final ProviderContainer container = ProviderContainer(
        overrides: buildTestFixtureOverrides(
          rpcClient: _EnabledAsrRpc(),
          extra: <Override>[
            secureStorageChannelProvider.overrideWithValue(storage),
            voiceOsNsProvider.overrideWith(
              (Ref ref) => VoiceOsNsNotifier(storage: storage, autoLoad: false),
            ),
          ],
        ),
      );
      addTearDown(container.dispose);

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: const MaterialApp(
            home: Scaffold(body: SingleChildScrollView(child: AsrSettingsCard())),
          ),
        ),
      );
      await tester.pumpAndSettle();

      expect(find.byKey(const Key('settings_asr_os_ns_toggle')), findsNothing);
      expect(find.text('系统降噪（嘈杂环境）'), findsNothing);
    });
  });

  group('[BF-718] Both recording entrypoints forward enable_os_ns on iOS only', () {
    testWidgets('VoiceRecordButton forwards iOS pref (false -> true) and forces false on Android',
        (WidgetTester tester) async {
      final _SpyOsNsAudioBridge spy = _SpyOsNsAudioBridge();
      addTearDown(spy.dispose);
      final _InMemorySecureStorage storage = _InMemorySecureStorage();

      ProviderContainer makeContainer(bool initialPref) => ProviderContainer(
            overrides: buildTestFixtureOverrides(
              rpcClient: _EnabledAsrRpc(),
              extra: <Override>[
                audioRecordChannelProvider.overrideWithValue(spy),
                secureStorageChannelProvider.overrideWithValue(storage),
                voiceOsNsProvider.overrideWith(
                  (Ref ref) => VoiceOsNsNotifier(
                    storage: storage,
                    preloadedEnabled: initialPref,
                    autoLoad: false,
                  ),
                ),
                voiceAsrProvider.overrideWith(
                  (Ref ref) => VoiceAsrNotifier(
                    const VoiceAsrState(
                      loaded: true,
                      config: VoiceAsrConfig(enabled: true),
                    ),
                    rpc: _EnabledAsrRpc(),
                  ),
                ),
              ],
            ),
          );

      // iOS default false -> enable_os_ns=false
      debugDefaultTargetPlatformOverride = TargetPlatform.iOS;
      addTearDown(() => debugDefaultTargetPlatformOverride = null);
      final ProviderContainer c1 = makeContainer(false);
      addTearDown(c1.dispose);
      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: c1,
          child: MaterialApp(
            home: Scaffold(body: VoiceRecordButton(onInsertTranscript: (_) {})),
          ),
        ),
      );
      await tester.tap(find.byKey(const Key('composer_voice_record_btn')));
      await tester.pump();
      expect(spy.osNsValues, equals(<bool>[false]));
      await tester.tap(find.byKey(const Key('composer_voice_record_btn')));
      await tester.pump();

      // iOS toggled true -> enable_os_ns=true
      await c1.read(voiceOsNsProvider.notifier).setEnabled(true);
      await tester.tap(find.byKey(const Key('composer_voice_record_btn')));
      await tester.pump();
      expect(spy.osNsValues, equals(<bool>[false, true]));
      await tester.tap(find.byKey(const Key('composer_voice_record_btn')));
      await tester.pump();

      // Android with pref=true -> MUST still forward false
      debugDefaultTargetPlatformOverride = TargetPlatform.android;
      await tester.tap(find.byKey(const Key('composer_voice_record_btn')));
      await tester.pump();
      expect(spy.osNsValues, equals(<bool>[false, true, false]));
      await tester.tap(find.byKey(const Key('composer_voice_record_btn')));
      await tester.pump();
    });

    testWidgets('PhoneVoiceCommandSheet forwards enable_os_ns on iOS and false on Android',
        (WidgetTester tester) async {
      final _SpyOsNsAudioBridge spy = _SpyOsNsAudioBridge();
      addTearDown(spy.dispose);
      final _InMemorySecureStorage storage = _InMemorySecureStorage();

      final ProviderContainer container = ProviderContainer(
        overrides: buildTestFixtureOverrides(
          rpcClient: _EnabledAsrRpc(),
          extra: <Override>[
            audioRecordChannelProvider.overrideWithValue(spy),
            secureStorageChannelProvider.overrideWithValue(storage),
            voiceOsNsProvider.overrideWith(
              (Ref ref) => VoiceOsNsNotifier(
                storage: storage,
                preloadedEnabled: true,
                autoLoad: false,
              ),
            ),
            voiceAsrProvider.overrideWith(
              (Ref ref) => VoiceAsrNotifier(
                const VoiceAsrState(
                  loaded: true,
                  config: VoiceAsrConfig(enabled: true),
                ),
                rpc: _EnabledAsrRpc(),
              ),
            ),
          ],
        ),
      );
      addTearDown(container.dispose);

      debugDefaultTargetPlatformOverride = TargetPlatform.iOS;
      addTearDown(() => debugDefaultTargetPlatformOverride = null);
      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: MaterialApp(
            home: Scaffold(
              body: PhoneVoiceCommandSheet(
                onSendToManager: (BotItem _, String __) async {},
                onOpenAsrSettings: () {},
              ),
            ),
          ),
        ),
      );
      await tester.pump();
      await tester.tap(find.byKey(const Key('voice_cmd_record_btn')));
      await tester.pump();
      expect(spy.osNsValues, equals(<bool>[true]));
      await tester.tap(find.byKey(const Key('voice_cmd_record_btn')));
      await tester.pump();

      debugDefaultTargetPlatformOverride = TargetPlatform.android;
      await tester.tap(find.byKey(const Key('voice_cmd_record_btn')));
      await tester.pump();
      expect(spy.osNsValues, equals(<bool>[true, false]));
      await tester.tap(find.byKey(const Key('voice_cmd_record_btn')));
      await tester.pump();
    });
  });

  group('[BF-718] QA P1.1 cold-launch ensureLoaded (real provider + widgets)', () {
    test('ensureLoaded awaits cold storage once and preserves in-flight user setEnabled', () async {
      // 1) Delayed cold load resolves '1' -> ensureLoaded returns true.
      final _InMemorySecureStorage storage1 = _InMemorySecureStorage();
      final Completer<Uint8List?> pending1 = Completer<Uint8List?>();
      storage1.pendingGet = pending1;
      final VoiceOsNsNotifier n1 = VoiceOsNsNotifier(storage: storage1);
      final Future<bool> ensured1 = n1.ensureLoaded();
      pending1.complete(Uint8List.fromList(utf8.encode('1')));
      expect(await ensured1, isTrue);
      expect(n1.state, isTrue);
      n1.dispose();

      // 2) User toggles setEnabled(false) while initial storage read ('1') is pending:
      // ensureLoaded MUST return false immediately (no wait) and late '1' MUST NOT overwrite.
      final _InMemorySecureStorage storage2 = _InMemorySecureStorage();
      final Completer<Uint8List?> pending2 = Completer<Uint8List?>();
      storage2.pendingGet = pending2;
      final VoiceOsNsNotifier n2 = VoiceOsNsNotifier(storage: storage2);
      await n2.setEnabled(false);
      expect(await n2.ensureLoaded(), isFalse);
      pending2.complete(Uint8List.fromList(utf8.encode('1')));
      await Future<void>.delayed(Duration.zero);
      expect(n2.state, isFalse);
      n2.dispose();

      // 3) User toggles setEnabled(true) while initial storage read ('0') is pending:
      // ensureLoaded MUST return true immediately and late '0' MUST NOT overwrite.
      final _InMemorySecureStorage storage3 = _InMemorySecureStorage();
      final Completer<Uint8List?> pending3 = Completer<Uint8List?>();
      storage3.pendingGet = pending3;
      final VoiceOsNsNotifier n3 = VoiceOsNsNotifier(storage: storage3);
      await n3.setEnabled(true);
      expect(await n3.ensureLoaded(), isTrue);
      pending3.complete(Uint8List.fromList(utf8.encode('0')));
      await Future<void>.delayed(Duration.zero);
      expect(n3.state, isTrue);
      n3.dispose();
    });

    ProviderContainer makeColdLaunchContainer({
      required _SpyOsNsAudioBridge spy,
      required _InMemorySecureStorage storage,
    }) {
      // Real voiceOsNsProvider (NO voiceOsNsProvider override, NO preloadedEnabled,
      // NO Settings visit) — matches cold app restart directly into recording.
      return ProviderContainer(
        overrides: buildTestFixtureOverrides(
          rpcClient: _EnabledAsrRpc(),
          extra: <Override>[
            audioRecordChannelProvider.overrideWithValue(spy),
            secureStorageChannelProvider.overrideWithValue(storage),
            voiceAsrProvider.overrideWith(
              (Ref ref) => VoiceAsrNotifier(
                const VoiceAsrState(
                  loaded: true,
                  config: VoiceAsrConfig(enabled: true),
                ),
                rpc: _EnabledAsrRpc(),
              ),
            ),
          ],
        ),
      );
    }

    testWidgets(
      'VoiceRecordButton cold-launch 1st tap awaits real storage (1->true, absent/0->false, Android->false)',
      (WidgetTester tester) async {
        addTearDown(() => debugDefaultTargetPlatformOverride = null);

        // Case A: iOS cold launch with persisted '1' (delayed async storage read) -> 1st tap MUST forward true!
        debugDefaultTargetPlatformOverride = TargetPlatform.iOS;
        final _SpyOsNsAudioBridge spyOn = _SpyOsNsAudioBridge();
        addTearDown(spyOn.dispose);
        final _InMemorySecureStorage storageOn = _InMemorySecureStorage();
        final Completer<Uint8List?> pendingOn = Completer<Uint8List?>();
        storageOn.pendingGet = pendingOn;
        final ProviderContainer cOn =
            makeColdLaunchContainer(spy: spyOn, storage: storageOn);
        addTearDown(cOn.dispose);

        await tester.pumpWidget(
          UncontrolledProviderScope(
            key: const ValueKey<String>('cold_btn_on'),
            container: cOn,
            child: MaterialApp(
              home: Scaffold(body: VoiceRecordButton(onInsertTranscript: (_) {})),
            ),
          ),
        );
        await tester.tap(find.byKey(const Key('composer_voice_record_btn')));
        await tester.pump();
        // Storage read is still pending -> recorder MUST NOT start prematurely with false.
        expect(spyOn.osNsValues, isEmpty);
        pendingOn.complete(Uint8List.fromList(utf8.encode('1')));
        await tester.pump();
        expect(spyOn.osNsValues, equals(<bool>[true]));
        await tester.tap(find.byKey(const Key('composer_voice_record_btn')));
        await tester.pump();

        // Case B: iOS cold launch with absent key (BF-728 default true) -> 1st tap forwards true.
        final _SpyOsNsAudioBridge spyDefault = _SpyOsNsAudioBridge();
        addTearDown(spyDefault.dispose);
        final _InMemorySecureStorage storageDefault = _InMemorySecureStorage();
        final ProviderContainer cDefault =
            makeColdLaunchContainer(spy: spyDefault, storage: storageDefault);
        addTearDown(cDefault.dispose);
        await tester.pumpWidget(
          UncontrolledProviderScope(
            key: const ValueKey<String>('cold_btn_default'),
            container: cDefault,
            child: MaterialApp(
              home: Scaffold(body: VoiceRecordButton(onInsertTranscript: (_) {})),
            ),
          ),
        );
        await tester.tap(find.byKey(const Key('composer_voice_record_btn')));
        await tester.pump();
        expect(spyDefault.osNsValues, equals(<bool>[true]));
        await tester.tap(find.byKey(const Key('composer_voice_record_btn')));
        await tester.pump();

        // Case C: iOS cold launch with persisted '0' -> 1st tap forwards false.
        final _SpyOsNsAudioBridge spyOff = _SpyOsNsAudioBridge();
        addTearDown(spyOff.dispose);
        final _InMemorySecureStorage storageOff = _InMemorySecureStorage();
        storageOff.store[VoiceOsNsNotifier.storageKey] =
            Uint8List.fromList(utf8.encode('0'));
        final ProviderContainer cOff =
            makeColdLaunchContainer(spy: spyOff, storage: storageOff);
        addTearDown(cOff.dispose);
        await tester.pumpWidget(
          UncontrolledProviderScope(
            key: const ValueKey<String>('cold_btn_off'),
            container: cOff,
            child: MaterialApp(
              home: Scaffold(body: VoiceRecordButton(onInsertTranscript: (_) {})),
            ),
          ),
        );
        await tester.tap(find.byKey(const Key('composer_voice_record_btn')));
        await tester.pump();
        expect(spyOff.osNsValues, equals(<bool>[false]));
        await tester.tap(find.byKey(const Key('composer_voice_record_btn')));
        await tester.pump();

        // Case D: Android cold launch with persisted '1' -> 1st tap MUST forward false.
        debugDefaultTargetPlatformOverride = TargetPlatform.android;
        final _SpyOsNsAudioBridge spyAndroid = _SpyOsNsAudioBridge();
        addTearDown(spyAndroid.dispose);
        final _InMemorySecureStorage storageAndroid = _InMemorySecureStorage();
        storageAndroid.store[VoiceOsNsNotifier.storageKey] =
            Uint8List.fromList(utf8.encode('1'));
        final ProviderContainer cAndroid =
            makeColdLaunchContainer(spy: spyAndroid, storage: storageAndroid);
        addTearDown(cAndroid.dispose);
        await tester.pumpWidget(
          UncontrolledProviderScope(
            key: const ValueKey<String>('cold_btn_android'),
            container: cAndroid,
            child: MaterialApp(
              home: Scaffold(body: VoiceRecordButton(onInsertTranscript: (_) {})),
            ),
          ),
        );
        await tester.tap(find.byKey(const Key('composer_voice_record_btn')));
        await tester.pump();
        expect(spyAndroid.osNsValues, equals(<bool>[false]));
        await tester.tap(find.byKey(const Key('composer_voice_record_btn')));
        await tester.pump();
      },
    );

    testWidgets(
      'PhoneVoiceCommandSheet cold-launch 1st tap awaits real storage (1->true, absent/0->false, Android->false)',
      (WidgetTester tester) async {
        addTearDown(() => debugDefaultTargetPlatformOverride = null);

        // Case A: iOS cold launch with persisted '1' (delayed async storage read) -> 1st tap MUST forward true!
        debugDefaultTargetPlatformOverride = TargetPlatform.iOS;
        final _SpyOsNsAudioBridge spyOn = _SpyOsNsAudioBridge();
        addTearDown(spyOn.dispose);
        final _InMemorySecureStorage storageOn = _InMemorySecureStorage();
        final Completer<Uint8List?> pendingOn = Completer<Uint8List?>();
        storageOn.pendingGet = pendingOn;
        final ProviderContainer cOn =
            makeColdLaunchContainer(spy: spyOn, storage: storageOn);
        addTearDown(cOn.dispose);

        await tester.pumpWidget(
          UncontrolledProviderScope(
            key: const ValueKey<String>('cold_sheet_on'),
            container: cOn,
            child: MaterialApp(
              home: Scaffold(
                body: PhoneVoiceCommandSheet(
                  onSendToManager: (BotItem _, String __) async {},
                  onOpenAsrSettings: () {},
                ),
              ),
            ),
          ),
        );
        await tester.pump();
        await tester.tap(find.byKey(const Key('voice_cmd_record_btn')));
        await tester.pump();
        expect(spyOn.osNsValues, isEmpty);
        pendingOn.complete(Uint8List.fromList(utf8.encode('1')));
        await tester.pump();
        expect(spyOn.osNsValues, equals(<bool>[true]));
        await tester.tap(find.byKey(const Key('voice_cmd_record_btn')));
        await tester.pump();

        // Case B: iOS cold launch with absent key (BF-728 default true) -> 1st tap forwards true.
        final _SpyOsNsAudioBridge spyDefault = _SpyOsNsAudioBridge();
        addTearDown(spyDefault.dispose);
        final _InMemorySecureStorage storageDefault = _InMemorySecureStorage();
        final ProviderContainer cDefault =
            makeColdLaunchContainer(spy: spyDefault, storage: storageDefault);
        addTearDown(cDefault.dispose);
        await tester.pumpWidget(
          UncontrolledProviderScope(
            key: const ValueKey<String>('cold_sheet_default'),
            container: cDefault,
            child: MaterialApp(
              home: Scaffold(
                body: PhoneVoiceCommandSheet(
                  onSendToManager: (BotItem _, String __) async {},
                  onOpenAsrSettings: () {},
                ),
              ),
            ),
          ),
        );
        await tester.pump();
        await tester.tap(find.byKey(const Key('voice_cmd_record_btn')));
        await tester.pump();
        expect(spyDefault.osNsValues, equals(<bool>[true]));
        await tester.tap(find.byKey(const Key('voice_cmd_record_btn')));
        await tester.pump();

        // Case C: iOS cold launch with persisted '0' -> 1st tap forwards false.
        final _SpyOsNsAudioBridge spyOff = _SpyOsNsAudioBridge();
        addTearDown(spyOff.dispose);
        final _InMemorySecureStorage storageOff = _InMemorySecureStorage();
        storageOff.store[VoiceOsNsNotifier.storageKey] =
            Uint8List.fromList(utf8.encode('0'));
        final ProviderContainer cOff =
            makeColdLaunchContainer(spy: spyOff, storage: storageOff);
        addTearDown(cOff.dispose);
        await tester.pumpWidget(
          UncontrolledProviderScope(
            key: const ValueKey<String>('cold_sheet_off'),
            container: cOff,
            child: MaterialApp(
              home: Scaffold(
                body: PhoneVoiceCommandSheet(
                  onSendToManager: (BotItem _, String __) async {},
                  onOpenAsrSettings: () {},
                ),
              ),
            ),
          ),
        );
        await tester.pump();
        await tester.tap(find.byKey(const Key('voice_cmd_record_btn')));
        await tester.pump();
        expect(spyOff.osNsValues, equals(<bool>[false]));
        await tester.tap(find.byKey(const Key('voice_cmd_record_btn')));
        await tester.pump();

        // Case D: Android cold launch with persisted '1' -> 1st tap MUST forward false.
        debugDefaultTargetPlatformOverride = TargetPlatform.android;
        final _SpyOsNsAudioBridge spyAndroid = _SpyOsNsAudioBridge();
        addTearDown(spyAndroid.dispose);
        final _InMemorySecureStorage storageAndroid = _InMemorySecureStorage();
        storageAndroid.store[VoiceOsNsNotifier.storageKey] =
            Uint8List.fromList(utf8.encode('1'));
        final ProviderContainer cAndroid =
            makeColdLaunchContainer(spy: spyAndroid, storage: storageAndroid);
        addTearDown(cAndroid.dispose);
        await tester.pumpWidget(
          UncontrolledProviderScope(
            key: const ValueKey<String>('cold_sheet_android'),
            container: cAndroid,
            child: MaterialApp(
              home: Scaffold(
                body: PhoneVoiceCommandSheet(
                  onSendToManager: (BotItem _, String __) async {},
                  onOpenAsrSettings: () {},
                ),
              ),
            ),
          ),
        );
        await tester.pump();
        await tester.tap(find.byKey(const Key('voice_cmd_record_btn')));
        await tester.pump();
        expect(spyAndroid.osNsValues, equals(<bool>[false]));
        await tester.tap(find.byKey(const Key('voice_cmd_record_btn')));
        await tester.pump();
      },
    );
  });
}
