import 'dart:async';

import 'package:flutter/services.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../shared/diag/client_diag_ring.dart';
import 'voice_vad_detector.dart';

export 'voice_vad_detector.dart';

/// Raw PCM audio frame pushed from native `AudioRecord` (Android) / CoreAudio VPIO (iOS).
class AudioPcmChunk {
  const AudioPcmChunk({
    required this.bytes,
    required this.rms,
    this.sampleRate = AudioRecordChannel.defaultSampleRate,
    this.durationMs,
  });

  final Uint8List bytes;
  final double rms;
  final int sampleRate;
  final int? durationMs;

  int get effectiveDurationMs {
    if (durationMs != null && durationMs! > 0) return durationMs!;
    final int bytesPerSec = (sampleRate > 0 ? sampleRate : 16000) * 2;
    return bytes.isEmpty ? 0 : ((bytes.length * 1000) ~/ bytesPerSec);
  }
}

/// Native audio capture bridge interface (zero third-party/closed-source SDKs).
abstract class AudioRecordBridge {
  Future<bool> hasPermission();
  Future<bool> requestPermission();
  Future<void> start({int sampleRate = AudioRecordChannel.defaultSampleRate});
  Future<void> stop();
  Stream<AudioPcmChunk> get pcmStream;
}

/// Opt-in OS noise-suppression configuration implemented by concrete
/// [AudioRecordChannel] so existing `implements AudioRecordBridge` test mocks
/// remain 100% source-compatible (`BF-718`).
abstract class AudioRecordOsNsConfigurable {
  void setOsNoiseSuppression(bool enabled);
}

