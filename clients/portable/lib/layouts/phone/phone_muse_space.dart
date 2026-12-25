// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../../shared/proto/gen/vendors.gen.dart';
import '../../shared/state/app_providers.dart';
import '../../shared/state/cluster_state.dart';
import '../../shared/state/workspace_state.dart';
import '../../shared/theme/bf_ui_primitives.dart';
import '../../shared/widgets/approval_library_widgets.dart';
import '../../shared/widgets/bf_top_toast.dart';
import '../../shared/widgets/bot_devices_dual_section.dart';
import '../../shared/widgets/plush_avatar.dart';
import '../../shared/widgets/plush_editor_sheet.dart';
import '../bot_dynamic_memory_view.dart';

export 'phone_fullscreen_chat_view.dart';

/// Full-screen phone Bot Private Space (Muse Detail, solid `BF-616` styling):
/// - Top bar: left circular `X` close + right circular Share button
/// - Centered 96pt plush hero (80pt avatar) with 28pt bottom-right edit pencil
/// - 22pt bold Bot name + zap status line
/// - 3-segment inverted pill control: `动态 | 电脑 | 资料库`
class PhoneMuseSpaceScreen extends ConsumerStatefulWidget {
  const PhoneMuseSpaceScreen({
    super.key,
    required this.botId,
    required this.onBack,
    required this.onOpenRemoteForNode,
    this.initialSegment = 0,
  });

  final int botId;
  final VoidCallback onBack;
  final ValueChanged<ClusterNode> onOpenRemoteForNode;
  final int initialSegment;

  @override
  ConsumerState<PhoneMuseSpaceScreen> createState() =>
      _PhoneMuseSpaceScreenState();
}

class _PhoneMuseSpaceScreenState extends ConsumerState<PhoneMuseSpaceScreen> {
  late int _segment;

  @override
  void initState() {
    super.initState();
    _segment = widget.initialSegment;
  }

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final WorkspaceState workspace = ref.watch(workspaceProvider);
    final List<VendorSpec> catalogVendors =
        ref.watch(liveCatalogVendorsProvider);
    final BotItem? bot =
        workspace.botById(widget.botId) ?? workspace.retiredBotById(widget.botId);
    final bool isBusy = ref.watch(presenceProvider.select((s) => s.isBotBusy(widget.botId)));
    final String botVendorLabel = bot == null
        ? ''
        : ModelTierSelectionHelper.vendorSpecFor(
            bot.vendorId,
            catalogVendors: catalogVendors,
          ).shortLabel;
    final String botModelPill = bot == null
        ? ''
        : formatComposerModelPill(
            bot.vendorId,
            bot.modelId,
            bot.reasoningTier,
            catalogVendors: catalogVendors,
            serviceTier: bot.serviceTier,
          );

