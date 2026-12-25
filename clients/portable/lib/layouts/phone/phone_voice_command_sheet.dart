import 'dart:async';

import 'package:flutter/foundation.dart' show TargetPlatform, defaultTargetPlatform;
// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../../plat/audio_record_channel.dart';
import '../../shared/state/app_providers.dart';
import '../../shared/state/workspace_state.dart';
import '../../shared/theme/bf_ui_primitives.dart';
import '../../shared/widgets/plush_avatar.dart';

/// Solid bottom half-sheet opened on long-pressing the central 56pt Master Bot
/// (`BF-619` Option A L-06):
/// - Reuses `AudioRecordBridge` + `AudioSegmentRecorder` + `voice.asr.transcribe(5723)`.
/// - Shows inline CTA to Tab 4 `我的/设备` when ASR is disabled.
/// - Auto-cancels recordings shorter than `500ms` with clear Chinese copy.
/// - Displays transcribed text in an editable field before sending to `activeManagerBot`.
class PhoneVoiceCommandSheet extends ConsumerStatefulWidget {
  const PhoneVoiceCommandSheet({
    super.key,
    required this.onSendToManager,
    required this.onOpenAsrSettings,
  });

  final Future<void> Function(BotItem manager, String text) onSendToManager;
  final VoidCallback onOpenAsrSettings;

  static Future<void> show(
    BuildContext context, {
    required Future<void> Function(BotItem manager, String text) onSendToManager,
    required VoidCallback onOpenAsrSettings,
  }) {
    final bool isDark = BfPalette.isDark(context);
    return showModalBottomSheet<void>(
      context: context,
      isScrollControlled: true,
      backgroundColor: BfPalette.card(isDark),
      shape: const RoundedRectangleBorder(
        borderRadius: BorderRadius.vertical(top: Radius.circular(24)),
      ),
      builder: (BuildContext ctx) => PhoneVoiceCommandSheet(
        onSendToManager: onSendToManager,
        onOpenAsrSettings: onOpenAsrSettings,
      ),
    );
  }

  @override
  ConsumerState<PhoneVoiceCommandSheet> createState() =>
      _PhoneVoiceCommandSheetState();
}

