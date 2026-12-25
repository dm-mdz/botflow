import 'dart:async';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../../shared/state/account_state.dart';
import '../../shared/state/app_providers.dart';
import '../../shared/state/todos_tasks_state.dart';
import '../../shared/theme/bf_ui_primitives.dart';
import '../../shared/widgets/account_avatar.dart';
import '../../shared/widgets/app_version_update_card.dart';
import '../../shared/widgets/client_diag_card.dart';
import '../../shared/widgets/approval_library_widgets.dart';
import '../../shared/widgets/asr_settings_card.dart';
import '../../shared/widgets/drawer_subpages.dart';
import '../../shared/widgets/enroll_screen.dart';
import '../../shared/widgets/model_visibility_sheet.dart';

/// Pure-solid 80%-width left slide-out drawer (zero glassmorphism, zero BackdropFilter):
/// - Account header with avatar + online status dot
/// - Collapsed-by-default [QuotaAccordionCard]
/// - Grouped [BfSurfaceCard] settings & tool entries (ASR, Schedules, Usage,
///   MCP & Skills, Model Visibility, Password Vault, QR Pair)
/// - App version & update card
/// - Bottom persisted appearance switcher (`浅色 | 深色 | 自动`) bound to
///   [ThemeModeNotifier.setThemeMode].
class PhoneLeftDrawer extends ConsumerWidget {
  const PhoneLeftDrawer({
    super.key,
    required this.onOpenSubpage,
  });

  final void Function(String title, Widget body) onOpenSubpage;

  @override
  Widget build(BuildContext context, WidgetRef ref) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final ThemeMode mode = ref.watch(themeModeProvider);
    final int scheduleCount = ref.watch(
      tasksScheduleProvider.select((TasksScheduleState s) => s.schedules.length),
    );
    final AccountState acct = ref.watch(accountProvider);
    final bool asrEnabled = ref.watch(voiceAsrProvider).config.enabled;
    final double drawerWidth =
        (MediaQuery.sizeOf(context).width * 0.80).clamp(276.0, 360.0);

