import 'dart:async';

import 'package:flutter/foundation.dart' show TargetPlatform, defaultTargetPlatform;
// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter/scheduler.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../../plat/audio_record_channel.dart';
import '../state/app_providers.dart';
import '../theme/bf_ui_primitives.dart';
import 'voice_capsule_glow_painter.dart';
import 'voice_wave_painter.dart';

/// External controller for [VoiceRecordButton] (`BF-727`) allowing parent
/// composers to stop active voice capture on send, conversation switch, or dispose.
class VoiceRecordController {
  Future<void> Function({bool discardPending})? _stopHandler;
  bool Function()? _isActiveReader;

  bool get isActive => _isActiveReader?.call() ?? false;

  Future<void> stopRecording({bool discardPending = false}) async {
    await _stopHandler?.call(discardPending: discardPending);
  }
}

class _VoiceCaptureSession {
  const _VoiceCaptureSession({
    required this.epoch,
    required this.recorder,
  });

  final int epoch;
  final AudioSegmentRecorder recorder;
}

/// Composer microphone button for real-time voice-to-text input (`BF-637`
/// Desktop-parity circular 5-bar fluid waveform + Afar-aligned native pickup):
/// - Fixed circular footprint (34pt phone / 30pt tablet, zero width jump).
/// - 60fps exponential attack/release 5-bar waveform (`listening` vs `speaking`
///   hysteresis: `SPEAKING_HIGH=0.12`, `SPEAKING_LOW=0.08`, `350ms` decay).
/// - Crisp rotating arc ring while ASR transcription is in flight.
/// - Proxies segments to `5723 voice.asr.transcribe` and inserts at cursor
///   WITHOUT auto-sending.
class VoiceRecordButton extends ConsumerStatefulWidget {
  const VoiceRecordButton({
    super.key,
    required this.onInsertTranscript,
    this.onNotice,
    this.compactMobile = false,
    this.glowNotifier,
    this.controller,
  });

  static const double speakingHighThreshold = 0.12;
  static const double speakingLowThreshold = 0.08;
  static const Duration speakingDecayDuration = Duration(milliseconds: 350);

  final ValueChanged<String> onInsertTranscript;
  final ValueChanged<String>? onNotice;
  final bool compactMobile;
  final ValueNotifier<VoiceGlowFrame>? glowNotifier;
  final VoiceRecordController? controller;

  @override
  ConsumerState<VoiceRecordButton> createState() => _VoiceRecordButtonState();
}