/// Unified native Platform Channel wrapper for `botflow.native/audio_record`.
class AudioRecordChannel
    implements AudioRecordBridge, AudioRecordOsNsConfigurable {
  AudioRecordChannel({
    MethodChannel? methodChannel,
    EventChannel? eventChannel,
  })  : _methodChannel = methodChannel ?? const MethodChannel(channelName),
        _eventChannel = eventChannel ?? const EventChannel(eventsChannelName);

  static const String channelName = 'botflow.native/audio_record';
  static const String eventsChannelName = 'botflow.native/audio_record/events';

  static const int defaultSampleRate = VoiceVadDetector.defaultSampleRate;
  static const int bytesPerSample = VoiceVadDetector.bytesPerSample;
  static const int bytesPerSecond = VoiceVadDetector.bytesPerSecond;
  static const int maxSegmentDurationMs = VoiceVadDetector.maxSegmentDurationMs;
  static const int maxSegmentBytes = VoiceVadDetector.defaultMaxSegmentBytes;
  static const int idleSilenceStopMs = VoiceVadDetector.defaultIdleSilenceStopMs;
  static const int maxSessionDurationMs = VoiceVadDetector.defaultMaxSessionDurationMs;
  static const int prerollDurationMs = VoiceVadDetector.defaultPrerollDurationMs;
  static const int pauseTailDurationMs = VoiceVadDetector.pauseTailDurationMs;
  static const int maxCutOverlapDurationMs = VoiceVadDetector.maxCutOverlapDurationMs;
  static const int subFrameDurationMs = VoiceVadDetector.subFrameDurationMs;
  static const int yiweiLevelThreshold = VoiceVadDetector.yiweiLevelThreshold;
  static const int segLongMs = VoiceVadDetector.segLongMs;
  static const int pauseShortMs = VoiceVadDetector.pauseShortMs;
  static const int pauseLongMs = VoiceVadDetector.pauseLongMs;
  static const int silenceCommitMs = VoiceVadDetector.defaultSilenceCommitMs;
  static const int minVoicedDurationMs = VoiceVadDetector.defaultMinVoicedDurationMs;
  static const int finalMinVoicedDurationMs = VoiceVadDetector.defaultFinalMinVoicedDurationMs;

  /// Resolves two-tier silence commit threshold from active spoken duration (`Yiwei_C` 1:1).
  static int resolveSilenceCommitMs(int spokenMs) =>
      VoiceVadDetector.resolveSilenceCommitMs(spokenMs);

  final MethodChannel _methodChannel;
  final EventChannel _eventChannel;
  Stream<AudioPcmChunk>? _cachedStream;
  bool _enableOsNoiseSuppression = false;

  @override
  void setOsNoiseSuppression(bool enabled) {
    _enableOsNoiseSuppression = enabled;
  }

  @override
  Future<bool> hasPermission() async {
    try {
      return await _methodChannel.invokeMethod<bool>('hasPermission') == true;
    } on PlatformException {
      return false;
    } on MissingPluginException {
      return false;
    }
  }

  @override
  Future<bool> requestPermission() async {
    try {
      return await _methodChannel.invokeMethod<bool>('requestPermission') == true;
    } on PlatformException catch (e) {
      throw AudioRecordException(
        code: e.code,
        message: e.message?.trim().isNotEmpty == true
            ? e.message!.trim()
            : '未授予麦克风权限，请在系统设置中开启 BotFlow 麦克风访问',
      );
    } on MissingPluginException {
      throw const AudioRecordException(
        code: 'ERR_UNSUPPORTED',
        message: '当前平台暂不支持原生麦克风录音',
      );
    }
  }

  @override
  Future<void> start({int sampleRate = defaultSampleRate}) async {
    try {
      await _methodChannel.invokeMethod<void>(
        'start',
        <String, Object?>{
          'sample_rate': sampleRate > 0 ? sampleRate : defaultSampleRate,
          'channels': 1,
          'format': 'pcm16le',
          'enable_os_ns': _enableOsNoiseSuppression,
        },
      );
    } on PlatformException catch (e) {
      throw AudioRecordException(
        code: e.code,
        message: mapNativeError(e.code, e.message),
      );
    } on MissingPluginException {
      throw const AudioRecordException(
        code: 'ERR_UNSUPPORTED',
        message: '当前平台暂不支持原生麦克风录音',
      );
    }
  }

  @override
  Future<void> stop() async {
    try {
      await _methodChannel.invokeMethod<void>('stop');
    } on PlatformException {
      // Idempotent teardown.
    } on MissingPluginException {
      // Idempotent teardown.
    }
  }

  /// Fire-and-forget forensic telemetry forwarded to native `BfVoiceDiag` (`BF-736`).
  void diagLog(String message) {
    if (message.isEmpty) return;
    unawaited(
      _methodChannel
          .invokeMethod<void>('diagLog', message)
          .onError<MissingPluginException>((_, __) {})
          .onError<PlatformException>((_, __) {}),
    );
  }

  @override
  Stream<AudioPcmChunk> get pcmStream {
    _cachedStream ??= _eventChannel
        .receiveBroadcastStream()
        .map<AudioPcmChunk?>(_parseEvent)
        .where((AudioPcmChunk? c) => c != null)
        .cast<AudioPcmChunk>();
    return _cachedStream!;
  }

  static AudioPcmChunk? _parseEvent(dynamic raw) {
    if (raw is! Map<Object?, Object?>) return null;
    final String type = (raw['type'] ?? 'pcm').toString().trim().toLowerCase();
    if (type == 'error') {
      final String code = (raw['code'] ?? 'ERR_RECORD').toString();
      final String msg = (raw['message'] ?? '').toString();
      clientDiagRing.record(
        DiagMod.cliAsr,
        3,
        'MIC_FAIL',
        fields: <String, Object?>{'err_name': code},
      );
      throw AudioRecordException(code: code, message: mapNativeError(code, msg));
    }
    final Object? rawBytes = raw['bytes'];
    final Uint8List bytes = rawBytes is Uint8List
        ? rawBytes
        : (rawBytes is List<int> ? Uint8List.fromList(rawBytes) : Uint8List(0));
    final int sr = (raw['sample_rate'] as num?)?.toInt() ?? defaultSampleRate;
    final double rawRms = (raw['rms'] as num?)?.toDouble() ?? -1.0;
    final double rms = rawRms >= 0.0 ? rawRms.clamp(0.0, 1.0) : computePcm16Rms(bytes);
    return AudioPcmChunk(bytes: bytes, rms: rms, sampleRate: sr);
  }

  /// Computes normalized RMS `[0.0, 1.0]` from signed 16-bit LE PCM bytes.
  static double computePcm16Rms(Uint8List pcmBytes) =>
      VoiceVadDetector.computePcm16Rms(pcmBytes);

  /// Calibrates raw normalized PCM RMS (`[0.0, 1.0]`) onto `Yiwei_C`'s perceptual
  /// logarithmic curve (`calcYiweiAudioLevel(rms) / 100.0`, `BF-679` P1-1).
  static double calibrateMeterLevel(double rms) =>
      VoiceVadDetector.calcYiweiAudioLevel(rms) / 100.0;

  /// Computes peak absolute amplitude `[0, 32768]` from signed 16-bit LE PCM bytes.
  static int computePcm16Peak(Uint8List pcmBytes) =>
      VoiceVadDetector.computePcm16Peak(pcmBytes);

  static String mapNativeError(String code, String? rawMessage) {
    final String c = code.trim().toUpperCase();
    if (c.contains('PERM') || c.contains('DENIED') || c.contains('NOT_ALLOWED')) {
      return '未授予麦克风权限，请在系统设置中开启 BotFlow 麦克风访问';
    }
    if (c.contains('NO_DEVICE') || c.contains('UNAVAILABLE')) {
      return '未检测到可用麦克风设备';
    }
    if (rawMessage != null && rawMessage.trim().isNotEmpty) {
      return rawMessage.trim();
    }
    return '麦克风启动失败，请重试';
  }
}

