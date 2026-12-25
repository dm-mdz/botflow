// ignore: deprecated_member_use
import 'package:flutter/material.dart';

import '../media/remote_media_controller.dart';
import '../theme/bf_ui_primitives.dart';

/// Shared remote desktop canvas + AUD-15 `< 100ms` emergency kill toolbar.
/// Reused by PhoneShell full-screen remote takeover views.
class RemoteDesktopCanvas extends StatefulWidget {
  const RemoteDesktopCanvas({
    super.key,
    required this.deviceName,
    this.todoId,
    this.controller,
    required this.onDisconnectComplete,
    this.onToggleFullscreen,
    this.isFullscreen = false,
  });

  final String deviceName;
  final String? todoId;
  final RemoteMediaController? controller;
  final VoidCallback onDisconnectComplete;
  final VoidCallback? onToggleFullscreen;
  final bool isFullscreen;

  @override
  State<RemoteDesktopCanvas> createState() => _RemoteDesktopCanvasState();
}

class _RemoteDesktopCanvasState extends State<RemoteDesktopCanvas> {
  RemoteGestureMode _mode = RemoteGestureMode.directTouch;
  double _zoom = 1.0;
  bool _killing = false;
  late final TextEditingController _imeController;
  final FocusNode _imeFocusNode = FocusNode();

  @override
  void initState() {
    super.initState();
    _imeController =
        TextEditingController(text: RemoteMediaController.imeSentinel);
  }

  @override
  void dispose() {
    _imeController.dispose();
    _imeFocusNode.dispose();
    super.dispose();
  }

  Future<void> _triggerEmergencyStop({required bool handBack}) async {
    if (_killing) {
      return;
    }
    setState(() {
      _killing = true;
    });
    final RemoteMediaController? ctrl = widget.controller;
    if (ctrl != null) {
      await ctrl.emergencyKillAndHandBack(
        todoId: handBack ? widget.todoId : null,
      );
    }
    if (mounted) {
      widget.onDisconnectComplete();
    }
  }

  void _handleImeChanged(String raw) {
    final ImeSentinelDelta delta =
        RemoteMediaController.parseImeSentinelInput(raw);
    if (delta.sendBackspace) {
      widget.controller?.sendInputEvent(
        <String, Object?>{'type': 'key', 'key': 'Backspace'},
      );
    } else if (delta.sendEnter) {
      widget.controller?.sendInputEvent(
        <String, Object?>{'type': 'key', 'key': 'Enter'},
      );
    } else if (delta.committedText.isNotEmpty) {
      widget.controller?.sendInputEvent(
        <String, Object?>{'type': 'text', 'text': delta.committedText},
      );
    }
    _imeController.value = TextEditingValue(
      text: delta.resetText,
      selection: TextSelection.collapsed(offset: delta.resetText.length),
    );
  }

