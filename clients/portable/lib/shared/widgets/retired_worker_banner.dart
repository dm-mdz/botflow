// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../state/app_providers.dart';
import '../state/workspace_state.dart';
import '../theme/bf_ui_primitives.dart';

/// Read-only archive banner for retired `BF-613` temporary workers with one-tap
/// wake action (`5936 chat.bot.worker.wake`). Copy & semantics 1:1 aligned with
/// Desktop `RetiredWorkerBanner.svelte`.
class RetiredWorkerBanner extends ConsumerStatefulWidget {
  const RetiredWorkerBanner({
    super.key,
    required this.worker,
    this.onWoken,
    this.onWakeOverride,
  });

  final BotItem worker;
  final ValueChanged<BotItem>? onWoken;

  /// Optional override used by isolated tests or custom callers.
  final Future<WorkerOpResult<BotItem>> Function(int botId)? onWakeOverride;

  static const String readOnlyCopy =
      '该临时分身已归档收缩，当前为只读回看模式（完整聊天记录已保留）';

  @override
  ConsumerState<RetiredWorkerBanner> createState() =>
      _RetiredWorkerBannerState();
}

class _RetiredWorkerBannerState extends ConsumerState<RetiredWorkerBanner> {
  bool _waking = false;
  String? _errorMsg;

  @override
  void didUpdateWidget(covariant RetiredWorkerBanner oldWidget) {
    super.didUpdateWidget(oldWidget);
    if (oldWidget.worker.id != widget.worker.id) {
      _waking = false;
      _errorMsg = null;
    }
  }

  Future<void> _handleWake() async {
    if (_waking) {
      return;
    }
    setState(() {
      _waking = true;
      _errorMsg = null;
    });
    try {
      final WorkerOpResult<BotItem> res = widget.onWakeOverride != null
          ? await widget.onWakeOverride!(widget.worker.id)
          : await ref
              .read(workspaceProvider.notifier)
              .wakeWorker(botId: widget.worker.id);
      if (!mounted) {
        return;
      }
      if (res.ok && res.data != null) {
        widget.onWoken?.call(res.data!);
      } else {
        setState(() {
          _errorMsg =
              res.message.trim().isNotEmpty ? res.message.trim() : '重新唤醒失败';
        });
      }
    } on Object {
      if (mounted) {
        setState(() => _errorMsg = '重新唤醒失败');
      }
    } finally {
      if (mounted) {
        setState(() => _waking = false);
      }
    }
  }

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final Color fgSecondary = BfPalette.textSecondary(isDark);
    final Color accent = BfPalette.brandOrange;

    return Container(
      key: const Key('chat_retired_worker_banner'),
      margin: const EdgeInsets.fromLTRB(12, 8, 12, 12),
      padding: const EdgeInsets.symmetric(horizontal: 14, vertical: 10),
      decoration: BoxDecoration(
        color: BfPalette.cardElevated(isDark),
        borderRadius: BorderRadius.circular(14),
        border: Border.all(color: BfPalette.border(isDark), width: 1),
      ),
      child: Column(
        mainAxisSize: MainAxisSize.min,
        crossAxisAlignment: CrossAxisAlignment.start,
        children: <Widget>[
          Row(
            children: <Widget>[
              BfLinearIcon(
                BfIconKind.layers,
                size: 15,
                color: BfPalette.textMuted(isDark),
              ),
              const SizedBox(width: 8),
              Expanded(
                child: Text(
                  RetiredWorkerBanner.readOnlyCopy,
                  style: TextStyle(
                    fontSize: 12.5,
                    color: fgSecondary,
                    height: 1.35,
                  ),
                ),
              ),
              const SizedBox(width: 10),
              GestureDetector(
                key: const Key('chat_retired_worker_wake_btn'),
                behavior: HitTestBehavior.opaque,
                onTap: _waking ? null : _handleWake,
                child: Container(
                  padding: const EdgeInsets.symmetric(
                    horizontal: 12,
                    vertical: 6,
                  ),
                  decoration: BoxDecoration(
                    color: BfPalette.card(isDark),
                    borderRadius: BorderRadius.circular(999),
                    border: Border.all(
                      color: _waking
                          ? BfPalette.border(isDark)
                          : accent,
                      width: 1,
                    ),
                  ),
                  child: Text(
                    _waking ? '处理中...' : '重新唤醒',
                    style: TextStyle(
                      fontSize: 12,
                      fontWeight: FontWeight.w600,
                      color: _waking ? BfPalette.textMuted(isDark) : accent,
                    ),
                  ),
                ),
              ),
            ],
          ),
          if (_errorMsg != null && _errorMsg!.isNotEmpty) ...<Widget>[
            const SizedBox(height: 6),
            Text(
              _errorMsg!,
              key: const Key('chat_retired_worker_error'),
              style: const TextStyle(
                fontSize: 11.5,
                color: BfPalette.rose,
              ),
            ),
          ],
        ],
      ),
    );
  }
}