    return Drawer(
      key: const Key('left_drawer_panel'),
      width: drawerWidth,
      backgroundColor: BfPalette.bg(isDark),
      surfaceTintColor: Colors.transparent,
      elevation: 0,
      shape: const RoundedRectangleBorder(),
      child: SafeArea(
        child: Column(
          children: <Widget>[
            InkWell(
              key: const Key('drawer_account_header'),
              onTap: () => onOpenSubpage(
                '账号与连接管理',
                const EnrollScreen(),
              ),
              child: Padding(
                padding: const EdgeInsets.fromLTRB(14, 12, 14, 10),
                child: Row(
                  children: <Widget>[
                    Stack(
                      clipBehavior: Clip.none,
                      children: <Widget>[
                        AccountAvatar(
                          accountName: acct.accountName,
                          avatarJson: acct.avatarJson,
                          size: 44,
                          onTap: () => AccountAvatarEditorSheet.show(context),
                        ),
                        Positioned(
                          right: -1,
                          bottom: -1,
                          child: Container(
                            width: 12,
                            height: 12,
                            decoration: BoxDecoration(
                              color: acct.enrolled
                                  ? BfPalette.emeraldBright
                                  : BfPalette.amber,
                              shape: BoxShape.circle,
                              border: Border.all(
                                color: BfPalette.bg(isDark),
                                width: 2,
                              ),
                            ),
                          ),
                        ),
                      ],
                    ),
                    const SizedBox(width: 11),
                    Expanded(
                      child: Column(
                        crossAxisAlignment: CrossAxisAlignment.start,
                        children: <Widget>[
                          Text(
                            acct.accountName.isEmpty
                                ? '未登录账号'
                                : acct.accountName,
                            maxLines: 1,
                            overflow: TextOverflow.ellipsis,
                            style: TextStyle(
                              fontSize: 15,
                              fontWeight: FontWeight.w700,
                              color: primaryFg,
                            ),
                          ),
                          const SizedBox(height: 2),
                          Text(
                            acct.enrolled
                                ? (acct.primaryHost.isNotEmpty
                                    ? '已连接 · ${acct.primaryHost}'
                                    : '已连接主电脑')
                                : '点击登录或配对主电脑',
                            maxLines: 1,
                            overflow: TextOverflow.ellipsis,
                            style: TextStyle(fontSize: 11.5, color: secondaryFg),
                          ),
                        ],
                      ),
                    ),
                    BfLinearIcon(
                      BfIconKind.chevronRight,
                      size: 14.5,
                      color: secondaryFg,
                    ),
                  ],
                ),
              ),
            ),
            Divider(color: BfPalette.border(isDark), height: 1),
            Expanded(
              child: ListView(
                key: const Key('left_drawer_list'),
                padding: const EdgeInsets.fromLTRB(14, 10, 14, 12),
                children: <Widget>[
                  const QuotaAccordionCard(),
                  const SizedBox(height: 10),
                  Padding(
                    padding: const EdgeInsets.fromLTRB(4, 2, 4, 6),
                    child: Text(
                      '工作区与效率',
                      style: TextStyle(
                        fontSize: 11.5,
                        fontWeight: FontWeight.w600,
                        color: secondaryFg,
                      ),
                    ),
                  ),
                  BfSurfaceCard(
                    darkMode: isDark,
                    borderRadius: 16,
                    padding: EdgeInsets.zero,
                    child: Column(
                      children: <Widget>[
                        _DrawerRowTile(
                          key: const Key('drawer_asr_tile'),
                          icon: BfIconKind.mic,
                          title: '语音输入（ASR）',
                          subtitle: asrEnabled ? '已开启' : '未开启',
                          onTap: () => onOpenSubpage(
                            '通用 · 语音输入（ASR）',
                            ListView(
                              padding: const EdgeInsets.all(14),
                              children: const <Widget>[AsrSettingsCard()],
                            ),
                          ),
                        ),
                        Divider(color: BfPalette.border(isDark), height: 1),
                        _DrawerRowTile(
                          key: const Key('drawer_schedules_tile'),
                          icon: BfIconKind.clock,
                          title: '定时任务（$scheduleCount）',
                          onTap: () =>
                              onOpenSubpage('定时任务', const SchedulesSubView()),
                        ),
                        Divider(color: BfPalette.border(isDark), height: 1),
                        _DrawerRowTile(
                          key: const Key('drawer_usage_tile'),
                          icon: BfIconKind.barChart,
                          title: '用量统计与趋势',
                          onTap: () => onOpenSubpage(
                            '用量统计与趋势',
                            const UsageTrendSubView(),
                          ),
                        ),
                        Divider(color: BfPalette.border(isDark), height: 1),
                        _DrawerRowTile(
                          key: const Key('drawer_mcp_skills_tile'),
                          icon: BfIconKind.layers,
                          title: 'MCP 与技能',
                          onTap: () => onOpenSubpage(
                            'MCP 与技能',
                            const ToolsMcpSkillsView(),
                          ),
                        ),
                        Divider(color: BfPalette.border(isDark), height: 1),
                        _DrawerRowTile(
                          key: const Key('drawer_model_visibility_tile'),
                          icon: BfIconKind.sliders,
                          title: '模型可见性管理',
                          onTap: () => onOpenSubpage(
                            'Bot 模型与权限',
                            const ModelVisibilitySheet(),
                          ),
                        ),
                      ],
                    ),
                  ),
                  const SizedBox(height: 12),
                  Padding(
                    padding: const EdgeInsets.fromLTRB(4, 2, 4, 6),
                    child: Text(
                      '安全与连接',
                      style: TextStyle(
                        fontSize: 11.5,
                        fontWeight: FontWeight.w600,
                        color: secondaryFg,
                      ),
                    ),
                  ),
                  BfSurfaceCard(
                    darkMode: isDark,
                    borderRadius: 16,
                    padding: EdgeInsets.zero,
                    child: Column(
                      children: <Widget>[
                        _DrawerRowTile(
                          key: const Key('drawer_vault_tile'),
                          icon: BfIconKind.lock,
                          title: '密码保险箱',
                          onTap: () =>
                              onOpenSubpage('密码保险箱', const VaultSubView()),
                        ),
                        Divider(color: BfPalette.border(isDark), height: 1),
                        _DrawerRowTile(
                          key: const Key('drawer_enroll_tile'),
                          icon: BfIconKind.qrCode,
                          title: '扫码配对与集群入网',
                          subtitle: acct.enrolled ? '已连接主电脑' : '未连接',
                          onTap: () => onOpenSubpage(
                            '扫码配对与集群入网',
                            const EnrollScreen(),
                          ),
                        ),
                      ],
                    ),
                  ),
                  const SizedBox(height: 12),
                  const ClientDiagCard(),
                  const SizedBox(height: 12),
                  const AppVersionUpdateCard(),
                ],
              ),
            ),
            Divider(color: BfPalette.border(isDark), height: 1),
            Padding(
              padding: const EdgeInsets.fromLTRB(14, 10, 14, 12),
              child: BfPillSegmentedControl<ThemeMode>(
                key: const Key('drawer_theme_pill_control'),
                selected: mode,
                invertedActive: true,
                segments: const <BfPillSegment<ThemeMode>>[
                  BfPillSegment<ThemeMode>(
                    value: ThemeMode.light,
                    label: '浅色',
                    icon: BfIconKind.sun,
                    itemKey: Key('theme_opt_light'),
                  ),
                  BfPillSegment<ThemeMode>(
                    value: ThemeMode.dark,
                    label: '深色',
                    icon: BfIconKind.moon,
                    itemKey: Key('theme_opt_dark'),
                  ),
                  BfPillSegment<ThemeMode>(
                    value: ThemeMode.system,
                    label: '自动',
                    icon: BfIconKind.sparkles,
                    itemKey: Key('theme_opt_system'),
                  ),
                ],
                onChanged: (ThemeMode next) {
                  HapticFeedback.selectionClick();
                  unawaited(
                    ref.read(themeModeProvider.notifier).setThemeMode(next),
                  );
                },
              ),
            ),
          ],
        ),
      ),
    );
  }
}