class _VoiceRecordButtonState extends ConsumerState<VoiceRecordButton>
    with SingleTickerProviderStateMixin {
  final VoiceWaveMeterState _meter = VoiceWaveMeterState();
  final ValueNotifier<int> _animTick = ValueNotifier<int>(0);
  Ticker? _ticker;
  Duration _lastTickElapsed = Duration.zero;
  Timer? _speakingDecayTimer;

  int _captureEpoch = 0;
  int _discardEpoch = 0;
  int? _startingEpoch;
  _VoiceCaptureSession? _activeSession;
  _VoiceCaptureSession? _pendingStartSession;
  bool _recording = false;
  bool _starting = false;
  bool _speaking = false;
  int _inFlightTranscribes = 0;
  int _elapsedMs = 0;

  Future<void> _transcribeChain = Future<void>.value();

  void _diagVoice(String msg) {
    final AudioRecordBridge b = ref.read(audioRecordChannelProvider);
    if (b is AudioRecordChannel) {
      b.diagLog(msg);
    }
  }

  bool get _isTranscribing => !_recording && _inFlightTranscribes > 0;

  VoiceVisualPhase get _visualPhase {
    if (_isTranscribing) {
      return VoiceVisualPhase.transcribing;
    }
    if (_recording) {
      return _speaking
          ? VoiceVisualPhase.speaking
          : VoiceVisualPhase.listening;
    }
    return VoiceVisualPhase.idle;
  }

  void _attachController(VoiceRecordController? ctrl) {
    if (ctrl == null) return;
    ctrl._stopHandler = stopRecording;
    ctrl._isActiveReader =
        () => _recording || _starting || _inFlightTranscribes > 0;
  }

  void _detachController(VoiceRecordController? ctrl) {
    if (ctrl == null) return;
    if (ctrl._stopHandler == stopRecording) {
      ctrl._stopHandler = null;
      ctrl._isActiveReader = null;
    }
  }

  @override
  void initState() {
    super.initState();
    _ticker = createTicker(_onTick);
    _attachController(widget.controller);
  }

  void _emitGlowFrame({bool forceIdle = false}) {
    final ValueNotifier<VoiceGlowFrame>? notifier = widget.glowNotifier;
    if (notifier == null) {
      return;
    }
    final VoiceVisualPhase phase = forceIdle ? VoiceVisualPhase.idle : _visualPhase;
    if (phase == VoiceVisualPhase.idle) {
      notifier.value = VoiceGlowFrame.idle;
      return;
    }
    notifier.value = VoiceGlowFrame(
      phase: phase,
      ringAngleRad: _meter.ringAngleRad,
      envelope: _meter.envelope,
      warnCountdown: _recording && _elapsedMs >= 110000,
    );
  }

  @override
  void didUpdateWidget(covariant VoiceRecordButton oldWidget) {
    super.didUpdateWidget(oldWidget);
    if (oldWidget.controller != widget.controller) {
      _detachController(oldWidget.controller);
      _attachController(widget.controller);
    }
    if (oldWidget.glowNotifier != widget.glowNotifier) {
      try {
        oldWidget.glowNotifier?.value = VoiceGlowFrame.idle;
      } on Object {
        // Ignore if previous external notifier was already disposed.
      }
      _emitGlowFrame();
    }
  }

  void _syncTickerState() {
    final Ticker? ticker = _ticker;
    if (ticker == null || !mounted) {
      return;
    }
    final bool reducedMotion =
        MediaQuery.maybeDisableAnimationsOf(context) ?? false;
    final bool appBackgrounded = ref.read(appBackgroundedProvider);
    final bool shouldAnimate =
        !reducedMotion && !appBackgrounded && (_recording || _isTranscribing);
    if (shouldAnimate) {
      if (!ticker.isActive) {
        _lastTickElapsed = Duration.zero;
        ticker.start();
      }
    } else if (ticker.isActive) {
      ticker.stop();
      _lastTickElapsed = Duration.zero;
      if (!_recording) {
        _meter.reset();
      }
    }
    _emitGlowFrame(forceIdle: appBackgrounded || (!_recording && !_isTranscribing));
  }

  void _onTick(Duration elapsed) {
    if (!mounted) {
      return;
    }
    final Duration rawDelta = _lastTickElapsed == Duration.zero
        ? const Duration(milliseconds: 16)
        : (elapsed - _lastTickElapsed);
    final double dtSec = rawDelta.inMicroseconds / 1000000.0;
    _lastTickElapsed = elapsed;
    final bool wasWarn = _recording && _elapsedMs >= 110000;
    if (_recording && rawDelta.inMilliseconds > 0) {
      final int nextElapsed = _elapsedMs + rawDelta.inMilliseconds;
      if (nextElapsed > _elapsedMs) {
        _elapsedMs = nextElapsed;
      }
    }
    final bool nowWarn = _recording && _elapsedMs >= 110000;
    _meter.step(dtSec, phase: _visualPhase);
    _emitGlowFrame();
    _animTick.value = (_animTick.value + 1) & 0x7fffffff;
    if (wasWarn != nowWarn) {
      setState(() {});
    }
  }

  void _clearSpeakingState() {
    _speakingDecayTimer?.cancel();
    _speakingDecayTimer = null;
    _speaking = false;
  }

  void _handleCalibratedLevel(double level) {
    if (!mounted || !_recording) {
      return;
    }
    _meter.pushLevel(level);
    if (level >= VoiceRecordButton.speakingHighThreshold) {
      _speakingDecayTimer?.cancel();
      _speakingDecayTimer = null;
      if (!_speaking) {
        setState(() => _speaking = true);
        _emitGlowFrame();
      }
    } else if (level < VoiceRecordButton.speakingLowThreshold &&
        _speaking &&
        _speakingDecayTimer == null) {
      _speakingDecayTimer = Timer(VoiceRecordButton.speakingDecayDuration, () {
        _speakingDecayTimer = null;
        if (mounted && _speaking) {
          setState(() => _speaking = false);
          _emitGlowFrame();
        }
      });
    }
  }

  void _enqueueTranscribe(
    RecordedAudioSegment segment, {
    required int discardEpoch,
  }) {
    if (!mounted || discardEpoch != _discardEpoch) {
      return;
    }
    setState(() => _inFlightTranscribes += 1);
    _syncTickerState();
    _diagVoice('btn.rpc_start seq=${segment.seq} bytes=${segment.pcmBytes.length}');
    final VoiceAsrConfig cfg = ref.read(voiceAsrProvider).config;
    final Future<VoiceAsrTranscribeResult> rpcFuture =
        ref.read(voiceAsrProvider.notifier).transcribePcm16Bytes(
              segment.pcmBytes,
              sampleRate: segment.sampleRate,
              language: cfg.language,
              formatBullets: cfg.formatBullets,
              proxyDeviceId:
                  cfg.proxyDeviceId.isNotEmpty ? cfg.proxyDeviceId : null,
              segSeq: segment.seq,
            );
    _transcribeChain = _transcribeChain.then((_) async {
      try {
        final VoiceAsrTranscribeResult res = await rpcFuture;
        _diagVoice('btn.rpc_done seq=${segment.seq} ok=${res.ok ? 1 : 0} textLen=${res.text.trim().length} err=${res.errorMessage.isEmpty ? 'none' : res.errorMessage}');
        if (!mounted || discardEpoch != _discardEpoch) {
          return;
        }
        if (res.ok && res.text.trim().isNotEmpty) {
          widget.onInsertTranscript(res.text.trim());
          if (res.failoverUsed && res.failoverNotice.trim().isNotEmpty) {
            widget.onNotice?.call(res.failoverNotice.trim());
          }
        } else if (!res.ok && res.errorMessage.trim().isNotEmpty) {
          widget.onNotice?.call(res.errorMessage.trim());
        }
      } on Object catch (err) {
        _diagVoice('btn.rpc_catch seq=${segment.seq} err=${err.runtimeType}');
      } finally {
        if (mounted && discardEpoch == _discardEpoch) {
          setState(() {
            _inFlightTranscribes =
                _inFlightTranscribes > 0 ? _inFlightTranscribes - 1 : 0;
          });
          _syncTickerState();
        }
      }
    });
  }

  Future<void> _toggleRecording() async {
    if (_recording) {
      final VoiceAsrState s = ref.read(voiceAsrProvider);
      _diagVoice('btn.tap rec=1 starting=0 asrLoaded=${s.loaded ? 1 : 0} asrEn=${s.config.enabled ? 1 : 0} osNs=-1');
      await stopRecording(discardPending: false);
      return;
    }
    if (_starting) {
      return;
    }
    // Dismiss soft keyboard BEFORE starting voice capture so it never covers the chat.
    FocusManager.instance.primaryFocus?.unfocus();
    final int myCaptureEpoch = ++_captureEpoch;
    final int myDiscardEpoch = _discardEpoch;
    setState(() {
      _starting = true;
      _startingEpoch = myCaptureEpoch;
    });
    try {
      VoiceAsrState asrState = ref.read(voiceAsrProvider);
      if (!asrState.loaded) {
        await ref.read(voiceAsrProvider.notifier).loadConfig();
        if (!mounted || myCaptureEpoch != _captureEpoch) {
          return;
        }
        asrState = ref.read(voiceAsrProvider);
      }
      if (!asrState.config.enabled) {
        _diagVoice('btn.tap rec=0 starting=1 asrLoaded=1 asrEn=0 osNs=-1');
        widget.onNotice?.call('请先在「设置 → 通用」中开启语音输入（ASR）');
        return;
      }

      final AudioRecordBridge bridge = ref.read(audioRecordChannelProvider);
      final AudioSegmentRecorder localRec = AudioSegmentRecorder(
        bridge: bridge,
        onSegmentReady: (RecordedAudioSegment seg) {
          _diagVoice('btn.seg_ready seq=${seg.seq} bytes=${seg.pcmBytes.length} durMs=${seg.durationMs}');
          if (!mounted ||
              myCaptureEpoch != _captureEpoch ||
              myDiscardEpoch != _discardEpoch) {
            return;
          }
          _enqueueTranscribe(seg, discardEpoch: myDiscardEpoch);
        },
        onEmptyAudio: (String reason) {
          _diagVoice('btn.empty=$reason');
          if (!mounted ||
              myCaptureEpoch != _captureEpoch ||
              myDiscardEpoch != _discardEpoch) {
            return;
          }
          widget.onNotice?.call(
            reason == 'too_short'
                ? '说话时间过短，已自动取消'
                : '未检测到有效语音，已取消',
          );
        },
        onLevelChanged: (double level) {
          if (!mounted || myCaptureEpoch != _captureEpoch) return;
          _handleCalibratedLevel(level);
        },
        onElapsedChanged: (int elapsedMs) {
          if (!mounted || myCaptureEpoch != _captureEpoch) return;
          final bool wasWarn = _elapsedMs >= 110000;
          if (elapsedMs > _elapsedMs) {
            _elapsedMs = elapsedMs;
          }
          final bool nowWarn = _elapsedMs >= 110000;
          if (wasWarn != nowWarn) {
            setState(() {});
            _emitGlowFrame();
          }
        },
        onAutoStopped: (String reason) {
          if (!mounted || myCaptureEpoch != _captureEpoch) return;
          if (_activeSession?.epoch == myCaptureEpoch) {
            _activeSession = null;
          }
          _clearSpeakingState();
          _meter.reset();
          _elapsedMs = 0;
          setState(() => _recording = false);
          _syncTickerState();
          widget.onNotice?.call(reason);
        },
        onError: (String message) {
          if (!mounted || myCaptureEpoch != _captureEpoch) return;
          if (_activeSession?.epoch == myCaptureEpoch) {
            _activeSession = null;
          }
          _clearSpeakingState();
          _meter.reset();
          _elapsedMs = 0;
          setState(() => _recording = false);
          _syncTickerState();
          widget.onNotice?.call(message);
        },
      );
      final _VoiceCaptureSession session = _VoiceCaptureSession(
        epoch: myCaptureEpoch,
        recorder: localRec,
      );
      _pendingStartSession = session;

      final bool enableOsNs = defaultTargetPlatform == TargetPlatform.iOS
          ? await ref.read(voiceOsNsProvider.notifier).ensureLoaded()
          : false;
      _diagVoice('btn.tap rec=0 starting=1 asrLoaded=${asrState.loaded ? 1 : 0} asrEn=${asrState.config.enabled ? 1 : 0} osNs=${enableOsNs ? 1 : 0}');
      if (!mounted || myCaptureEpoch != _captureEpoch) {
        unawaited(localRec.stop(emitFinal: false));
        return;
      }
      final bool started = await localRec.start(
        enableOsNoiseSuppression: enableOsNs,
      );
      if (!mounted || myCaptureEpoch != _captureEpoch) {
        unawaited(localRec.stop(emitFinal: false));
        return;
      }
      if (started) {
        _activeSession = session;
      }
      setState(() {
        _recording = started;
        if (started) {
          _elapsedMs = 0;
          _meter.reset();
        }
      });
      _syncTickerState();
    } finally {
      if (_startingEpoch == myCaptureEpoch) {
        _startingEpoch = null;
        _pendingStartSession = null;
        if (mounted) {
          setState(() => _starting = false);
        } else {
          _starting = false;
        }
      }
    }
  }

  Future<void> stopRecording({bool discardPending = false}) async {
    if (discardPending) {
      _captureEpoch += 1;
      _discardEpoch += 1;
      _transcribeChain = Future<void>.value();
      _startingEpoch = null;
      final _VoiceCaptureSession? target = _activeSession;
      _activeSession = null;
      final _VoiceCaptureSession? pending = _pendingStartSession;
      _pendingStartSession = null;
      _clearSpeakingState();
      _meter.reset();
      if (_ticker?.isActive ?? false) {
        _ticker?.stop();
        _lastTickElapsed = Duration.zero;
      }
      if (mounted) {
        ref.read(voiceAsrProvider.notifier).clearPendingFailoverSegments();
        setState(() {
          _recording = false;
          _starting = false;
          _inFlightTranscribes = 0;
          _elapsedMs = 0;
        });
        _syncTickerState();
      } else {
        _recording = false;
        _starting = false;
        _inFlightTranscribes = 0;
        _elapsedMs = 0;
      }
      _emitGlowFrame(forceIdle: true);
      if (target != null) {
        await target.recorder.stop(emitFinal: false);
      }
      if (pending != null && !identical(pending, target)) {
        await pending.recorder.stop(emitFinal: false);
      }
      return;
    }

    final _VoiceCaptureSession? target = _activeSession;
    if (target == null) {
      return;
    }
    await target.recorder.stop(emitFinal: true);
    if (identical(_activeSession, target)) {
      _activeSession = null;
    }
    if (mounted && target.epoch == _captureEpoch) {
      ref.read(voiceAsrProvider.notifier).clearPendingFailoverSegments();
      _clearSpeakingState();
      _meter.reset();
      _elapsedMs = 0;
      setState(() => _recording = false);
      _syncTickerState();
    }
  }

  Future<void> _cancelRecordingForBackground() =>
      stopRecording(discardPending: true);

  @override
  void dispose() {
    _captureEpoch += 1;
    _discardEpoch += 1;
    _transcribeChain = Future<void>.value();
    _startingEpoch = null;
    _detachController(widget.controller);
    _clearSpeakingState();
    _ticker?.dispose();
    _ticker = null;
    _animTick.dispose();
    try {
      widget.glowNotifier?.value = VoiceGlowFrame.idle;
    } on Object {
      // Ignore if parent already disposed its glow notifier during teardown.
    }
    final _VoiceCaptureSession? target = _activeSession;
    _activeSession = null;
    final _VoiceCaptureSession? pending = _pendingStartSession;
    _pendingStartSession = null;
    if (target != null) {
      unawaited(target.recorder.dispose());
    }
    if (pending != null && !identical(pending, target)) {
      unawaited(pending.recorder.dispose());
    }
    super.dispose();
  }

  String _tooltipMessage(bool enabled) {
    if (_starting) {
      return '正在启动语音输入';
    }
    if (_recording) {
      return _elapsedMs >= 110000
          ? '录音即将到达 2 分钟上限，点击停止并转写'
          : '停止语音输入';
    }
    if (_isTranscribing) {
      return '正在转写…';
    }
    return enabled ? '语音输入（实时转文字）' : '语音输入未开启（点击查看提示）';
  }

  @override
  Widget build(BuildContext context) {
    ref.listen<bool>(appBackgroundedProvider, (bool? prev, bool next) {
      if (next && (_recording || _starting || (_ticker?.isActive ?? false))) {
        unawaited(_cancelRecordingForBackground());
      }
    });
    final bool isDark = BfPalette.isDark(context);
    final bool enabled = ref.watch(voiceAsrProvider).config.enabled;
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color mutedFg = BfPalette.textMuted(isDark);
    final double size = widget.compactMobile ? 34.0 : 30.0;
    final bool warnCountdown = _recording && _elapsedMs >= 110000;
    final VoiceVisualPhase phase = _visualPhase;
    final String label = _tooltipMessage(enabled);

    return Semantics(
      button: true,
      label: label,
      toggled: _recording,
      child: Tooltip(
        message: label,
        child: GestureDetector(
          key: const Key('composer_voice_record_btn'),
          behavior: HitTestBehavior.opaque,
          onTap: _starting ? null : _toggleRecording,
          child: SizedBox(
            width: size,
            height: size,
            child: _buildCircleBody(
              size: size,
              phase: phase,
              isDark: isDark,
              enabled: enabled,
              warnCountdown: warnCountdown,
              primaryFg: primaryFg,
              mutedFg: mutedFg,
            ),
          ),
        ),
      ),
    );
  }

  Widget _buildCircleBody({
    required double size,
    required VoiceVisualPhase phase,
    required bool isDark,
    required bool enabled,
    required bool warnCountdown,
    required Color primaryFg,
    required Color mutedFg,
  }) {
    if (phase == VoiceVisualPhase.listening ||
        phase == VoiceVisualPhase.speaking) {
      final bool isSpeaking = phase == VoiceVisualPhase.speaking;
      final double waveBox = widget.compactMobile ? 19.0 : 17.0;
      return Stack(
        key: const Key('composer_voice_recording_pill'),
        alignment: Alignment.center,
        clipBehavior: Clip.none,
        children: <Widget>[
          Container(
            key: isSpeaking
                ? const Key('composer_voice_speaking_ring')
                : const Key('composer_voice_listening_ring'),
            width: size,
            height: size,
            decoration: BoxDecoration(
              shape: BoxShape.circle,
              gradient: RadialGradient(
                center: const Alignment(0.0, -0.1),
                colors: warnCountdown
                    ? <Color>[
                        BfPalette.amber.withValues(alpha: 0.22),
                        BfPalette.amber.withValues(alpha: 0.08),
                      ]
                    : (isSpeaking
                        ? const <Color>[
                            Color(0x29F472B6),
                            Color(0x146366F1),
                          ]
                        : const <Color>[
                            Color(0x2438BDF8),
                            Color(0x0F3B82F6),
                          ]),
              ),
              boxShadow: isSpeaking
                  ? const <BoxShadow>[
                      BoxShadow(
                        color: Color(0x29818CF8),
                        spreadRadius: 2.0,
                      ),
                      BoxShadow(
                        color: Color(0x38F472B6),
                        blurRadius: 11.0,
                      ),
                    ]
                  : const <BoxShadow>[
                      BoxShadow(
                        color: Color(0x1A3B82F6),
                        spreadRadius: 1.5,
                      ),
                      BoxShadow(
                        color: Color(0x2938BDF8),
                        blurRadius: 9.0,
                      ),
                    ],
            ),
          ),
          Positioned.fill(
            child: CustomPaint(
              painter: VoiceRingOverlayPainter(
                speaking: isSpeaking,
                warnCountdown: warnCountdown,
                meter: _meter,
                repaint: _animTick,
              ),
            ),
          ),
          CustomPaint(
            key: const Key('composer_voice_wave'),
            size: Size.square(waveBox),
            painter: VoiceWaveBarsPainter(
              speaking: isSpeaking,
              meter: _meter,
              repaint: _animTick,
            ),
          ),
        ],
      );
    }

    if (phase == VoiceVisualPhase.transcribing) {
      return Container(
        key: const Key('composer_voice_transcribing'),
        width: size,
        height: size,
        decoration: BoxDecoration(
          color: const Color(0x173B82F6),
          shape: BoxShape.circle,
          border: Border.all(color: const Color(0x593B82F6)),
        ),
        alignment: Alignment.center,
        child: CustomPaint(
          size: Size.square(widget.compactMobile ? 17.0 : 16.0),
          painter: VoiceTranscribingRingPainter(
            color: BfPalette.sky,
            meter: _meter,
            repaint: _animTick,
          ),
        ),
      );
    }

    return Container(
      width: size,
      height: size,
      decoration: BoxDecoration(
        color: _starting
            ? BfPalette.cardElevated(isDark)
            : BfPalette.cardSubtle(isDark),
        shape: BoxShape.circle,
        border: _starting
            ? Border.all(color: BfPalette.borderStrong(isDark))
            : null,
      ),
      alignment: Alignment.center,
      child: BfLinearIcon(
        BfIconKind.mic,
        size: widget.compactMobile ? 15 : 14,
        color: _starting
            ? BfPalette.sky
            : (enabled ? primaryFg : mutedFg),
      ),
    );
  }
}
