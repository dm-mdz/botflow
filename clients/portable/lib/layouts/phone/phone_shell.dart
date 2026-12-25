import 'dart:async';
import 'dart:io';

// ignore: deprecated_member_use
import 'package:flutter/cupertino.dart';
// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../../shared/media/remote_media_controller.dart';
import '../../shared/state/app_providers.dart';
import '../../shared/state/chat_state.dart';
import '../../shared/state/cluster_state.dart';
import '../../shared/state/conv_unread_state.dart';
import '../../shared/state/todos_tasks_state.dart';
import '../../shared/state/workspace_state.dart';
import '../../shared/widgets/bf_top_toast.dart';
import '../../shared/theme/bf_ui_primitives.dart';
import '../../shared/widgets/approval_library_widgets.dart';
import '../../shared/widgets/asr_settings_card.dart';
import '../../shared/widgets/enroll_screen.dart';
import '../../shared/widgets/remote_desktop_canvas.dart';
import 'phone_approval_activity_tab.dart';
import 'phone_chrome.dart';
import 'phone_home_bots_tabs.dart';
import 'phone_metrics.dart';
import 'phone_muse_space.dart';
import 'phone_voice_command_sheet.dart';

/// Phone Shell (`BF-619` Option A + 1-Tap Left Settings Drawer):
/// - Pure-solid 80%-width `PhoneLeftDrawer` opened in 1 tap from top-left button.
/// - Solid 2+1+2 bottom bar in strict order:
///   `0:Bot | 1:审批(红点) | 2:[正中56pt毛绒主控大Bot(默认启动页)] | 3:资料 | 4:设备`
/// - Tab 4「设备」is strictly pure online cluster computers (zero app settings).
/// - Top 3s solid white cross-device alert toast (`BF-617`) driven by `crossDeviceAlertProvider`.
/// - Long-pressing center 56pt Bot opens `PhoneVoiceCommandSheet`.
class PhoneShell extends ConsumerStatefulWidget {
  const PhoneShell({super.key});

  @override
  ConsumerState<PhoneShell> createState() => _PhoneShellState();
}

