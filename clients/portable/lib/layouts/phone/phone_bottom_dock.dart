// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../../shared/state/app_providers.dart';
import '../../shared/state/presence_state.dart';
import '../../shared/state/workspace_state.dart';
import '../../shared/theme/bf_ui_primitives.dart';
import '../../shared/widgets/blackhole_portal_widget.dart';
import '../../shared/widgets/plush_status_badge.dart';
import 'phone_metrics.dart';

/// Floating 2+1+2 Rounded Pill Capsule Bottom Dock (v2.1 shell + pure solid surface):
///   `0:Bot | 1:审批(红点) | 2:[正中66pt凸起16pt毛绒主控大Bot] | 3:资料 | 4:设备`
/// - Floating `borderRadius: 999` capsule with `horizontal: 14`, `bottom: 12` margin
///   and subtle shadow on pure solid opaque `BfPalette.card(isDark)` (zero BackdropFilter).
/// - Center 66pt Plush Bot (58pt on compact outer screens) floats cleanly with ZERO
///   outer selection border box and ZERO bottom underline bar, with spring press feedback & haptics:
///   1) Tap -> `HapticFeedback.lightImpact()`, switch to Tab 2 or re-tap on Tab 2
///      invoking `onReselectMaster` (`BF-671`: opens `activeManagerBot` `dm_human` chat);
///   2) Horizontal swipe (`|dx|>=24` or `|vx|>=260`) -> `HapticFeedback.mediumImpact()`,
///      switches active project via Blackhole portal;
///   3) Long press -> `HapticFeedback.mediumImpact()`, opens `PhoneVoiceCommandSheet`.
class PhoneFloatingBottomDock extends ConsumerStatefulWidget {
  const PhoneFloatingBottomDock({
    super.key,
    required this.selectedIndex,
    required this.onSelectTab,
    required this.todoCount,
    this.onReselectMaster,
    this.onLongPressManager,
    this.onSwipeProjectDelta,
  });

  final int selectedIndex;
  final ValueChanged<int> onSelectTab;
  final int todoCount;
  final VoidCallback? onReselectMaster;
  final VoidCallback? onLongPressManager;
  final ValueChanged<int>? onSwipeProjectDelta;

  @override
  ConsumerState<PhoneFloatingBottomDock> createState() =>
      _PhoneFloatingBottomDockState();
}

