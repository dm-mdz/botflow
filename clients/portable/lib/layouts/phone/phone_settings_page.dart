import 'dart:async';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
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
import 'phone_metrics.dart';

/// Standalone Settings page (`ARCH-PHONE-SETTINGS-SPLIT`):
/// Accessed directly from the top-right Settings button in `PhoneTopBar`
/// (completely separate from Bottom Dock Tab 4「设备」).
/// Houses Account & Connection, QuotaAccordionCard, Solid Theme switch,
/// ASR Voice Settings, Schedules, Usage Trends, MCP & Skills, Model Visibility,
/// Password Vault, QR Pairing, and Version Update.
class PhoneSettingsPage extends ConsumerWidget {
  const PhoneSettingsPage({super.key});

  void _openSubpage(BuildContext context, String title, Widget body) {
    Navigator.of(context).push<void>(
      MaterialPageRoute<void>(
        builder: (_) => Scaffold(
          appBar: AppBar(title: Text(title)),
          body: isAndroidPortablePlatform()
              ? SafeArea(top: false, child: body)
              : body,
        ),
      ),
    );
  }

  @override
  Widget build(BuildContext context, WidgetRef ref) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final ThemeMode mode = ref.watch(themeModeProvider);
    final SystemNoticeDisplayMode sysNoticeMode =
        ref.watch(systemNoticeModeProvider);
    final int scheduleCount = ref.watch(
      tasksScheduleProvider.select((TasksScheduleState s) => s.schedules.length),
    );
    final AccountState acct = ref.watch(accountProvider);