class AudioRecordException implements Exception {
  const AudioRecordException({required this.code, required this.message});

  final String code;
  final String message;

  @override
  String toString() => message;
}

/// Platform-channel & timer lifecycle orchestrator driving [AudioRecordBridge]
/// with [VoiceVadDetector] (`BF-500` / `BF-679`). Zero idle timers when not recording.
class AudioSegmentRecorder {
  AudioSegmentRecorder({
    required this.bridge,
    required this.onSegmentReady,
    this.onEmptyAudio,
    this.onLevelChanged,
    this.onElapsedChanged,
    this.onAutoStopped,
    this.onError,
    this.maxSegmentBytes = AudioRecordChannel.maxSegmentBytes,
    this.maxSessionDurationMs = AudioRecordChannel.maxSessionDurationMs,
    this.idleSilenceStopMs = AudioRecordChannel.idleSilenceStopMs,
    this.silenceCommitMs,
    this.minVoicedDurationMs = AudioRecordChannel.minVoicedDurationMs,
    this.finalMinVoicedDurationMs = AudioRecordChannel.finalMinVoicedDurationMs,
    this.prerollDurationMs = AudioRecordChannel.prerollDurationMs,
    this.stopDrainDelay = Duration.zero,
  }) : _vad = VoiceVadDetector(
          onSegmentReady: onSegmentReady,
          maxSegmentBytes: maxSegmentBytes,
          maxSessionDurationMs: maxSessionDurationMs,
          idleSilenceStopMs: idleSilenceStopMs,
          silenceCommitMs: silenceCommitMs,
          minVoicedDurationMs: minVoicedDurationMs,
          finalMinVoicedDurationMs: finalMinVoicedDurationMs,
          prerollDurationMs: prerollDurationMs,
        );

  final AudioRecordBridge bridge;
  final void Function(RecordedAudioSegment segment) onSegmentReady;
  final ValueChanged<String>? onEmptyAudio;
  final ValueChanged<double>? onLevelChanged;
  final ValueChanged<int>? onElapsedChanged;
  final ValueChanged<String>? onAutoStopped;
  final ValueChanged<String>? onError;

  final int maxSegmentBytes;
  final int maxSessionDurationMs;
  final int idleSilenceStopMs;
  final int? silenceCommitMs;
  final int minVoicedDurationMs;
  final int finalMinVoicedDurationMs;
  final int prerollDurationMs;
  final Duration stopDrainDelay;

  final VoiceVadDetector _vad;
  StreamSubscription<AudioPcmChunk>? _sub;
  Timer? _elapsedTicker;
  Timer? _sessionLimitTimer;

  static final Set<AudioSegmentRecorder> _activeRecorders =
      <AudioSegmentRecorder>{};
  static final Expando<Object> _bridgeActiveOwner =
      Expando<Object>('bf_audio_bridge_owner');
  static final Expando<Future<void>> _bridgeLifecycleTail =
      Expando<Future<void>>('bf_audio_bridge_tail');

  static Future<T> _runSerializedOnBridge<T>(
    AudioRecordBridge b,
    Future<T> Function() fn,
  ) {
    final Future<void> prev = _bridgeLifecycleTail[b] ?? Future<void>.value();
    final Completer<T> done = Completer<T>();
    final Future<void> next = prev.catchError((Object _) {}).then((_) async {
      try {
        done.complete(await fn());
      } on Object catch (e, st) {
        done.completeError(e, st);
      }
    });
    _bridgeLifecycleTail[b] = next;
    return done.future;
  }