class _PhoneFloatingBottomDockState
    extends ConsumerState<PhoneFloatingBottomDock> {
  bool _centerPressed = false;

  void _setCenterPressed(bool next) {
    if (_centerPressed != next) {
      setState(() => _centerPressed = next);
    }
  }

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final WorkspaceState workspace = ref.watch(workspaceProvider);
    final BotItem? managerBot = workspace.activeManagerBot;
    final BotStatusDisplay? managerStatus = managerBot != null
        ? ref.watch(botStatusDisplayProvider(managerBot.id))
        : null;
    final bool isManagerBusy = managerStatus?.isBusy ?? false;
    final bool isCenterSelected = widget.selectedIndex == 2;

    final Color statusDotColor = managerStatus != null
        ? plushStatusColor(managerStatus.status, isDark)
        : BfPalette.statusDot(
            isBusy: isManagerBusy,
            isPaused: managerBot?.paused ?? false,
            isDark: isDark,
          );

    final Size screenSize = MediaQuery.sizeOf(context);
    final bool isCompactOuter = isCompactOuterPhone(screenSize);
    final bool isNarrowOuter = screenSize.width < 360.0;
    final double capsuleHeight = isCompactOuter ? 54 : 60;
    final double protrude = isNarrowOuter ? 14 : 16;
    final double centerDiameter = isNarrowOuter ? 58 : 66;
    final double portalSize = isNarrowOuter ? 54 : 62;
    final double centerGapWidth = isNarrowOuter ? 68 : 76;
    final double totalHeight = capsuleHeight + protrude;

    void handleMasterTap() {
      HapticFeedback.lightImpact();
      if (widget.selectedIndex == 2) {
        widget.onReselectMaster?.call();
      } else {
        widget.onSelectTab(2);
      }
    }

    void handleMasterLongPress() {
      HapticFeedback.mediumImpact();
      widget.onLongPressManager?.call();
    }

    return SafeArea(
      key: const Key('bottom_dock_bar'),
      top: false,
      minimum: EdgeInsets.only(bottom: isCompactOuter ? 6 : 12),
      child: Padding(
        padding: const EdgeInsets.symmetric(horizontal: 14),
        child: SizedBox(
          height: totalHeight,
          child: Stack(
            clipBehavior: Clip.none,
            alignment: Alignment.bottomCenter,
            children: <Widget>[
              // Floating pure-solid rounded pill capsule (v2.1 shell, 0 BackdropFilter)
              Positioned(
                left: 0,
                right: 0,
                bottom: 0,
                height: capsuleHeight,
                child: Container(
                  key: const Key('bottom_dock_capsule'),
                  padding:
                      const EdgeInsets.symmetric(horizontal: 6, vertical: 5),
                  decoration: BoxDecoration(
                    color: BfPalette.card(isDark),
                    borderRadius: BorderRadius.circular(999),
                    border: Border.all(color: BfPalette.border(isDark)),
                    boxShadow: <BoxShadow>[
                      BoxShadow(
                        color: Colors.black.withValues(
                          alpha: isDark ? 0.42 : 0.10,
                        ),
                        blurRadius: 20,
                        offset: const Offset(0, 8),
                      ),
                    ],
                  ),
                  child: Row(
                    children: <Widget>[
                      _buildSlot(
                        index: 0,
                        itemKey: const Key('nav_bots'),
                        icon: BfIconKind.bot,
                        label: 'Bot',
                        isDark: isDark,
                      ),
                      _buildSlot(
                        index: 1,
                        itemKey: const Key('nav_approvals'),
                        icon: BfIconKind.shield,
                        label: '审批',
                        isDark: isDark,
                        badgeCount: widget.todoCount,
                      ),
                      SizedBox(width: centerGapWidth),
                      _buildSlot(
                        index: 3,
                        itemKey: const Key('nav_library'),
                        icon: BfIconKind.folder,
                        label: '资料',
                        isDark: isDark,
                      ),
                      _buildSlot(
                        index: 4,
                        itemKey: const Key('nav_me_devices'),
                        icon: BfIconKind.devices,
                        label: '设备',
                        isDark: isDark,
                      ),
                    ],
                  ),
                ),
              ),

              // Center raised 66pt (58pt compact) borderless plush Master Bot protruding above capsule
              Positioned(
                top: 0,
                child: Listener(
                  key: const Key('nav_manager_bot'),
                  onPointerDown: (_) => _setCenterPressed(true),
                  onPointerUp: (_) => _setCenterPressed(false),
                  onPointerCancel: (_) => _setCenterPressed(false),
                  child: TweenAnimationBuilder<double>(
                    tween: Tween<double>(end: _centerPressed ? 1.0 : 0.0),
                    duration: const Duration(milliseconds: 110),
                    curve: Curves.easeOutCubic,
                    builder: (BuildContext context, double pressT, Widget? child) {
                      final double sx = 1.0 + 0.09 * pressT;
                      final double sy = 1.0 - 0.13 * pressT;
                      final double dy = 2.4 * pressT;
                      return Transform(
                        alignment: Alignment.bottomCenter,
                        transform: Matrix4.identity()
                          ..translateByDouble(0.0, dy, 0.0, 1.0)
                          ..scaleByDouble(sx, sy, 1.0, 1.0),
                        child: child,
                      );
                    },
                    child: Stack(
                      clipBehavior: Clip.none,
                      alignment: Alignment.center,
                      children: <Widget>[
                        SizedBox(
                          key: const Key('nav_manager_bot_circle'),
                          width: centerDiameter,
                          height: centerDiameter,
                          child: Center(
                            child: BlackholePortalWidget(
                              size: portalSize,
                              active: isCenterSelected,
                              showBorderRing: false,
                              onTap: handleMasterTap,
                              onLongPress: handleMasterLongPress,
                              onSwipeProjectDelta: widget.onSwipeProjectDelta,
                            ),
                          ),
                        ),
                        Positioned(
                          right: 2,
                          bottom: 2,
                          child: IgnorePointer(
                            child: Container(
                              key: const Key('nav_manager_bot_status_dot'),
                              width: 13,
                              height: 13,
                              decoration: BoxDecoration(
                                color: statusDotColor,
                                shape: BoxShape.circle,
                                border: Border.all(
                                  color: BfPalette.card(isDark),
                                  width: 2.0,
                                ),
                              ),
                            ),
                          ),
                        ),
                      ],
                    ),
                  ),
                ),
              ),
            ],
          ),
        ),
      ),
    );
  }

  Widget _buildSlot({
    required int index,
    required Key itemKey,
    required BfIconKind icon,
    required String label,
    required bool isDark,
    int badgeCount = 0,
  }) {
    final bool selected = widget.selectedIndex == index;
    final Color fg = selected
        ? BfPalette.textPrimary(isDark)
        : BfPalette.textSecondary(isDark);
    return Expanded(
      child: GestureDetector(
        key: itemKey,
        behavior: HitTestBehavior.opaque,
        onTap: () {
          HapticFeedback.selectionClick();
          widget.onSelectTab(index);
        },
        child: AnimatedContainer(
          duration: const Duration(milliseconds: 150),
          curve: Curves.easeOutCubic,
          height: 48,
          decoration: BoxDecoration(
            color: selected ? BfPalette.cardSubtle(isDark) : Colors.transparent,
            borderRadius: BorderRadius.circular(999),
          ),
          child: Column(
            mainAxisAlignment: MainAxisAlignment.center,
            children: <Widget>[
              Stack(
                clipBehavior: Clip.none,
                children: <Widget>[
                  BfLinearIcon(
                    icon,
                    size: 18,
                    color: fg,
                    strokeWidth: selected ? 2.0 : 1.65,
                  ),
                  if (badgeCount > 0)
                    Positioned(
                      right: -10,
                      top: -5,
                      child: Container(
                        key: const Key('nav_approvals_badge'),
                        padding: const EdgeInsets.symmetric(
                          horizontal: 4.5,
                          vertical: 1,
                        ),
                        decoration: BoxDecoration(
                          color: BfPalette.rose,
                          borderRadius: BorderRadius.circular(999),
                        ),
                        child: Text(
                          badgeCount > 99 ? '99+' : '$badgeCount',
                          style: const TextStyle(
                            fontSize: 9.5,
                            fontWeight: FontWeight.w700,
                            color: Colors.white,
                          ),
                        ),
                      ),
                    ),
                ],
              ),
              const SizedBox(height: 2),
              Text(
                label,
                maxLines: 1,
                overflow: TextOverflow.ellipsis,
                style: TextStyle(
                  fontSize: 10.5,
                  fontWeight: selected ? FontWeight.w700 : FontWeight.w500,
                  color: fg,
                ),
              ),
            ],
          ),
        ),
      ),
    );
  }
}