class _PhoneShellState extends ConsumerState<PhoneShell>
    with SingleTickerProviderStateMixin {
  final GlobalKey<ScaffoldState> _scaffoldKey = GlobalKey<ScaffoldState>();
  final ScrollController _masterScrollController = ScrollController();
  late final AnimationController _botSpaceCtrl;
  late final CurvedAnimation _botSpaceCurve;
  late final Animation<Offset> _botSpaceSlide;
  late final Animation<double> _botSpaceFade;
  int? _botSpaceBotId;
  bool _botSpaceClosing = false;
  PhoneTopPopoverKind _activePopover = PhoneTopPopoverKind.none;
  Timer? _alertDismissTimer;

  @override
  void initState() {
    super.initState();
    _botSpaceCtrl = AnimationController(
      vsync: this,
      duration: const Duration(milliseconds: 300),
      reverseDuration: const Duration(milliseconds: 260),
    );
    _botSpaceCurve = CurvedAnimation(
      parent: _botSpaceCtrl,
      curve: const Cubic(0.22, 1.0, 0.36, 1.0),
      reverseCurve: const Cubic(0.4, 0.0, 1.0, 1.0),
    );
    _botSpaceSlide = Tween<Offset>(
      begin: const Offset(0, -1),
      end: Offset.zero,
    ).animate(_botSpaceCurve);
    _botSpaceFade = Tween<double>(begin: 0.88, end: 1.0).animate(_botSpaceCurve);
  }

  @override
  void dispose() {
    _alertDismissTimer?.cancel();
    _botSpaceCurve.dispose();
    _botSpaceCtrl.dispose();
    _masterScrollController.dispose();
    super.dispose();
  }

  void _openRemoteForNode(ClusterNode node, {String? todoId}) {
    startRemoteDesktopSession(
      ref,
      deviceId: node.deviceId,
      deviceName: node.displayName,
      todoId: todoId,
    );
  }

  void _openRemoteFromStream(ChatAppStreamData stream) {
    startRemoteDesktopSession(
      ref,
      deviceId: stream.deviceId,
      deviceName: stream.deviceName,
      todoId: stream.todoId,
    );
  }

  void _openConvFullScreen(int convId, {String? botDisplayName}) {
    ref.read(chatVisibilityGateProvider).setBotSpaceOpen(false);
    ref.read(workspaceProvider.notifier).selectConversation(convId);
    ref.read(chatProvider.notifier).selectConversation(convId);
    _botSpaceClosing = false;
    _botSpaceCtrl.value = 0.0;
    setState(() {
      _botSpaceBotId = null;
      _activePopover = PhoneTopPopoverKind.none;
    });
    ref.read(phoneFullScreenConvIdProvider.notifier).state = convId;
    syncForegroundPerspectiveVisibilityAndResume(
      ref,
      activeConvId: convId,
      botDisplayName: botDisplayName,
      forceLoadPrimaryHistory: true,
    );
  }

  bool _isPortraitPhone(BuildContext context) {
    final Size size = MediaQuery.sizeOf(context);
    return size.height >= size.width && size.shortestSide < 600;
  }

  void _closeFullScreenChat() {
    if (_botSpaceBotId != null || _botSpaceClosing) {
      return;
    }
    final ChatVisibilityGate gate = ref.read(chatVisibilityGateProvider);
    gate.setBotSpaceOpen(false);
    gate.setChatForegroundVisible(false);
    ref.read(phoneFullScreenConvIdProvider.notifier).state = null;
    ref.read(chatProvider.notifier).clearBackgroundStreamsExcept(0);
    ref.read(streamTimelineProvider.notifier).clearLiveConvsExcept(0);
  }

  void _openBotSpace(int botId) {
    FocusManager.instance.primaryFocus?.unfocus();
    ref.read(chatVisibilityGateProvider).setBotSpaceOpen(true);
    final int activeConvId = ref.read(phoneFullScreenConvIdProvider) ?? 0;
    ref.read(chatProvider.notifier).clearBackgroundStreamsExcept(activeConvId);
    ref.read(streamTimelineProvider.notifier).clearLiveConvsExcept(activeConvId);
    final bool portrait = _isPortraitPhone(context);
    final bool interruptingClose = _botSpaceBotId != null && _botSpaceClosing;
    setState(() {
      _botSpaceClosing = false;
      _botSpaceBotId = botId;
    });
    if (!portrait) {
      _botSpaceCtrl.value = 1.0;
    } else {
      unawaited(interruptingClose ? _botSpaceCtrl.forward() : _botSpaceCtrl.forward(from: 0.0));
    }
  }

  void _closeBotSpace() {
    if (_botSpaceBotId == null || _botSpaceClosing) {
      return;
    }
    ref.read(chatVisibilityGateProvider).setBotSpaceOpen(false);
    final int? fullScreenConvId = ref.read(phoneFullScreenConvIdProvider);
    if (fullScreenConvId != null && fullScreenConvId > 0) {
      syncForegroundPerspectiveVisibilityAndResume(
        ref,
        activeConvId: fullScreenConvId,
        forceLoadPrimaryHistory: true,
      );
    }
    if (!_isPortraitPhone(context)) {
      _botSpaceCtrl.value = 0.0;
      setState(() {
        _botSpaceBotId = null;
        _botSpaceClosing = false;
      });
      return;
    }
    setState(() => _botSpaceClosing = true);
    _botSpaceCtrl.reverse().whenCompleteOrCancel(() {
      if (mounted && _botSpaceClosing && _botSpaceCtrl.status == AnimationStatus.dismissed) {
        setState(() {
          _botSpaceBotId = null;
          _botSpaceClosing = false;
        });
      }
    });
  }

  Future<void> _openBotChatFullScreen(BotItem bot) async {
    final WorkspaceState ws = ref.read(workspaceProvider);
    if (bot.projId > 0 && ws.selectedProjectId != bot.projId) {
      ref.read(workspaceProvider.notifier).selectProject(bot.projId);
    }
    final int? cachedConvId = ws.findDirectConvIdForBot(bot);
    if (cachedConvId != null && cachedConvId > 0) {
      ref.read(workspaceProvider.notifier).selectBot(bot.id);
      _openConvFullScreen(cachedConvId, botDisplayName: bot.name);
      return;
    }
    try {
      final int resolvedConvId = await ref
          .read(workspaceProvider.notifier)
          .resolveOrEnsureDirectConvId(bot);
      if (!mounted) {
        return;
      }
      final ConversationItem? resolvedConv = ref.read(workspaceProvider).conversationById(resolvedConvId);
      if (resolvedConvId <= 0 || (resolvedConv != null && !resolvedConv.isHumanDirect)) {
        showBfTopToast(context, '未找到可用的私聊会话，请稍后重试', kind: BfToastKind.error);
        return;
      }
      ref.read(workspaceProvider.notifier).selectBot(bot.id);
      _openConvFullScreen(resolvedConvId, botDisplayName: bot.name);
    } on Object {
      if (!mounted) {
        return;
      }
      showBfTopToast(context, '会话同步失败，请稍后重试', kind: BfToastKind.error);
    }
  }

  void _openDrawer() {
    setState(() => _activePopover = PhoneTopPopoverKind.none);
    _scaffoldKey.currentState?.openDrawer();
  }

  void _switchTab(int next) {
    if (ref.read(phoneFullScreenConvIdProvider) != null) {
      _closeFullScreenChat();
    } else {
      ref.read(chatVisibilityGateProvider).setChatForegroundVisible(false);
    }
    if (next != 1 && ref.read(approvalMultiSelectProvider)) {
      ref.read(approvalMultiSelectProvider.notifier).state = false;
      ref.read(approvalsProvider.notifier).clearSelectedTodos();
    }
    setState(() => _activePopover = PhoneTopPopoverKind.none);
    ref.read(phoneTabIndexProvider.notifier).state = next;
  }

  void _handleReselectMaster() {
    final BotItem? mgr = ref.read(workspaceProvider).activeManagerBot;
    if (mgr != null) {
      unawaited(_openBotChatFullScreen(mgr));
      return;
    }
    _scrollMasterToTop();
  }

  void _scrollMasterToTop() {
    if (_masterScrollController.hasClients) {
      unawaited(
        _masterScrollController.animateTo(
          0,
          duration: const Duration(milliseconds: 220),
          curve: Curves.easeOutCubic,
        ),
      );
    }
  }

  void _handleSystemBack() {
    if (_scaffoldKey.currentState?.isDrawerOpen ?? false) {
      _scaffoldKey.currentState?.closeDrawer();
      return;
    }
    if (_activePopover != PhoneTopPopoverKind.none) {
      setState(() => _activePopover = PhoneTopPopoverKind.none);
      return;
    }
    if (_botSpaceBotId != null) {
      _closeBotSpace();
      return;
    }
    if (ref.read(phoneFullScreenConvIdProvider) != null) {
      _closeFullScreenChat();
      return;
    }
    if (ref.read(approvalMultiSelectProvider)) {
      ref.read(approvalMultiSelectProvider.notifier).state = false;
      ref.read(approvalsProvider.notifier).clearSelectedTodos();
      return;
    }
    if (ref.read(phoneTabIndexProvider) != 2) {
      _switchTab(2);
      return;
    }
    if (Platform.isAndroid) {
      unawaited(ref.read(lifecyclePrivacyChannelProvider).moveTaskToBack());
    }
  }

  void _openSubpage(BuildContext context, String title, Widget body) {
    Navigator.of(context).push<void>(
      CupertinoPageRoute<void>(
        builder: (_) => Scaffold(
          appBar: AppBar(title: Text(title)),
          body: isAndroidPortablePlatform()
              ? SafeArea(top: false, child: body)
              : body,
        ),
      ),
    );
  }

  void _openVoiceCommandSheet() {
    setState(() => _activePopover = PhoneTopPopoverKind.none);
    unawaited(
      PhoneVoiceCommandSheet.show(
        context,
        onSendToManager: (BotItem manager, String text) async {
          final int convId;
          try {
            convId = await ref
                .read(workspaceProvider.notifier)
                .resolveOrEnsureDirectConvId(manager);
          } on Object {
            if (mounted) {
              showBfTopToast(context, '会话同步失败，请稍后重试', kind: BfToastKind.error);
            }
            return;
          }
          await ref.read(chatProvider.notifier).sendMessage(
                convId: convId,
                text: text,
                vendorId: manager.vendorId,
                isBusy: ref.read(presenceProvider).isBotBusy(manager.id),
              );
          if (mounted) {
            _openConvFullScreen(convId, botDisplayName: manager.name);
          }
        },
        onOpenAsrSettings: () => _openSubpage(
          context,
          '通用 · 语音输入（ASR）',
          ListView(
            padding: const EdgeInsets.all(14),
            children: const <Widget>[AsrSettingsCard()],
          ),
        ),
      ),
    );
  }

  @override
  Widget build(BuildContext context) {
    ref.listen<CrossDeviceAlertEvent?>(
      crossDeviceAlertProvider,
      (CrossDeviceAlertEvent? prev, CrossDeviceAlertEvent? next) {
        _alertDismissTimer?.cancel();
        if (next != null) {
          _alertDismissTimer = Timer(const Duration(seconds: 3), () {
            if (mounted &&
                ref.read(crossDeviceAlertProvider)?.refId == next.refId) {
              ref.read(crossDeviceAlertProvider.notifier).state = null;
            }
          });
        }
      },
    );

    ref.watch(convUnreadProvider);
    final ActiveRemoteSession? remoteSession = ref.watch(activeRemoteSessionProvider);
    final RemoteMediaController? remoteController =
        ref.watch(activeRemoteMediaControllerProvider);
    if (remoteSession != null) {
      return Scaffold(
        key: const Key('phone_remote_fullscreen'),
        body: SafeArea(
          child: RemoteDesktopCanvas(
            deviceName: remoteSession.deviceName,
            todoId: remoteSession.todoId,
            controller: remoteController,
            isFullscreen: true,
            onDisconnectComplete: () => clearRemoteDesktopSession(ref),
          ),
        ),
      );
    }

    final WorkspaceState workspace = ref.watch(workspaceProvider);
    final BotItem? activeBot = workspace.activeBot;
    final int? fullScreenConvId = ref.watch(phoneFullScreenConvIdProvider);

    Widget wrapPop(Widget child) {
      return PopScope(
        canPop: false,
        onPopInvokedWithResult: (bool didPop, Object? _) {
          if (!didPop) {
            _handleSystemBack();
          }
        },
        child: child,
      );
    }

    final bool isDark = BfPalette.isDark(context);
    final int tabIdx = ref.watch(phoneTabIndexProvider);
    final bool approvalMultiSelect = ref.watch(approvalMultiSelectProvider);
    final ({int badgeCount, int selectedCount}) approvalCounts = ref.watch(
      approvalsProvider.select(
        (ApprovalsState s) => (
          badgeCount: s.pendingApprovalCount,
          selectedCount: s.selectedTodoIds.length,
        ),
      ),
    );
    final int approvalBadgeCount = approvalCounts.badgeCount;
    final CrossDeviceAlertEvent? crossAlert =
        ref.watch(crossDeviceAlertProvider);
    final ProjectItem? proj = workspace.activeProject;
    final String projectTitle = proj == null
        ? 'BotFlow'
        : (proj.archived ? '${proj.name}（已归档）' : proj.name);

    Widget activeScreen;
    if (fullScreenConvId != null &&
        (workspace.botForConversationId(fullScreenConvId) ?? activeBot) !=
            null) {
      final ConversationItem? conv =
          workspace.conversationById(fullScreenConvId);
      final BotItem bot =
          (workspace.botForConversationId(fullScreenConvId) ?? activeBot)!;
      activeScreen = KeyedSubtree(
        key: ValueKey<String>('phone_chat_$fullScreenConvId'),
        child: PhoneFullscreenChatView(
          bot: bot,
          convId: fullScreenConvId,
          conversation: conv,
          onBack: _closeFullScreenChat,
          onTapBotSpace: () => _openBotSpace(bot.id),
          onSelectConversation: (ConversationItem next) =>
              _openConvFullScreen(next.id),
          onOpenStreamRemote: _openRemoteFromStream,
        ),
      );
    } else {
      activeScreen = Scaffold(
        key: _scaffoldKey,
        backgroundColor: BfPalette.bg(isDark),
        drawer: PhoneLeftDrawer(
          onOpenSubpage: (String title, Widget body) {
            Navigator.of(context).pop();
            _openSubpage(context, title, body);
          },
        ),
        body: Stack(
          key: const Key('phone_shell_root'),
          children: <Widget>[
            Column(
              children: <Widget>[
                PhoneTopBar(
                  tabIndex: tabIdx,
                  projectTitle: projectTitle,
                  todoCount: approvalBadgeCount,
                  selectedTodoCount: approvalCounts.selectedCount,
                  approvalMultiSelect: approvalMultiSelect,
                  onOpenDrawer: _openDrawer,
                  onTapPrimaryStatus: () => _switchTab(4),
                  onToggleProjectPopover: () {
                    setState(() {
                      _activePopover =
                          _activePopover == PhoneTopPopoverKind.project
                              ? PhoneTopPopoverKind.none
                              : PhoneTopPopoverKind.project;
                    });
                  },
                  onTapBell: () {
                    setState(() => _activePopover = PhoneTopPopoverKind.none);
                    showPhoneRemindersSheet(
                      context,
                      ref,
                      onSwitchTab: _switchTab,
                    );
                  },
                  onToggleQuickAddPopover: () {
                    setState(() {
                      _activePopover =
                          _activePopover == PhoneTopPopoverKind.quickAdd
                              ? PhoneTopPopoverKind.none
                              : PhoneTopPopoverKind.quickAdd;
                    });
                  },
                  onToggleApprovalMultiSelect: () {
                    ref.read(approvalMultiSelectProvider.notifier).state = true;
                  },
                  onCancelApprovalMultiSelect: () {
                    ref.read(approvalMultiSelectProvider.notifier).state =
                        false;
                    ref.read(approvalsProvider.notifier).clearSelectedTodos();
                  },
                  onBatchApprove: () async {
                    final int count = await ref
                        .read(approvalsProvider.notifier)
                        .batchApproveSelected();
                    ref.read(approvalMultiSelectProvider.notifier).state =
                        false;
                    if (context.mounted) {
                      showBfTopToast(context, '已批量批准 $count 项常规审批', kind: BfToastKind.success);
                    }
                  },
                ),
                Expanded(
                  child: AnimatedSwitcher(
                    duration: const Duration(milliseconds: 180),
                    switchInCurve: Curves.easeOutCubic,
                    switchOutCurve: Curves.easeInCubic,
                    transitionBuilder:
                        (Widget child, Animation<double> animation) {
                      return FadeTransition(
                        opacity: animation,
                        child: SlideTransition(
                          position: Tween<Offset>(
                            begin: const Offset(0, 0.018),
                            end: Offset.zero,
                          ).animate(animation),
                          child: child,
                        ),
                      );
                    },
                    child: KeyedSubtree(
                      key: ValueKey<int>(tabIdx),
                      child: _buildTabBody(tabIdx, workspace),
                    ),
                  ),
                ),
              ],
            ),

            // Android-only OS-inset backdrop protecting gesture/3-button contrast
            if (isAndroidPortablePlatform() &&
                MediaQuery.paddingOf(context).bottom > 0)
              Positioned(
                left: 0,
                right: 0,
                bottom: 0,
                height: MediaQuery.paddingOf(context).bottom,
                child: ColoredBox(
                  key: const Key('phone_shell_nav_inset_backdrop'),
                  color: BfPalette.bg(isDark),
                ),
              ),

            // Solid 2+1+2 bottom bar with center 56pt protruding plush Master Bot
            Positioned(
              left: 0,
              right: 0,
              bottom: 0,
              child: PhoneFloatingBottomDock(
                selectedIndex: tabIdx,
                todoCount: approvalBadgeCount,
                onSelectTab: _switchTab,
                onReselectMaster: _handleReselectMaster,
                onLongPressManager: _openVoiceCommandSheet,
              ),
            ),

            // BF-617: Top 3s solid cross-device approval/decision toast
            if (crossAlert != null)
              Positioned(
                top: MediaQuery.paddingOf(context).top + 56,
                left: 14,
                right: 14,
                child: _PhoneCrossDeviceToast(
                  alert: crossAlert,
                  onHandle: () {
                    ref.read(crossDeviceAlertProvider.notifier).state = null;
                    _switchTab(1);
                  },
                  onDismiss: () {
                    ref.read(crossDeviceAlertProvider.notifier).state = null;
                  },
                ),
              ),

            // Topbar popovers (project switcher / quick-add menu)
            PhoneTopPopoverOverlay(
              kind: _activePopover,
              onDismiss: () =>
                  setState(() => _activePopover = PhoneTopPopoverKind.none),
              onOpenGroupChat: (ConversationItem conv) =>
                  _openConvFullScreen(conv.id),
              onOpenEnroll: () => _openSubpage(
                context,
                '扫码配对与集群入网',
                const EnrollScreen(),
              ),
            ),
          ],
        ),
      );
    }

    final bool portraitPhone = _isPortraitPhone(context);
    final Widget? botSpaceChild = _botSpaceBotId == null
        ? null
        : KeyedSubtree(
            key: ValueKey<String>('phone_space_$_botSpaceBotId'),
            child: PhoneMuseSpaceScreen(
              botId: _botSpaceBotId!,
              onBack: _closeBotSpace,
              onOpenRemoteForNode: _openRemoteForNode,
            ),
          );
    return wrapPop(
      Stack(
        fit: StackFit.expand,
        children: <Widget>[
          ExcludeFocus(
            excluding: _botSpaceBotId != null,
            child: IgnorePointer(
              ignoring: _botSpaceBotId != null && !_botSpaceClosing,
              child: AnimatedSwitcher(
                duration: const Duration(milliseconds: 200),
                switchInCurve: Curves.easeOutCubic,
                switchOutCurve: Curves.easeInCubic,
                transitionBuilder: (Widget child, Animation<double> animation) {
                  return FadeTransition(
                    opacity: animation,
                    child: SlideTransition(
                      position: Tween<Offset>(
                        begin: const Offset(0.05, 0),
                        end: Offset.zero,
                      ).animate(animation),
                      child: child,
                    ),
                  );
                },
                child: activeScreen,
              ),
            ),
          ),
          if (botSpaceChild != null && portraitPhone)
            Positioned.fill(
              child: ClipRect(
                key: const Key('phone_bot_space_overlay'),
                child: FadeTransition(
                  opacity: _botSpaceFade,
                  child: SlideTransition(
                    position: _botSpaceSlide,
                    child: AbsorbPointer(
                      absorbing: _botSpaceClosing,
                      child: botSpaceChild,
                    ),
                  ),
                ),
              ),
            )
          else if (botSpaceChild != null)
            Positioned.fill(child: botSpaceChild),
        ],
      ),
    );
  }

  Widget _buildTabBody(int tabIdx, WorkspaceState workspace) {
    switch (tabIdx) {
      case 0:
        return PhoneBotsTab(
          bottomPadding: androidDockScrollClearance(context, 112),
          onOpenBotChat: (BotItem bot) => unawaited(_openBotChatFullScreen(bot)),
          onOpenGroupChat: (ConversationItem conv) =>
              _openConvFullScreen(conv.id),
          onOpenBotSpace: (BotItem bot) => _openBotSpace(bot.id),
        );
      case 1:
        return PhoneApprovalActivityTab(
          bottomPadding: androidDockScrollClearance(context, 92),
          onEnterTakeover: (ApprovalTodoItem todo) {
            final ClusterNode? target = todo.targetDeviceId == null
                ? null
                : ref.read(clusterProvider).nodeById(todo.targetDeviceId!);
            if (target != null) {
              _openRemoteForNode(target, todoId: todo.todoId);
            }
          },
        );
      case 2:
        return PhoneMasterStage(
          scrollController: _masterScrollController,
          bottomPadding: androidDockScrollClearance(context, 96),
          onOpenBotChat: (BotItem bot) => unawaited(_openBotChatFullScreen(bot)),
          onOpenGroupChat: (ConversationItem conv) =>
              _openConvFullScreen(conv.id),
          onOpenBotSpace: (BotItem bot) => _openBotSpace(bot.id),
          onSwitchTab: _switchTab,
        );
      case 3:
        return LibraryExplorerView(
          projId: workspace.selectedProjectId,
          showHeader: true,
          bottomPadding: androidDockScrollClearance(context, 96),
        );
      case 4:
      default:
        return PhoneMeDevicesTab(
          bottomPadding: androidDockScrollClearance(context, 96),
          onOpenRemoteForNode: _openRemoteForNode,
          onOpenSubpage: (String title, Widget body) =>
              _openSubpage(context, title, body),
        );
    }
  }
}