  /// Stops all active [AudioSegmentRecorder] instances immediately without
  /// emitting partial ASR segments (screen-off / background emergency guard).
  static Future<void> stopAllActive() async {
    final List<AudioSegmentRecorder> active =
        List<AudioSegmentRecorder>.of(_activeRecorders);
    _activeRecorders.clear();
    await Future.wait<void>(
      active.map((AudioSegmentRecorder r) => r.stop(emitFinal: false)),
    );
  }

  final Object _ownerToken = Object();
  bool _recording = false;
  bool _startInFlight = false;
  bool _stopping = false;
  bool _aborted = false;
  int _startGen = 0;
  int _startedAtMs = 0;
  int _diagChunkCount = 0;
  int _diagMaxLevel = 0;

  void _diag(String msg) {
    final AudioRecordBridge b = bridge;
    if (b is AudioRecordChannel) {
      b.diagLog(msg);
    }
  }

  bool get _ownsBridge => identical(_bridgeActiveOwner[bridge], _ownerToken);

  bool get isRecording => _recording;
  bool get hasSpoken => _vad.hasSpoken;
  bool get utterSpoken => _vad.utterSpoken;
  int get voicedMs => _vad.voicedMs;
  int get idleSilenceMs => _vad.idleSilenceMs;
  int get emittedSegmentCount => _vad.emittedSegmentCount;
  int get bufferedBytes => _vad.bufferedBytes;
  int get prerollBytes => _vad.prerollBytes;

  Future<bool> start({bool enableOsNoiseSuppression = false}) async {
    if (_recording || _startInFlight) return true;
    final int myGen = ++_startGen;
    _aborted = false;
    _startInFlight = true;
    try {
      final bool allowed =
          await bridge.hasPermission() || await bridge.requestPermission();
      if (_aborted || myGen != _startGen) {
        return false;
      }
      if (!allowed) {
        _diag('rec.start osNs=${enableOsNoiseSuppression ? 1 : 0} allowed=0 started=0 err=MIC_DENIED');
        clientDiagRing.record(DiagMod.cliAsr, 3, 'MIC_FAIL', fields: <String, Object?>{'err_name': 'MIC_DENIED'});
        onError?.call('未授予麦克风权限，请在系统设置中开启 BotFlow 麦克风访问');
        return false;
      }
      final bool started = await _runSerializedOnBridge<bool>(bridge, () async {
        if (_aborted || myGen != _startGen) {
          return false;
        }
        _bridgeActiveOwner[bridge] = _ownerToken;
        _vad.reset();
        _diagChunkCount = 0;
        _diagMaxLevel = 0;
        _startedAtMs = DateTime.now().millisecondsSinceEpoch;
        _sub = bridge.pcmStream.listen(
          _handleChunk,
          onError: (Object err) {
            final String errCode = err is AudioRecordException ? err.code : 'STREAM_ERR';
            clientDiagRing.record(DiagMod.cliAsr, 3, 'MIC_FAIL', fields: <String, Object?>{'err_name': errCode});
            onError?.call(err is AudioRecordException ? err.message : '录音中断：$err');
            unawaited(stop(emitFinal: false));
          },
        );
        if (bridge is AudioRecordOsNsConfigurable) {
          (bridge as AudioRecordOsNsConfigurable)
              .setOsNoiseSuppression(enableOsNoiseSuppression);
        }
        try {
          await bridge.start(sampleRate: _vad.sampleRate);
        } on Object {
          final StreamSubscription<AudioPcmChunk>? sub =
              _clearLocalCaptureResources();
          try {
            if (_ownsBridge) {
              try {
                await bridge.stop();
              } on Object {
                // Ignore teardown errors during failed start cleanup.
              } finally {
                if (_ownsBridge) {
                  _bridgeActiveOwner[bridge] = null;
                }
              }
            }
          } finally {
            await _cancelSubscriptionSafely(sub);
          }
          rethrow;
        }
        if (_aborted || myGen != _startGen) {
          final StreamSubscription<AudioPcmChunk>? sub =
              _clearLocalCaptureResources();
          try {
            if (_ownsBridge) {
              try {
                await bridge.stop();
              } on Object {
                // Ignore teardown errors on aborted start.
              } finally {
                if (_ownsBridge) {
                  _bridgeActiveOwner[bridge] = null;
                }
              }
            }
          } finally {
            await _cancelSubscriptionSafely(sub);
          }
          return false;
        }
        _recording = true;
        _activeRecorders.add(this);
        return true;
      });
      if (!started || _aborted || myGen != _startGen) {
        _diag('rec.start osNs=${enableOsNoiseSuppression ? 1 : 0} allowed=1 started=0 err=aborted');
        if (started) {
          await _teardownInternal(stopBridge: true);
        }
        return false;
      }
      _diag('rec.start osNs=${enableOsNoiseSuppression ? 1 : 0} allowed=1 started=1 err=none');
      _elapsedTicker = Timer.periodic(const Duration(seconds: 1), (_) {
        if (!_recording) return;
        final int elapsed = DateTime.now().millisecondsSinceEpoch - _startedAtMs;
        onElapsedChanged?.call(elapsed.clamp(0, maxSessionDurationMs));
      });
      if (maxSessionDurationMs > 0) {
        _sessionLimitTimer = Timer(
          Duration(milliseconds: maxSessionDurationMs),
          () => _handleAutoStopReached(isIdleSilence: false),
        );
      }
      onElapsedChanged?.call(0);
      return true;
    } on Object catch (err) {
      final String errCode = err is AudioRecordException ? err.code : 'START_ERR';
      _diag('rec.start osNs=${enableOsNoiseSuppression ? 1 : 0} allowed=1 started=0 err=$errCode');
      clientDiagRing.record(DiagMod.cliAsr, 3, 'MIC_FAIL', fields: <String, Object?>{'err_name': errCode});
      await _teardownInternal(stopBridge: false);
      onError?.call(err is AudioRecordException ? err.message : '启动麦克风失败：$err');
      return false;
    } finally {
      if (myGen == _startGen) {
        _startInFlight = false;
      }
    }
  }