class _PhoneVoiceCommandSheetState
    extends ConsumerState<PhoneVoiceCommandSheet> {
  final TextEditingController _textCtrl = TextEditingController();
  AudioSegmentRecorder? _recorder;
  bool _recording = false;
  bool _starting = false;
  bool _transcribing = false;
  bool _sending = false;
  double _rmsLevel = 0.0;
  int _elapsedMs = 0;
  int _recordStartMs = 0;
  String? _notice;
  Future<void> _transcribeChain = Future<void>.value();

  @override
  void dispose() {
    final AudioSegmentRecorder? rec = _recorder;
    _recorder = null;
    if (rec != null) {
      unawaited(rec.dispose());
    }
    _textCtrl.dispose();
    super.dispose();
  }

  void _enqueueSegment(RecordedAudioSegment segment) {
    _transcribeChain = _transcribeChain.then((_) async {
      if (!mounted) {
        return;
      }
      setState(() {
        _transcribing = true;
        _notice = null;
      });
      try {
        final VoiceAsrConfig cfg = ref.read(voiceAsrProvider).config;
        final VoiceAsrTranscribeResult res =
            await ref.read(voiceAsrProvider.notifier).transcribePcm16Bytes(
                  segment.pcmBytes,
                  sampleRate: segment.sampleRate,
                  language: cfg.language,
                  formatBullets: cfg.formatBullets,
                  proxyDeviceId:
                      cfg.proxyDeviceId.isNotEmpty ? cfg.proxyDeviceId : null,
                  segSeq: segment.seq,
                );
        if (!mounted) {
          return;
        }
        if (res.ok && res.text.trim().isNotEmpty) {
          final String cur = _textCtrl.text.trim();
          final String next =
              cur.isEmpty ? res.text.trim() : '$cur ${res.text.trim()}';
          _textCtrl.text = next;
          _textCtrl.selection = TextSelection.collapsed(offset: next.length);
          setState(() {
            if (res.failoverUsed && res.failoverNotice.trim().isNotEmpty) {
              _notice = res.failoverNotice.trim();
            }
          });
        } else if (!res.ok) {
          setState(() {
            _notice = res.errorMessage.trim().isNotEmpty
                ? res.errorMessage.trim()
                : '语音转写失败，请重试';
          });
        }
      } finally {
        if (mounted) {
          setState(() => _transcribing = false);
        }
      }
    });
  }

  Future<void> _startRecording() async {
    if (_recording || _starting) {
      return;
    }
    _starting = true;
    try {
      FocusManager.instance.primaryFocus?.unfocus();
      VoiceAsrState asr = ref.read(voiceAsrProvider);
      if (!asr.loaded) {
        await ref.read(voiceAsrProvider.notifier).loadConfig();
        if (!mounted || !_starting) {
          return;
        }
        asr = ref.read(voiceAsrProvider);
      }
      if (!asr.config.enabled) {
        setState(() => _notice = '语音输入尚未开启，请先前往「我的/设备」开启 ASR');
        return;
      }
      final AudioRecordBridge bridge = ref.read(audioRecordChannelProvider);
      _recorder ??= AudioSegmentRecorder(
        bridge: bridge,
        onSegmentReady: _enqueueSegment,
        onEmptyAudio: (String reason) {
          if (mounted) {
            setState(() {
              _notice ??= reason == 'too_short'
                  ? '说话时间过短，已自动取消'
                  : '未检测到有效语音，已取消';
            });
          }
        },
        onLevelChanged: (double level) {
          if (mounted && (_rmsLevel - level).abs() > 0.02) {
            setState(() => _rmsLevel = level);
          }
        },
        onElapsedChanged: (int elapsedMs) {
          if (mounted) {
            setState(() => _elapsedMs = elapsedMs);
          }
        },
        onAutoStopped: (String reason) {
          if (mounted) {
            setState(() {
              _recording = false;
              _rmsLevel = 0.0;
              _notice = reason;
            });
          }
        },
        onError: (String message) {
          if (mounted) {
            setState(() {
              _recording = false;
              _rmsLevel = 0.0;
              _notice = message;
            });
          }
        },
      );
      final bool enableOsNs = defaultTargetPlatform == TargetPlatform.iOS
          ? await ref.read(voiceOsNsProvider.notifier).ensureLoaded()
          : false;
      if (!mounted || !_starting) {
        return;
      }
      _recordStartMs = DateTime.now().millisecondsSinceEpoch;
      final bool started = await _recorder!.start(
        enableOsNoiseSuppression: enableOsNs,
      );
      if (!mounted || !_starting) {
        if (started) {
          unawaited(_recorder!.stop(emitFinal: false));
        }
        return;
      }
      setState(() {
        _recording = started;
        _elapsedMs = 0;
        _notice = started ? null : '麦克风启动失败，请检查录音权限';
      });
    } finally {
      _starting = false;
    }
  }

  Future<void> _stopRecording() async {
    _starting = false;
    final int wallElapsed =
        DateTime.now().millisecondsSinceEpoch - _recordStartMs;
    final int durationMs = _elapsedMs > wallElapsed ? _elapsedMs : wallElapsed;
    final bool tooShort = durationMs < 500;
    final AudioSegmentRecorder? rec = _recorder;
    if (rec != null) {
      await rec.stop(emitFinal: !tooShort);
    }
    if (mounted) {
      setState(() {
        _recording = false;
        _rmsLevel = 0.0;
        if (tooShort) {
          _notice = '说话时间过短，已自动取消';
        }
      });
    }
  }

  Future<void> _handleSend(BotItem manager) async {
    final String text = _textCtrl.text.trim();
    if (text.isEmpty || _sending) {
      return;
    }
    setState(() => _sending = true);
    try {
      await widget.onSendToManager(manager, text);
      if (mounted) {
        Navigator.of(context).pop();
      }
    } finally {
      if (mounted) {
        setState(() => _sending = false);
      }
    }
  }

  Future<void> _cancelRecordingForBackground() async {
    final AudioSegmentRecorder? rec = _recorder;
    _starting = false;
    if (mounted) {
      setState(() {
        _recording = false;
        _rmsLevel = 0.0;
        _elapsedMs = 0;
      });
    } else {
      _recording = false;
      _rmsLevel = 0.0;
      _elapsedMs = 0;
    }
    if (rec != null && rec.isRecording) {
      await rec.stop(emitFinal: false);
    }
  }

  @override
  Widget build(BuildContext context) {
    ref.listen<bool>(appBackgroundedProvider, (bool? prev, bool next) {
      if (next && (_recording || _starting)) {
        unawaited(_cancelRecordingForBackground());
      }
    });
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final WorkspaceState ws = ref.watch(workspaceProvider);
    final BotItem? manager = ws.activeManagerBot;
    final VoiceAsrState asr = ref.watch(voiceAsrProvider);
    final bool asrEnabled = asr.config.enabled;

    return SafeArea(
      key: const Key('phone_voice_command_sheet'),
      top: false,
      child: Padding(
        padding: EdgeInsets.fromLTRB(
          18,
          12,
          18,
          18 + MediaQuery.viewInsetsOf(context).bottom,
        ),
        child: Column(
          mainAxisSize: MainAxisSize.min,
          crossAxisAlignment: CrossAxisAlignment.stretch,
          children: <Widget>[
            Center(
              child: Container(
                width: 36,
                height: 4,
                decoration: BoxDecoration(
                  color: BfPalette.border(isDark),
                  borderRadius: BorderRadius.circular(999),
                ),
              ),
            ),
            const SizedBox(height: 14),
            Row(
              children: <Widget>[
                if (manager != null)
                  PlushAvatar(
                    accentColor: Color(manager.accentColorValue),
                    label: manager.name,
                    avatarJson: manager.avatarJson,
                    bot: manager,
                    isManager: true,
                    size: 38,
                  ),
                const SizedBox(width: 10),
                Expanded(
                  child: Column(
                    crossAxisAlignment: CrossAxisAlignment.start,
                    children: <Widget>[
                      Text(
                        '语音指挥主控',
                        style: TextStyle(
                          fontSize: 15.5,
                          fontWeight: FontWeight.w700,
                          color: primaryFg,
                        ),
                      ),
                      Text(
                        manager != null
                            ? '目标：${ws.activeProject?.name ?? '当前项目'} · ${manager.name}'
                            : '请先选择或创建项目主控 Bot',
                        maxLines: 1,
                        overflow: TextOverflow.ellipsis,
                        style: TextStyle(fontSize: 12, color: secondaryFg),
                      ),
                    ],
                  ),
                ),
                IconButton(
                  onPressed: () => Navigator.of(context).pop(),
                  icon: BfLinearIcon(
                    BfIconKind.close,
                    size: 16,
                    color: secondaryFg,
                  ),
                ),
              ],
            ),
            const SizedBox(height: 12),
            if (!asrEnabled)
              Container(
                key: const Key('voice_cmd_asr_disabled_banner'),
                padding: const EdgeInsets.all(12),
                decoration: BoxDecoration(
                  color: BfPalette.cardElevated(isDark),
                  borderRadius: BorderRadius.circular(14),
                  border: Border.all(color: BfPalette.border(isDark)),
                ),
                child: Row(
                  children: <Widget>[
                    const BfLinearIcon(
                      BfIconKind.mic,
                      size: 16,
                      color: BfPalette.amber,
                    ),
                    const SizedBox(width: 8),
                    Expanded(
                      child: Text(
                        '语音转写（ASR）尚未开启，可先开启或直接输入指令',
                        style: TextStyle(fontSize: 12, color: secondaryFg),
                      ),
                    ),
                    TextButton(
                      key: const Key('voice_cmd_goto_asr_btn'),
                      onPressed: () {
                        Navigator.of(context).pop();
                        widget.onOpenAsrSettings();
                      },
                      child: const Text('去我的/设备开启 ASR'),
                    ),
                  ],
                ),
              ),
            const SizedBox(height: 10),
            TextField(
              key: const Key('voice_cmd_input'),
              controller: _textCtrl,
              minLines: 2,
              maxLines: 4,
              onChanged: (_) => setState(() {}),
              style: TextStyle(fontSize: 13.5, color: primaryFg),
              decoration: InputDecoration(
                hintText: _transcribing
                    ? '正在转写语音…'
                    : '录音转写文字会回显在这里，确认后再发给主控…',
              ),
            ),
            if (_notice != null && _notice!.isNotEmpty) ...<Widget>[
              const SizedBox(height: 8),
              Text(
                _notice!,
                key: const Key('voice_cmd_notice'),
                style: const TextStyle(fontSize: 12, color: BfPalette.rose),
              ),
            ],
            const SizedBox(height: 14),
            Row(
              children: <Widget>[
                Expanded(
                  child: OutlinedButton.icon(
                    key: const Key('voice_cmd_record_btn'),
                    onPressed: _recording ? _stopRecording : _startRecording,
                    icon: BfLinearIcon(
                      _recording ? BfIconKind.stop : BfIconKind.mic,
                      size: 15,
                      color: _recording ? BfPalette.rose : primaryFg,
                    ),
                    label: Text(
                      _recording
                          ? '停止录音 (${(_elapsedMs / 1000).toStringAsFixed(1)}s)'
                          : (_transcribing ? '转写中…' : '按一下开始录音'),
                    ),
                  ),
                ),
                const SizedBox(width: 10),
                Expanded(
                  child: FilledButton(
                    key: const Key('voice_cmd_send_btn'),
                    onPressed: (manager == null ||
                            _textCtrl.text.trim().isEmpty ||
                            _sending)
                        ? null
                        : () => _handleSend(manager),
                    child: Text(_sending ? '发送中…' : '发给主控'),
                  ),
                ),
              ],
            ),
          ],
        ),
      ),
    );
  }
}
