// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../../shared/state/app_providers.dart';
import '../../shared/state/cluster_state.dart';
import '../../shared/theme/bf_ui_primitives.dart';
import '../../shared/widgets/desktop_modal_frame.dart';

/// Two-step confirmation modal for manual cluster primary switch (`BF-661`):
/// - Strictly uses [BfDesktopModalFrame] (`r=16`, zero native M3 `AlertDialog`, zero Emoji).
/// - Routes to graceful `6407 dev.primary.handover` when current primary is online,
///   or forced `6406 dev.primary.promote({force: true})` when current primary is offline.
/// - Disambiguates `-209007`: offers one-tap escalation to forced takeover ONLY when
///   post-refresh confirms `canEscalateForce == true` (old primary offline, target online).
class PhonePrimarySwitchModal extends ConsumerStatefulWidget {
  const PhonePrimarySwitchModal({
    super.key,
    required this.targetNode,
    required this.initialForce,
  });

  final ClusterNode targetNode;
  final bool initialForce;

  static Future<PrimarySwitchResult?> show(
    BuildContext context, {
    required ClusterNode targetNode,
    required bool force,
  }) {
    return showDialog<PrimarySwitchResult>(
      context: context,
      barrierDismissible: true,
      builder: (_) => PhonePrimarySwitchModal(
        targetNode: targetNode,
        initialForce: force,
      ),
    );
  }

  @override
  ConsumerState<PhonePrimarySwitchModal> createState() =>
      _PhonePrimarySwitchModalState();
}

class _PhonePrimarySwitchModalState
    extends ConsumerState<PhonePrimarySwitchModal> {
  late bool _forceMode = widget.initialForce;
  bool _submitting = false;
  String? _errorText;
  bool _canEscalateForce = false;

  Future<void> _execute({required bool force}) async {
    if (_submitting) {
      return;
    }
    setState(() {
      _submitting = true;
      _errorText = null;
      _canEscalateForce = false;
      _forceMode = force;
    });
    final PrimarySwitchResult res = await ref
        .read(clusterProvider.notifier)
        .switchPrimaryDevice(
          targetDeviceId: widget.targetNode.deviceId,
          force: force,
        );
    if (!mounted) {
      return;
    }
    if (res.ok) {
      Navigator.of(context).pop(res);
      return;
    }
    setState(() {
      _submitting = false;
      _errorText = res.message;
      _canEscalateForce = res.canEscalateForce;
    });
  }

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final String name = widget.targetNode.displayName;
    final String title = _forceMode ? '强制接管设为主设备' : '切换集群主设备';
    final String bodyText = _forceMode
        ? '当前主设备已离线。确认将「$name」强制接管为新的集群主设备吗？旧主离线期间未同步的本地记录可能需要后续人工核对。'
        : '确认将「$name」设为新的集群主设备吗？系统将先排空活跃轮次并冲刷同步数据，完成后自动切换。';

    return BfDesktopModalFrame(
      key: const Key('phone_primary_switch_modal'),
      title: title,
      maxWidth: 420,
      onClose: _submitting ? null : () => Navigator.of(context).pop(),
      actions: <Widget>[
        BfModalButton.secondary(
          key: const Key('primary_switch_cancel_btn'),
          label: '取消',
          onPressed: _submitting ? null : () => Navigator.of(context).pop(),
        ),
        if (_canEscalateForce)
          BfModalButton.danger(
            key: const Key('primary_switch_escalate_force_btn'),
            label: _submitting ? '正在接管…' : '强制接管设为主设备',
            onPressed: _submitting ? null : () => _execute(force: true),
          )
        else if (_forceMode)
          BfModalButton.danger(
            key: const Key('primary_switch_confirm_btn'),
            label: _submitting ? '正在切换…' : '强制接管设为主设备',
            onPressed: _submitting ? null : () => _execute(force: true),
          )
        else
          BfModalButton.primary(
            key: const Key('primary_switch_confirm_btn'),
            label: _submitting ? '正在切换…' : '确认切换主设备',
            onPressed: _submitting ? null : () => _execute(force: false),
          ),
      ],
      child: Column(
        mainAxisSize: MainAxisSize.min,
        crossAxisAlignment: CrossAxisAlignment.stretch,
        children: <Widget>[
          Row(
            children: <Widget>[
              BfLinearIcon(
                _forceMode ? BfIconKind.alertCircle : BfIconKind.remoteScreen,
                size: 18,
                color: _forceMode ? BfPalette.rose : BfPalette.brandOrange,
              ),
              const SizedBox(width: 8),
              Expanded(
                child: Text(
                  '$name · ${widget.targetNode.osLabel}',
                  maxLines: 1,
                  overflow: TextOverflow.ellipsis,
                  style: TextStyle(
                    fontSize: 13.5,
                    fontWeight: FontWeight.w700,
                    color: primaryFg,
                  ),
                ),
              ),
            ],
          ),
          const SizedBox(height: 10),
          Text(
            bodyText,
            style: TextStyle(
              fontSize: 12.5,
              height: 1.5,
              color: secondaryFg,
            ),
          ),
          if (_errorText != null) ...<Widget>[
            const SizedBox(height: 12),
            Container(
              key: const Key('primary_switch_error_banner'),
              padding: const EdgeInsets.symmetric(horizontal: 10, vertical: 8),
              decoration: BoxDecoration(
                color: BfPalette.rose.withValues(alpha: 0.10),
                borderRadius: BorderRadius.circular(10),
                border: Border.all(
                  color: BfPalette.rose.withValues(alpha: 0.35),
                ),
              ),
              child: Text(
                _errorText!,
                style: const TextStyle(
                  fontSize: 12,
                  color: BfPalette.rose,
                  height: 1.4,
                ),
              ),
            ),
          ],
        ],
      ),
    );
  }
}