  /// Stops recording idempotently, draining any final flushed tail chunk from
  /// native `bridge.stop()` BEFORE finalizing VAD so trailing syllables are never clipped.
  Future<void> stop({bool emitFinal = true}) async {
    if (!emitFinal) {
      _aborted = true;
    }
    if (!_recording || _stopping) return;
    _stopping = true;
    _elapsedTicker?.cancel();
    _elapsedTicker = null;
    _sessionLimitTimer?.cancel();
    _sessionLimitTimer = null;

    if (emitFinal) {
      try {
        await _runSerializedOnBridge<void>(bridge, () async {
          try {
            if (_ownsBridge) {
              try {
                await bridge.stop();
              } finally {
                if (_ownsBridge) {
                  _bridgeActiveOwner[bridge] = null;
                }
              }
            }
            if (stopDrainDelay > Duration.zero) {
              await Future<void>.delayed(stopDrainDelay);
            } else {
              await Future<void>.microtask(() {});
            }
          } finally {
            final StreamSubscription<AudioPcmChunk>? sub =
                _clearLocalCaptureResources();
            await _cancelSubscriptionSafely(sub);
          }
        });
      } finally {
        final bool hadSpoken = _vad.hasSpoken;
        final int vms = _vad.voicedMs;
        final String? emptyReason = _vad.finishOnStop(emitFinal: true);
        _diag('rec.stop final=1 n=$_diagChunkCount maxLvl=$_diagMaxLevel floor=${_vad.noiseFloorLevel.toStringAsFixed(1)} thr=${_vad.effectiveLevelThreshold} spk=${hadSpoken ? 1 : 0} vms=$vms seq=${_vad.emittedSegmentCount} empty=${emptyReason ?? 'none'}');
        if (emptyReason != null) {
          clientDiagRing.record(
            DiagMod.cliAsr,
            4,
            'SEG_DROP',
            fields: <String, Object?>{'reason': emptyReason.contains('short') ? 'TOO_SHORT' : 'SILENT'},
          );
          onEmptyAudio?.call(emptyReason);
        }
        onLevelChanged?.call(0.0);
        _stopping = false;
      }
      return;
    }

    try {
      final bool hadSpoken = _vad.hasSpoken;
      final int vms = _vad.voicedMs;
      _vad.finishOnStop(emitFinal: false);
      _diag('rec.stop final=0 n=$_diagChunkCount maxLvl=$_diagMaxLevel floor=${_vad.noiseFloorLevel.toStringAsFixed(1)} thr=${_vad.effectiveLevelThreshold} spk=${hadSpoken ? 1 : 0} vms=$vms seq=${_vad.emittedSegmentCount} empty=none');
      await _teardownInternal(stopBridge: true);
    } finally {
      _stopping = false;
    }
  }