    return Scaffold(
      key: const Key('phone_bot_space_screen'),
      backgroundColor: BfPalette.bg(isDark),
      body: SafeArea(
        child: Column(
          children: <Widget>[
            Padding(
              padding: const EdgeInsets.fromLTRB(14, 8, 14, 0),
              child: Row(
                children: <Widget>[
                  BfGlassCircleButton(
                    key: const Key('muse_space_back_btn'),
                    darkMode: isDark,
                    tooltip: '关闭',
                    onTap: widget.onBack,
                    child: BfLinearIcon(
                      BfIconKind.close,
                      size: 17,
                      color: primaryFg,
                    ),
                  ),
                  const Spacer(),
                  BfGlassCircleButton(
                    key: const Key('muse_share_btn'),
                    darkMode: isDark,
                    tooltip: '分享 Bot 摘要',
                    onTap: () async {
                      final String summary = bot == null
                          ? 'BotFlow Bot'
                          : '${bot.name} ($botVendorLabel · $botModelPill)';
                      await Clipboard.setData(ClipboardData(text: summary));
                      if (context.mounted) {
                        showBfTopToast(context, '已复制 Bot 信息', kind: BfToastKind.success);
                      }
                    },
                    child: BfLinearIcon(
                      BfIconKind.share,
                      size: 16.5,
                      color: primaryFg,
                    ),
                  ),
                ],
              ),
            ),
            Padding(
              padding: const EdgeInsets.fromLTRB(20, 4, 20, 12),
              child: Column(
                mainAxisSize: MainAxisSize.min,
                children: <Widget>[
                  Stack(
                    clipBehavior: Clip.none,
                    children: <Widget>[
                      Container(
                        key: const Key('muse_hero_avatar'),
                        width: 96,
                        height: 96,
                        decoration: BoxDecoration(
                          color: BfPalette.card(isDark),
                          shape: BoxShape.circle,
                          border: Border.all(color: BfPalette.border(isDark)),
                        ),
                        alignment: Alignment.center,
                        child: PlushAvatar(
                          accentColor: bot != null
                              ? Color(bot.accentColorValue)
                              : BfPalette.sky,
                          label: bot?.name ?? 'Bot',
                          avatarJson: bot?.avatarJson ?? '',
                          bot: bot,
                          isBusy: isBusy,
                          isManager: bot?.isManager ?? false,
                          interactive: true,
                          size: 80,
                        ),
                      ),
                      if (bot != null)
                        Positioned(
                          right: 0,
                          bottom: 0,
                          child: GestureDetector(
                            key: const Key('muse_edit_bot_btn'),
                            onTap: () => PlushEditorSheet.show(
                              context,
                              existingBot: bot,
                            ),
                            child: Container(
                              width: 28,
                              height: 28,
                              decoration: BoxDecoration(
                                color: BfPalette.card(isDark),
                                shape: BoxShape.circle,
                                border: Border.all(
                                  color: BfPalette.border(isDark),
                                ),
                              ),
                              alignment: Alignment.center,
                              child: BfLinearIcon(
                                BfIconKind.pencil,
                                size: 13.5,
                                color: primaryFg,
                              ),
                            ),
                          ),
                        ),
                    ],
                  ),
                  const SizedBox(height: 10),
                  Text(
                    bot?.name ?? 'Bot',
                    key: const Key('muse_hero_name'),
                    maxLines: 1,
                    overflow: TextOverflow.ellipsis,
                    style: TextStyle(
                      fontSize: 22,
                      fontWeight: FontWeight.w700,
                      letterSpacing: -0.3,
                      color: primaryFg,
                    ),
                  ),
                  const SizedBox(height: 4),
                  Row(
                    mainAxisSize: MainAxisSize.min,
                    children: <Widget>[
                      BfLinearIcon(
                        BfIconKind.zap,
                        size: 13,
                        color: BfPalette.statusDot(
                          isBusy: isBusy,
                          isPaused: bot?.paused ?? false,
                          isDark: isDark,
                        ),
                      ),
                      const SizedBox(width: 5),
                      Flexible(
                        child: Text(
                          bot != null
                              ? '${isBusy ? '运行中' : (bot.paused ? '已暂停' : '空闲')} · $botVendorLabel · $botModelPill'
                              : (isBusy ? '运行中' : '空闲'),
                          maxLines: 1,
                          overflow: TextOverflow.ellipsis,
                          style: TextStyle(fontSize: 12, color: secondaryFg),
                        ),
                      ),
                    ],
                  ),
                ],
              ),
            ),
            Padding(
              padding: const EdgeInsets.fromLTRB(20, 0, 20, 10),
              child: BfPillSegmentedControl<int>(
                key: const Key('muse_segment_control'),
                selected: _segment,
                invertedActive: true,
                segments: const <BfPillSegment<int>>[
                  BfPillSegment<int>(
                    value: 0,
                    label: '动态',
                    icon: BfIconKind.activity,
                    itemKey: Key('muse_seg_dynamic'),
                  ),
                  BfPillSegment<int>(
                    value: 1,
                    label: '电脑',
                    icon: BfIconKind.remoteScreen,
                    itemKey: Key('muse_seg_computer'),
                  ),
                  BfPillSegment<int>(
                    value: 2,
                    label: '资料库',
                    icon: BfIconKind.folder,
                    itemKey: Key('muse_seg_library'),
                  ),
                ],
                onChanged: (int next) => setState(() => _segment = next),
              ),
            ),
            Expanded(
              child: IndexedStack(
                index: _segment,
                children: <Widget>[
                  BotDynamicMemoryView(bot: bot),
                  BotDevicesDualSection(
                    botId: widget.botId,
                    onOpenRemoteDesktop: widget.onOpenRemoteForNode,
                  ),
                  LibraryExplorerView(botId: widget.botId),
                ],
              ),
            ),
          ],
        ),
      ),
    );
  }
}