  @override
  Widget build(BuildContext context) {
    final String codecLabel =
        (widget.controller?.activeCodec ?? RemoteVideoCodec.h264Hardware) ==
                RemoteVideoCodec.h264Hardware
            ? 'H.264 硬解'
            : 'JPEG 回退';

    return ColoredBox(
      color: const Color(0xFF0F172A),
      child: Column(
        children: <Widget>[
          Container(
            padding: const EdgeInsets.symmetric(horizontal: 10, vertical: 6),
            color: const Color(0xFF1E293B),
            child: Wrap(
              spacing: 8,
              runSpacing: 6,
              crossAxisAlignment: WrapCrossAlignment.center,
              children: <Widget>[
                const Icon(
                  Icons.cast_connected_outlined,
                  color: Color(0xFF38BDF8),
                  size: 18,
                ),
                Text(
                  '${widget.deviceName} · $codecLabel · ${_zoom.toStringAsFixed(1)}x',
                  style: const TextStyle(
                    color: Colors.white,
                    fontSize: 12,
                    fontWeight: FontWeight.w600,
                  ),
                ),
                BfPillSegmentedControl<RemoteGestureMode>(
                  darkMode: true,
                  expand: false,
                  segments: const <BfPillSegment<RemoteGestureMode>>[
                    BfPillSegment<RemoteGestureMode>(
                      value: RemoteGestureMode.directTouch,
                      label: '直触',
                    ),
                    BfPillSegment<RemoteGestureMode>(
                      value: RemoteGestureMode.trackpad,
                      label: '触控板',
                    ),
                  ],
                  selected: _mode,
                  onChanged: (RemoteGestureMode next) {
                    setState(() {
                      _mode = next;
                      widget.controller?.setGestureMode(_mode);
                    });
                  },
                ),
                IconButton(
                  onPressed: () => _imeFocusNode.requestFocus(),
                  icon: const Icon(
                    Icons.keyboard_outlined,
                    color: Colors.white70,
                    size: 18,
                  ),
                  tooltip: '唤起软键盘',
                ),
                if (widget.onToggleFullscreen != null)
                  IconButton(
                    onPressed: widget.onToggleFullscreen,
                    icon: Icon(
                      widget.isFullscreen
                          ? Icons.fullscreen_exit_outlined
                          : Icons.fullscreen_outlined,
                      color: Colors.white70,
                      size: 18,
                    ),
                    tooltip: widget.isFullscreen ? '退出全屏' : '全屏展开',
                  ),
                FilledButton.icon(
                  key: const Key('remote_emergency_disconnect_btn'),
                  style: FilledButton.styleFrom(
                    backgroundColor: const Color(0xFFDC2626),
                  ),
                  onPressed: _killing
                      ? null
                      : () => _triggerEmergencyStop(handBack: false),
                  icon: const Icon(Icons.power_settings_new_outlined, size: 16),
                  label: const Text('结束'),
                ),
                if (widget.todoId != null)
                  FilledButton.icon(
                    key: const Key('remote_hand_back_btn'),
                    style: FilledButton.styleFrom(
                      backgroundColor: const Color(0xFF16A34A),
                    ),
                    onPressed: _killing
                        ? null
                        : () => _triggerEmergencyStop(handBack: true),
                    icon: const Icon(Icons.check_circle_outline, size: 16),
                    label: const Text('我完成了'),
                  ),
              ],
            ),
          ),
          Expanded(
            child: Stack(
              children: <Widget>[
                GestureDetector(
                  onScaleUpdate: (ScaleUpdateDetails details) {
                    if (details.pointerCount >= 2) {
                      setState(() {
                        _zoom = (widget.controller
                                ?.updateZoomScale(details.scale) ??
                            details.scale.clamp(
                              RemoteMediaController.minZoomScale,
                              RemoteMediaController.maxZoomScale,
                            ));
                      });
                    } else if (_mode == RemoteGestureMode.trackpad) {
                      widget.controller?.sendTrackpadDelta(
                        dx: details.focalPointDelta.dx,
                        dy: details.focalPointDelta.dy,
                        nowMs: DateTime.now().millisecondsSinceEpoch,
                      );
                    }
                  },
                  onLongPress: () {
                    widget.controller?.sendInputEvent(
                      <String, Object?>{'type': 'mouse_right_click'},
                    );
                  },
                  child: Center(
                    child: Column(
                      mainAxisSize: MainAxisSize.min,
                      children: <Widget>[
                        const Icon(
                          Icons.desktop_windows_outlined,
                          size: 48,
                          color: Colors.white54,
                        ),
                        const SizedBox(height: 8),
                        Text(
                          '远程桌面通道 :41689 就绪（${_mode == RemoteGestureMode.directTouch ? '直触模式' : '触控板 1.4x 模式'}）',
                          style: const TextStyle(
                            color: Colors.white70,
                            fontSize: 13,
                          ),
                        ),
                      ],
                    ),
                  ),
                ),
                // 1x1 zero-footprint hidden TextField with \u200B sentinel for CJK/Pinyin IME.
                Positioned(
                  left: 0,
                  bottom: 0,
                  width: 1,
                  height: 1,
                  child: Opacity(
                    opacity: 0.0,
                    child: TextField(
                      key: const Key('remote_ime_sentinel_field'),
                      controller: _imeController,
                      focusNode: _imeFocusNode,
                      onChanged: _handleImeChanged,
                    ),
                  ),
                ),
              ],
            ),
          ),
        ],
      ),
    );
  }
}