  void _handleAutoStopReached({required bool isIdleSilence}) {
    if (!_recording || _stopping) return;
    clientDiagRing.record(
      DiagMod.cliAsr,
      4,
      'REC_AUTOSTOP',
      fields: <String, Object?>{'dur_ms': isIdleSilence ? _vad.idleSilenceMs : maxSessionDurationMs},
    );
    _vad.finishOnSessionLimit();
    unawaited(_teardownInternal(stopBridge: true));
    onAutoStopped?.call(
      isIdleSilence ? '连续 120 秒未检测到语音，已自动停止录音' : '已达 120 秒上限，已自动停止录音',
    );
  }

  void _handleChunk(AudioPcmChunk chunk) {
    if (!_recording) return;
    _vad.updateSampleRate(chunk.sampleRate);
    _diagChunkCount += 1;
    final int lvl = VoiceVadDetector.calcYiweiAudioLevel(chunk.rms);
    if (lvl > _diagMaxLevel) _diagMaxLevel = lvl;
    if (!_stopping) {
      onLevelChanged?.call(AudioRecordChannel.calibrateMeterLevel(chunk.rms));
    }
    if (chunk.bytes.isEmpty) return;
    final bool autoStop = _vad.ingestPcmFrame(
      pcmBytes: chunk.bytes,
      rms: chunk.rms,
      sampleRate: chunk.sampleRate,
      chunkMs: chunk.effectiveDurationMs,
    );
    if (_diagChunkCount == 1 || _diagChunkCount % 20 == 0) {
      _diag('rec.chunk n=$_diagChunkCount bytes=${chunk.bytes.length} rms=${chunk.rms.toStringAsFixed(4)} lvl=$lvl floor=${_vad.noiseFloorLevel.toStringAsFixed(1)} thr=${_vad.effectiveLevelThreshold} spk=${_vad.hasSpoken ? 1 : 0} vms=${_vad.voicedMs} seq=${_vad.emittedSegmentCount}');
    }
    if (autoStop && !_stopping) {
      _handleAutoStopReached(isIdleSilence: _vad.idleSilenceStopReached);
    }
  }

  StreamSubscription<AudioPcmChunk>? _clearLocalCaptureResources() {
    _activeRecorders.remove(this);
    _recording = false;
    _elapsedTicker?.cancel();
    _elapsedTicker = null;
    _sessionLimitTimer?.cancel();
    _sessionLimitTimer = null;
    final StreamSubscription<AudioPcmChunk>? sub = _sub;
    _sub = null;
    return sub;
  }

  static final Future<void> _syncNullCancelFuture =
      const Stream<Never>.empty().listen(null).cancel();

  Future<void> _cancelSubscriptionSafely(
    StreamSubscription<AudioPcmChunk>? sub,
  ) async {
    if (sub == null) return;
    try {
      final Future<void> cancelFuture = sub.cancel();
      if (!identical(cancelFuture, _syncNullCancelFuture)) {
        await cancelFuture;
      }
    } on Object {
      // Idempotent teardown.
    }
  }

  Future<void> _teardownInternal({bool stopBridge = true}) async {
    final StreamSubscription<AudioPcmChunk>? sub =
        _clearLocalCaptureResources();
    final bool needsBridgeStop = stopBridge && _ownsBridge;
    if (needsBridgeStop || sub != null) {
      await _runSerializedOnBridge<void>(bridge, () async {
        try {
          if (needsBridgeStop && _ownsBridge) {
            try {
              await bridge.stop();
            } finally {
              if (_ownsBridge) {
                _bridgeActiveOwner[bridge] = null;
              }
            }
          } else if (_ownsBridge) {
            _bridgeActiveOwner[bridge] = null;
          }
        } finally {
          await _cancelSubscriptionSafely(sub);
        }
      });
    } else if (_ownsBridge) {
      _bridgeActiveOwner[bridge] = null;
    }
    onLevelChanged?.call(0.0);
  }

  Future<void> dispose() async {
    _activeRecorders.remove(this);
    await stop(emitFinal: false);
  }
}

/// Riverpod provider for the native 16kHz PCM audio recorder channel (`BF-500`).
final Provider<AudioRecordBridge> audioRecordChannelProvider =
    Provider<AudioRecordBridge>((Ref ref) => AudioRecordChannel());
