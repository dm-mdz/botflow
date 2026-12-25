import 'dart:async';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';

import '../theme/bf_ui_primitives.dart';

/// Visual severity for unified non-blocking top floating toasts (`BF-707`).
enum BfToastKind { info, success, error }

OverlayEntry? _activeTopToastEntry;
VoidCallback? _activeTopToastDismiss;
int _topToastSeq = 0;

/// Dismisses any currently visible top floating toast immediately (idempotent).
void dismissBfTopToast() {
  final VoidCallback? dismiss = _activeTopToastDismiss;
  _activeTopToastDismiss = null;
  if (dismiss != null) {
    dismiss();
    return;
  }
  final OverlayEntry? entry = _activeTopToastEntry;
  _activeTopToastEntry = null;
  if (entry != null && entry.mounted) {
    entry.remove();
  }
}

/// Shows a non-blocking top floating pill toast in the root [Overlay] (`BF-707`),
/// never obstructing the bottom `ChatComposerBar` or keyboard.
/// - Default durations: `1400ms` (`info`/`success`), `2800ms` (`error`).
/// - Single active slot (new toast immediately replaces prior toast).
/// - Zero Emoji (`BfLinearIcon` only); timer owned & cancelled in banner state.
void showBfTopToast(
  BuildContext context,
  String message, {
  BfToastKind kind = BfToastKind.info,
  Duration? duration,
}) {
  final String text = message.trim();
  if (text.isEmpty) return;
  final OverlayState? overlay = Overlay.maybeOf(context, rootOverlay: true);
  if (overlay == null || !overlay.mounted) return;

  dismissBfTopToast();

  final Duration effectiveDuration = duration ??
      (kind == BfToastKind.error
          ? const Duration(milliseconds: 2800)
          : const Duration(milliseconds: 1400));
  final int seq = ++_topToastSeq;

  bool removed = false;
  late final OverlayEntry entry;
  void safeRemove() {
    if (removed) return;
    removed = true;
    if (identical(_activeTopToastEntry, entry)) {
      _activeTopToastEntry = null;
      _activeTopToastDismiss = null;
    }
    if (entry.mounted) {
      entry.remove();
    }
  }

  entry = OverlayEntry(
    builder: (BuildContext overlayCtx) => _BfTopToastBanner(
      key: ValueKey<int>(seq),
      seq: seq,
      message: text,
      kind: kind,
      duration: effectiveDuration,
      onDismissed: safeRemove,
    ),
  );
  _activeTopToastEntry = entry;
  _activeTopToastDismiss = safeRemove;
  overlay.insert(entry);
}

class _BfTopToastBanner extends StatefulWidget {
  const _BfTopToastBanner({
    super.key,
    required this.seq,
    required this.message,
    required this.kind,
    required this.duration,
    required this.onDismissed,
  });

  final int seq;
  final String message;
  final BfToastKind kind;
  final Duration duration;
  final VoidCallback onDismissed;

  @override
  State<_BfTopToastBanner> createState() => _BfTopToastBannerState();
}

class _BfTopToastBannerState extends State<_BfTopToastBanner>
    with SingleTickerProviderStateMixin {
  late final AnimationController _animCtrl;
  late final Animation<double> _fadeAnim;
  late final Animation<Offset> _slideAnim;
  Timer? _dismissTimer;
  bool _dismissed = false;

  @override
  void initState() {
    super.initState();
    _animCtrl = AnimationController(
      vsync: this,
      duration: const Duration(milliseconds: 160),
    );
    _fadeAnim = CurvedAnimation(parent: _animCtrl, curve: Curves.easeOutCubic);
    _slideAnim = Tween<Offset>(
      begin: const Offset(0, -0.25),
      end: Offset.zero,
    ).animate(CurvedAnimation(parent: _animCtrl, curve: Curves.easeOutCubic));
    _animCtrl.forward();
    _dismissTimer = Timer(widget.duration, _dismiss);
  }

  void _dismiss() {
    if (_dismissed) return;
    _dismissed = true;
    _dismissTimer?.cancel();
    _dismissTimer = null;
    widget.onDismissed();
  }

  @override
  void dispose() {
    _dismissTimer?.cancel();
    _dismissTimer = null;
    _animCtrl.dispose();
    super.dispose();
  }

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final double topPad = MediaQuery.paddingOf(context).top;
    final Color fg = BfPalette.textPrimary(isDark);
    final ({BfIconKind icon, Color accent}) meta = switch (widget.kind) {
      BfToastKind.success => (icon: BfIconKind.check, accent: BfPalette.emeraldBright),
      BfToastKind.error => (icon: BfIconKind.alertCircle, accent: BfPalette.rose),
      BfToastKind.info => (icon: BfIconKind.bell, accent: BfPalette.sky),
    };

    return Positioned(
      top: topPad + 8,
      left: 16,
      right: 16,
      child: Align(
        alignment: Alignment.topCenter,
        child: FadeTransition(
          opacity: _fadeAnim,
          child: SlideTransition(
            position: _slideAnim,
            child: Dismissible(
              key: ValueKey<String>('bf_top_toast_dismiss_${widget.seq}'),
              direction: DismissDirection.up,
              onDismissed: (_) => _dismiss(),
              child: Material(
                type: MaterialType.transparency,
                child: GestureDetector(
                  key: const Key('bf_top_toast'),
                  behavior: HitTestBehavior.opaque,
                  onTap: _dismiss,
                  child: ConstrainedBox(
                    constraints: const BoxConstraints(maxWidth: 360),
                    child: Container(
                      padding: const EdgeInsets.symmetric(
                        horizontal: 13,
                        vertical: 9,
                      ),
                      decoration: BoxDecoration(
                        color: BfPalette.cardElevated(isDark),
                        borderRadius: BorderRadius.circular(14),
                        border: Border.all(
                          color: widget.kind == BfToastKind.error
                              ? BfPalette.rose.withValues(alpha: 0.45)
                              : BfPalette.border(isDark),
                        ),
                        boxShadow: <BoxShadow>[
                          BoxShadow(
                            color: Colors.black.withValues(alpha: isDark ? 0.32 : 0.10),
                            blurRadius: 14,
                            offset: const Offset(0, 4),
                          ),
                        ],
                      ),
                      child: Row(
                        mainAxisSize: MainAxisSize.min,
                        children: <Widget>[
                          BfLinearIcon(meta.icon, size: 15, color: meta.accent),
                          const SizedBox(width: 8),
                          Flexible(
                            child: Text(
                              widget.message,
                              maxLines: 2,
                              overflow: TextOverflow.ellipsis,
                              style: TextStyle(
                                fontSize: 12.5,
                                fontWeight: FontWeight.w600,
                                color: fg,
                              ),
                            ),
                          ),
                        ],
                      ),
                    ),
                  ),
                ),
              ),
            ),
          ),
        ),
      ),
    );
  }
}