class _DrawerRowTile extends StatelessWidget {
  const _DrawerRowTile({
    super.key,
    required this.icon,
    required this.title,
    this.subtitle,
    required this.onTap,
  });

  final BfIconKind icon;
  final String title;
  final String? subtitle;
  final VoidCallback onTap;

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    return InkWell(
      onTap: onTap,
      child: Padding(
        padding: const EdgeInsets.symmetric(horizontal: 13, vertical: 11),
        child: Row(
          children: <Widget>[
            BfLinearIcon(icon, size: 16, color: primaryFg),
            const SizedBox(width: 10),
            Expanded(
              child: Column(
                crossAxisAlignment: CrossAxisAlignment.start,
                children: <Widget>[
                  Text(
                    title,
                    style: TextStyle(
                      fontSize: 13.5,
                      fontWeight: FontWeight.w500,
                      color: primaryFg,
                    ),
                  ),
                  if (subtitle != null && subtitle!.isNotEmpty)
                    Text(
                      subtitle!,
                      maxLines: 1,
                      overflow: TextOverflow.ellipsis,
                      style: TextStyle(fontSize: 11.5, color: secondaryFg),
                    ),
                ],
              ),
            ),
            BfLinearIcon(
              BfIconKind.chevronRight,
              size: 13.5,
              color: secondaryFg,
            ),
          ],
        ),
      ),
    );
  }
}