    final Widget settingsList = ListView(
      key: const Key('phone_settings_list'),
      padding: const EdgeInsets.fromLTRB(14, 10, 14, 32),
      children: <Widget>[
        // Account & primary computer card
        BfSurfaceCard(
          key: const Key('me_account_header'),
            darkMode: isDark,
            borderRadius: 16,
            padding: const EdgeInsets.all(14),
            onTap: () =>
                _openSubpage(context, '账号与连接管理', const EnrollScreen()),
            child: Row(
              children: <Widget>[
                Stack(
                  clipBehavior: Clip.none,
                  children: <Widget>[
                    AccountAvatar(
                      accountName: acct.accountName,
                      avatarJson: acct.avatarJson,
                      size: 46,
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
                            color: BfPalette.card(isDark),
                            width: 2,
                          ),
                        ),
                      ),
                    ),
                  ],
                ),
                const SizedBox(width: 12),
                Expanded(
                  child: Column(
                    crossAxisAlignment: CrossAxisAlignment.start,
                    children: <Widget>[
                      Text(
                        acct.accountName.isEmpty ? '未登录账号' : acct.accountName,
                        maxLines: 1,
                        overflow: TextOverflow.ellipsis,
                        style: TextStyle(
                          fontSize: 15.5,
                          fontWeight: FontWeight.w700,
                          color: primaryFg,
                        ),
                      ),
                      const SizedBox(height: 2),
                      Text(
                        acct.enrolled
                            ? (acct.primaryHost.isNotEmpty
                                ? '已连接主电脑 · ${acct.primaryHost}'
                                : '已连接主电脑')
                            : '点击扫码配对主电脑',
                        maxLines: 1,
                        overflow: TextOverflow.ellipsis,
                        style: TextStyle(fontSize: 12, color: secondaryFg),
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
          const SizedBox(height: 6),

          const QuotaAccordionCard(),
          const SizedBox(height: 8),

          // Solid theme appearance selector
          Padding(
            padding: const EdgeInsets.fromLTRB(4, 2, 4, 6),
            child: Text(
              '纯实色外观主题',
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
            padding: const EdgeInsets.all(10),
            child: BfPillSegmentedControl<ThemeMode>(
              key: const Key('me_theme_pill_control'),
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
                unawaited(
                  ref.read(themeModeProvider.notifier).setThemeMode(next),
                );
              },
            ),
          ),
          const SizedBox(height: 12),

          Padding(
            padding: const EdgeInsets.fromLTRB(4, 2, 4, 6),
            child: Text(
              '系统通知显示',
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
            padding: const EdgeInsets.all(10),
            child: Column(
              crossAxisAlignment: CrossAxisAlignment.start,
              children: <Widget>[
                BfPillSegmentedControl<SystemNoticeDisplayMode>(
                  key: const Key('settings_system_notice_mode'),
                  selected: sysNoticeMode,
                  invertedActive: true,
                  segments: const <BfPillSegment<SystemNoticeDisplayMode>>[
                    BfPillSegment<SystemNoticeDisplayMode>(
                      value: SystemNoticeDisplayMode.expand,
                      label: '展开',
                      icon: BfIconKind.expand,
                      itemKey: Key('sys_notice_opt_expand'),
                    ),
                    BfPillSegment<SystemNoticeDisplayMode>(
                      value: SystemNoticeDisplayMode.collapse,
                      label: '折叠',
                      icon: BfIconKind.list,
                      itemKey: Key('sys_notice_opt_collapse'),
                    ),
                    BfPillSegment<SystemNoticeDisplayMode>(
                      value: SystemNoticeDisplayMode.hide,
                      label: '隐藏',
                      icon: BfIconKind.eyeOff,
                      itemKey: Key('sys_notice_opt_hide'),
                    ),
                  ],
                  onChanged: (SystemNoticeDisplayMode next) {
                    unawaited(
                      ref.read(systemNoticeModeProvider.notifier).setMode(next),
                    );
                  },
                ),
                const SizedBox(height: 6),
                Padding(
                  padding: const EdgeInsets.symmetric(horizontal: 2),
                  child: Text(
                    '仅控普通系统通知；关键报错、熔断续跑与人工审批不受隐藏影响',
                    style: TextStyle(fontSize: 11, color: secondaryFg),
                  ),
                ),
              ],
            ),
          ),
          const SizedBox(height: 12),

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
                _SettingsRowTile(
                  key: const Key('me_asr_tile'),
                  icon: BfIconKind.mic,
                  title: '语音输入（ASR）',
                  subtitle: ref.watch(voiceAsrProvider).config.enabled
                      ? '已开启'
                      : '未开启',
                  onTap: () => _openSubpage(
                    context,
                    '通用 · 语音输入（ASR）',
                    ListView(
                      padding: const EdgeInsets.all(14),
                      children: const <Widget>[AsrSettingsCard()],
                    ),
                  ),
                ),
                Divider(color: BfPalette.border(isDark), height: 1),
                _SettingsRowTile(
                  key: const Key('me_schedules_tile'),
                  icon: BfIconKind.clock,
                  title: '定时任务（$scheduleCount）',
                  onTap: () =>
                      _openSubpage(context, '定时任务', const SchedulesSubView()),
                ),
                Divider(color: BfPalette.border(isDark), height: 1),
                _SettingsRowTile(
                  key: const Key('me_usage_tile'),
                  icon: BfIconKind.barChart,
                  title: '用量统计与趋势',
                  onTap: () => _openSubpage(
                    context,
                    '用量统计与趋势',
                    const UsageTrendSubView(),
                  ),
                ),
                Divider(color: BfPalette.border(isDark), height: 1),
                _SettingsRowTile(
                  key: const Key('me_mcp_skills_tile'),
                  icon: BfIconKind.layers,
                  title: 'MCP 与技能',
                  onTap: () => _openSubpage(
                    context,
                    'MCP 与技能',
                    const ToolsMcpSkillsView(),
                  ),
                ),
                Divider(color: BfPalette.border(isDark), height: 1),
                _SettingsRowTile(
                  key: const Key('me_model_visibility_tile'),
                  icon: BfIconKind.sliders,
                  title: '模型可见性管理',
                  onTap: () => _openSubpage(
                    context,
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
                _SettingsRowTile(
                  key: const Key('me_vault_tile'),
                  icon: BfIconKind.lock,
                  title: '密码保险箱',
                  onTap: () =>
                      _openSubpage(context, '密码保险箱', const VaultSubView()),
                ),
                Divider(color: BfPalette.border(isDark), height: 1),
                _SettingsRowTile(
                  key: const Key('me_enroll_tile'),
                  icon: BfIconKind.qrCode,
                  title: '扫码配对与集群入网',
                  subtitle: acct.enrolled ? '已连接主电脑' : '未连接',
                  onTap: () => _openSubpage(
                    context,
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
      );

    return Scaffold(
      key: const Key('phone_settings_page'),
      backgroundColor: BfPalette.bg(isDark),
      appBar: AppBar(
        title: const Text('设置'),
        backgroundColor: BfPalette.card(isDark),
        surfaceTintColor: Colors.transparent,
      ),
      body: isAndroidPortablePlatform()
          ? SafeArea(top: false, child: settingsList)
          : settingsList,
    );
  }
}

class _SettingsRowTile extends StatelessWidget {
  const _SettingsRowTile({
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