class _PhoneCrossDeviceToast extends StatelessWidget {
  const _PhoneCrossDeviceToast({
    required this.alert,
    required this.onHandle,
    required this.onDismiss,
  });

  final CrossDeviceAlertEvent alert;
  final VoidCallback onHandle;
  final VoidCallback onDismiss;

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    return Material(
      type: MaterialType.transparency,
      child: Container(
        key: const Key('phone_cross_device_toast'),
        padding: const EdgeInsets.symmetric(horizontal: 12, vertical: 10),
        decoration: BoxDecoration(
          color: BfPalette.card(isDark),
          borderRadius: BorderRadius.circular(14),
          border: Border.all(
            color: alert.isHighRisk ? BfPalette.rose : BfPalette.border(isDark),
          ),
          boxShadow: <BoxShadow>[
            BoxShadow(
              color: Colors.black.withValues(alpha: 0.06),
              blurRadius: 6,
              offset: const Offset(0, 2),
            ),
          ],
        ),
        child: Row(
          children: <Widget>[
            BfLinearIcon(
              alert.isHighRisk ? BfIconKind.shieldAlert : BfIconKind.shield,
              size: 16,
              color: alert.isHighRisk ? BfPalette.rose : BfPalette.brandOrange,
            ),
            const SizedBox(width: 8),
            Expanded(
              child: Column(
                crossAxisAlignment: CrossAxisAlignment.start,
                mainAxisSize: MainAxisSize.min,
                children: <Widget>[
                  Text(
                    alert.title,
                    maxLines: 1,
                    overflow: TextOverflow.ellipsis,
                    style: TextStyle(
                      fontSize: 13,
                      fontWeight: FontWeight.w700,
                      color: primaryFg,
                    ),
                  ),
                  if (alert.subtitle.isNotEmpty)
                    Text(
                      alert.subtitle,
                      maxLines: 1,
                      overflow: TextOverflow.ellipsis,
                      style: TextStyle(fontSize: 11.5, color: secondaryFg),
                    ),
                ],
              ),
            ),
            TextButton(
              key: const Key('cross_device_toast_handle_btn'),
              onPressed: onHandle,
              child: const Text('处理'),
            ),
            GestureDetector(
              onTap: onDismiss,
              child: BfLinearIcon(
                BfIconKind.close,
                size: 14,
                color: secondaryFg,
              ),
            ),
          ],
        ),
      ),
    );
  }
}
