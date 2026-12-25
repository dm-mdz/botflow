import 'dart:async';
import 'dart:math' as math;

import 'package:flutter/foundation.dart'
    show TargetPlatform, defaultTargetPlatform;
import 'package:flutter/gestures.dart'
    show
        DragDownDetails,
        DragEndDetails,
        DragStartDetails,
        DragUpdateDetails,
        HorizontalDragGestureRecognizer;
// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../../shared/state/app_providers.dart';
import '../../shared/state/chat_state.dart';
import '../../shared/state/cluster_state.dart';
import '../../shared/state/workspace_state.dart';
import '../../shared/theme/bf_ui_primitives.dart';
import '../../shared/widgets/bf_top_toast.dart';
import '../../shared/widgets/chat_offline_pending_strip.dart';
import '../../shared/widgets/chat_popovers_and_sheets.dart';
import '../../shared/widgets/chat_widgets.dart';
import '../../shared/widgets/group_chat_widgets.dart';
import '../../shared/widgets/plush_avatar.dart';
import '../../shared/widgets/retired_worker_banner.dart';
import 'phone_worker_sheets.dart';

/// Full-screen phone direct/group Chat (Muse Hero Topbar + pure solid surfaces):
/// - Airy centered Muse Hero Topbar (`Key('phone_chat_hero_topbar')`): left circular
///   `<` back button, centered 60pt solid plush avatar halo + Bot name tapping into
///   Muse Space, subtle 1-tap `● Desktop-A v` exec-device pill neatly beneath the name,
///   and right perspective switcher pill (zero BackdropFilter / glassmorphism).
/// - Retired workers hide `ChatComposerBar` and display `RetiredWorkerBanner`.
/// - Zero fake online queue dock; shows minimal offline-only pending strip with `5921` withdraw.
class PhoneFullscreenChatView extends ConsumerStatefulWidget {
  const PhoneFullscreenChatView({
    super.key,
    required this.bot,
    required this.convId,
    this.conversation,
    required this.onBack,
    required this.onTapBotSpace,
    required this.onSelectConversation,
    required this.onOpenStreamRemote,
  });

  final BotItem bot;
  final int convId;
  final ConversationItem? conversation;
  final VoidCallback onBack;
  final VoidCallback onTapBotSpace;
  final ValueChanged<ConversationItem> onSelectConversation;
  final ValueChanged<ChatAppStreamData> onOpenStreamRemote;

  @override
  ConsumerState<PhoneFullscreenChatView> createState() =>
      _PhoneFullscreenChatViewState();
}

class _PhoneFullscreenChatViewState
    extends ConsumerState<PhoneFullscreenChatView>
    with SingleTickerProviderStateMixin {
  late final AnimationController _swipeBackCtrl;
  double? _edgeDragStartX;
  double _swipeOffsetX = 0.0;
  double _springStartOffsetX = 0.0;
  bool _redirectingDmBot = false;

  @override
  void initState() {
    super.initState();
    _swipeBackCtrl = AnimationController(
      vsync: this,
      duration: const Duration(milliseconds: 220),
    )..addListener(_onSpringBackTick);
  }

  void _onSpringBackTick() {
    final double t = Curves.easeOutCubic.transform(_swipeBackCtrl.value);
    final double next = _springStartOffsetX * (1.0 - t);
    if (mounted) {
      setState(() => _swipeOffsetX = next < 0.5 ? 0.0 : next);
    }
  }

  void _springBack() {
    if (_swipeOffsetX <= 0.0) {
      return;
    }
    _springStartOffsetX = _swipeOffsetX;
    _swipeBackCtrl.forward(from: 0.0);
  }

  @override
  void dispose() {
    _swipeBackCtrl.removeListener(_onSpringBackTick);
    _swipeBackCtrl.dispose();
    super.dispose();
  }

  void _dismissKeyboard() => FocusManager.instance.primaryFocus?.unfocus();

  Future<void> _handlePromoteQueued(QueuedMessage item) async {
    if (item.msgId <= 0) return;
    final ({bool ok, bool alreadyDispatched, String action, String message}) res =
        await ref.read(chatProvider.notifier).promoteQueuedMessage(
              convId: widget.convId,
              msgId: item.msgId,
            );
    if (!mounted) return;
    if (!res.ok && res.message.isNotEmpty) {
      showBfTopToast(context, res.message, kind: BfToastKind.error);
    }
  }

  Future<void> _redirectFromDmBotOnPermError(BotItem liveBot) async {
    if (_redirectingDmBot || !mounted) return;
    _redirectingDmBot = true;
    showBfTopToast(context, '当前为 Bot 间会话，正在切换至私聊会话…', kind: BfToastKind.info);
    try {
      final int healedId = await ref
          .read(workspaceProvider.notifier)
          .resolveOrEnsureDirectConvId(liveBot);
      if (!mounted || healedId <= 0 || healedId == widget.convId) return;
      final ConversationItem? nextConv =
          ref.read(workspaceProvider).conversationById(healedId);
      if (nextConv != null && nextConv.isHumanDirect) {
        ref.read(chatProvider.notifier).clearSendError();
        widget.onSelectConversation(nextConv);
      }
    } on Object {
      // Preserve notice without crash.
    } finally {
      _redirectingDmBot = false;
    }
  }

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);

    final WorkspaceState ws = ref.watch(workspaceProvider);
    final BotItem liveBot =
        ws.botById(widget.bot.id) ?? ws.retiredBotById(widget.bot.id) ?? widget.bot;
    final ConversationItem? conv =
        widget.conversation ?? ws.conversationById(widget.convId);
    final bool isDmBotConv =
        conv != null && !conv.isGroup && conv.kind.trim().toLowerCase() == 'dm_bot';
    ref.listen<String?>(
      chatProvider.select((ChatState s) => s.lastSendError),
      (String? prev, String? next) {
        if (!isDmBotConv || next == null || next.isEmpty) return;
        final String low = next.toLowerCase();
        if (next.contains('权限不足') ||
            next.contains('无权限') ||
            low.contains('dm_perm') ||
            low.contains('-100008')) {
          unawaited(_redirectFromDmBotOnPermError(liveBot));
        }
      },
    );
    final bool isGroup = conv?.isGroup ?? false;
    final List<BotItem> groupMembers = isGroup
        ? conv!.memberBotIds.map(ws.botById).whereType<BotItem>().toList()
        : const <BotItem>[];
    final bool isBusy = ref.watch(presenceProvider.select((s) => s.isBotBusy(liveBot.id)));
    final bool searchOpen = ref.watch(searchBarVisibleProvider);
    final ClusterState cluster = ref.watch(clusterProvider);
    final ClusterNode? execNode = liveBot.execDeviceId.isNotEmpty
        ? cluster.nodeById(liveBot.execDeviceId)
        : null;
    final String execLabel = execNode?.displayName ??
        (liveBot.execDeviceId.isNotEmpty ? liveBot.execDeviceId : '未绑定执行机');
    final bool execOnline = execNode?.online ?? false;
    final List<QueuedMessage> offlinePending =
        ref.watch(chatProvider.select((ChatState s) => s.queuedFor(widget.convId)));

    final bool enableIosEdgeSwipe =
        defaultTargetPlatform == TargetPlatform.iOS ||
        defaultTargetPlatform == TargetPlatform.macOS;
    final double screenWidth = MediaQuery.sizeOf(context).width;

    final Widget chatBody = SafeArea(
      child: LayoutBuilder(
        builder: (BuildContext _, BoxConstraints bodyConstraints) => Column(
            children: <Widget>[
              // Airy centered Muse Hero Topbar (pure solid surface, 0 BackdropFilter)
              GestureDetector(
                behavior: HitTestBehavior.translucent,
                onTap: _dismissKeyboard,
                child: Container(
                  key: const Key('phone_chat_hero_topbar'),
                  padding: const EdgeInsets.fromLTRB(14, 6, 14, 8),
                  color: BfPalette.bg(isDark),
                  child: Stack(
                    alignment: Alignment.topCenter,
                    children: <Widget>[
                      Align(
                        alignment: Alignment.topLeft,
                        child: Padding(
                          padding: const EdgeInsets.only(top: 10),
                          child: BfGlassCircleButton(
                            key: const Key('chat_back_btn'),
                            size: 36,
                            darkMode: isDark,
                            tooltip: '返回',
                            onTap: widget.onBack,
                            child: BfLinearIcon(BfIconKind.chevronLeft, size: 18, color: primaryFg),
                          ),
                        ),
                      ),
                      Padding(
                        padding: const EdgeInsets.symmetric(horizontal: 88),
                        child: Column(
                          mainAxisSize: MainAxisSize.min,
                          children: <Widget>[
                            GestureDetector(
                              key: const Key('chat_center_bot_avatar'),
                              behavior: HitTestBehavior.opaque,
                              onTap: isGroup
                                  ? () => GroupMembersSheet.show(context, widget.convId)
                                  : widget.onTapBotSpace,
                              child: Column(
                                mainAxisSize: MainAxisSize.min,
                                children: <Widget>[
                                  Stack(
                                    clipBehavior: Clip.none,
                                    children: <Widget>[
                                      Container(
                                        width: 76,
                                        height: 76,
                                        decoration: BoxDecoration(
                                          color: BfPalette.card(isDark),
                                          shape: BoxShape.circle,
                                          border: Border.all(
                                            color: BfPalette.border(isDark),
                                          ),
                                        ),
                                        alignment: Alignment.center,
                                        child: isGroup
                                            ? GroupAvatar(members: groupMembers, size: 56)
                                            : PlushAvatar(
                                                accentColor: Color(liveBot.accentColorValue),
                                                label: liveBot.name,
                                                avatarJson: liveBot.avatarJson,
                                                bot: liveBot,
                                                isBusy: isBusy,
                                                isManager: liveBot.isManager,
                                                interactive: false,
                                                size: 64,
                                              ),
                                      ),
                                      if (!isGroup)
                                        Positioned(
                                          right: 2,
                                          bottom: 2,
                                          child: Container(
                                            width: 12,
                                            height: 12,
                                            decoration: BoxDecoration(
                                              color: BfPalette.statusDot(
                                                isBusy: isBusy,
                                                isPaused: liveBot.paused,
                                                isDark: isDark,
                                              ),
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
                                  const SizedBox(height: 4),
                                  Row(
                                    mainAxisSize: MainAxisSize.min,
                                    children: <Widget>[
                                      Flexible(
                                        child: Text(
                                          isGroup ? conv!.title : liveBot.name,
                                          maxLines: 1,
                                          overflow: TextOverflow.ellipsis,
                                          style: TextStyle(
                                            fontSize: 13.5,
                                            fontWeight: FontWeight.w700,
                                            color: primaryFg,
                                          ),
                                        ),
                                      ),
                                      if (!isGroup &&
                                          liveBot.ephemeral) ...<Widget>[
                                        const SizedBox(width: 5),
                                        BfStatusPill(
                                          label: liveBot.isRetiredWorker
                                              ? '已收缩'
                                              : '临时工',
                                          color: liveBot.isRetiredWorker
                                              ? BfPalette.textMuted(isDark)
                                              : BfPalette.brandOrange,
                                        ),
                                      ],
                                      const SizedBox(width: 2),
                                      BfLinearIcon(
                                        BfIconKind.chevronRight,
                                        size: 11,
                                        color: secondaryFg,
                                      ),
                                    ],
                                  ),
                                ],
                              ),
                            ),
                            if (!isGroup) ...<Widget>[
                              const SizedBox(height: 4),
                              GestureDetector(
                                key: const Key('chat_exec_device_pill'),
                                behavior: HitTestBehavior.opaque,
                                onTap: () => PhoneExecDeviceSheet.show(context, bot: liveBot),
                                child: Container(
                                  padding: const EdgeInsets.symmetric(horizontal: 8, vertical: 2.5),
                                  decoration: BoxDecoration(
                                    color: BfPalette.card(isDark),
                                    borderRadius: BorderRadius.circular(999),
                                    border: Border.all(color: BfPalette.border(isDark)),
                                  ),
                                  child: Row(
                                    mainAxisSize: MainAxisSize.min,
                                    children: <Widget>[
                                      Container(
                                        width: 6,
                                        height: 6,
                                        decoration: BoxDecoration(
                                          color: execOnline
                                              ? BfPalette.emeraldBright
                                              : BfPalette.textMuted(isDark),
                                          shape: BoxShape.circle,
                                        ),
                                      ),
                                      const SizedBox(width: 4.5),
                                      Flexible(
                                        child: Text(
                                          execLabel,
                                          maxLines: 1,
                                          overflow: TextOverflow.ellipsis,
                                          style: TextStyle(
                                            fontSize: 10.5,
                                            fontWeight: FontWeight.w600,
                                            color: secondaryFg,
                                          ),
                                        ),
                                      ),
                                      const SizedBox(width: 2),
                                      BfLinearIcon(
                                        BfIconKind.chevronDown,
                                        size: 10.5,
                                        color: secondaryFg,
                                      ),
                                    ],
                                  ),
                                ),
                              ),
                            ],
                          ],
                        ),
                      ),
                      Align(
                        alignment: Alignment.topRight,
                        child: Padding(
                          padding: const EdgeInsets.only(top: 10),
                          child: BfGlassPillButton(
                            key: const Key('chat_perspective_btn'),
                            darkMode: isDark,
                            highlighted: ws.perspective == ChatPerspective.bot,
                            onTap: () {
                              ChatPerspectivePopover.showAnchored(
                                context,
                                activeConvId: widget.convId,
                                onToggleSearch: () {
                                  ref
                                      .read(searchBarVisibleProvider.notifier)
                                      .state = !searchOpen;
                                },
                                onSelectConversation: (ConversationItem next) {
                                  ref
                                      .read(workspaceProvider.notifier)
                                      .selectConversation(next.id);
                                  ref
                                      .read(chatProvider.notifier)
                                      .selectConversation(next.id);
                                  widget.onSelectConversation(next);
                                },
                              );
                            },
                            child: Row(
                              mainAxisSize: MainAxisSize.min,
                              children: <Widget>[
                                BfLinearIcon(
                                  ws.perspective == ChatPerspective.bot
                                      ? BfIconKind.bot
                                      : BfIconKind.layers,
                                  size: 13,
                                  color: ws.perspective == ChatPerspective.bot
                                      ? BfPalette.skyLight
                                      : primaryFg,
                                ),
                                const SizedBox(width: 4),
                                Text(
                                  switch (ws.perspective) {
                                    ChatPerspective.dialog => '对话视角',
                                    ChatPerspective.bot => 'Bot视角',
                                    ChatPerspective.session => 'Session',
                                  },
                                  style: TextStyle(
                                    fontSize: 11,
                                    fontWeight: FontWeight.w600,
                                    color: ws.perspective == ChatPerspective.bot
                                        ? BfPalette.skyLight
                                        : primaryFg,
                                  ),
                                ),
                                const SizedBox(width: 2),
                                BfLinearIcon(
                                  BfIconKind.chevronDown,
                                  size: 11,
                                  color: secondaryFg,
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
              if (searchOpen)
                Padding(
                  padding: const EdgeInsets.fromLTRB(14, 6, 14, 6),
                  child: Container(
                    height: 36,
                    padding: const EdgeInsets.symmetric(horizontal: 12),
                    decoration: BoxDecoration(
                      color: BfPalette.card(isDark),
                      borderRadius: BorderRadius.circular(999),
                      border: Border.all(color: BfPalette.border(isDark)),
                    ),
                    child: Row(
                      children: <Widget>[
                        BfLinearIcon(
                          BfIconKind.search,
                          size: 14,
                          color: secondaryFg,
                        ),
                        const SizedBox(width: 8),
                        Expanded(
                          child: TextField(
                            key: const Key('chat_search_field'),
                            style: TextStyle(fontSize: 13, color: primaryFg),
                            decoration: InputDecoration(
                              filled: false,
                              isDense: true,
                              hintText: '搜索当前对话消息…',
                              hintStyle: TextStyle(
                                fontSize: 13,
                                color: secondaryFg,
                              ),
                              border: InputBorder.none,
                              enabledBorder: InputBorder.none,
                              focusedBorder: InputBorder.none,
                              contentPadding: EdgeInsets.zero,
                            ),
                            onChanged: (String value) {
                              ref.read(chatProvider.notifier).setSearchQuery(value);
                            },
                          ),
                        ),
                        GestureDetector(
                          onTap: () {
                            ref.read(chatProvider.notifier).setSearchQuery('');
                            ref.read(searchBarVisibleProvider.notifier).state =
                                false;
                          },
                          child: BfLinearIcon(
                            BfIconKind.close,
                            size: 14,
                            color: secondaryFg,
                          ),
                        ),
                      ],
                    ),
                  ),
                ),
              Expanded(
                child: GestureDetector(
                  behavior: HitTestBehavior.translucent,
                  onTap: _dismissKeyboard,
                  child: ChatMessageList(
                    convId: widget.convId,
                    v21MobileStyle: true,
                    onOpenStreamRemote: widget.onOpenStreamRemote,
                  ),
                ),
              ),
              if (offlinePending.isNotEmpty)
                ChatOfflinePendingStrip(
                  items: offlinePending,
                  execOnline: execOnline,
                  availableHeight: bodyConstraints.maxHeight,
                  onPromoteItem: _handlePromoteQueued,
                  onWithdrawItem: (QueuedMessage q) {
                    ref.read(chatProvider.notifier).withdrawQueuedMessage(
                          convId: widget.convId,
                          queueId: q.queueId,
                        );
                  },
                  onWithdrawAll: () {
                    ref
                        .read(chatProvider.notifier)
                        .withdrawAllQueued(convId: widget.convId);
                  },
                ),
              if (liveBot.isRetiredWorker)
                RetiredWorkerBanner(worker: liveBot)
              else
                ChatComposerBar(
                  bot: liveBot,
                  convId: widget.convId,
                  v21MobileStyle: true,
                ),
            ],
          ),
        ),
      );

    final Widget translatedBody = Transform.translate(
      key: const Key('phone_chat_swipe_translate'),
      offset: Offset(_swipeOffsetX, 0),
      child: DecoratedBox(
        decoration: _swipeOffsetX > 0
            ? BoxDecoration(
                color: BfPalette.bg(isDark),
                boxShadow: <BoxShadow>[
                  BoxShadow(
                    color: Colors.black.withValues(alpha: isDark ? 0.35 : 0.14),
                    blurRadius: 16,
                    offset: const Offset(-4, 0),
                  ),
                ],
              )
            : const BoxDecoration(),
        child: chatBody,
      ),
    );

    final Widget body = enableIosEdgeSwipe
        ? RawGestureDetector(
            key: const Key('phone_chat_ios_edge_swipe_strip'),
            behavior: HitTestBehavior.translucent,
            gestures: <Type, GestureRecognizerFactory>{
              _EdgeOnlyHorizontalDragRecognizer:
                  GestureRecognizerFactoryWithHandlers<
                      _EdgeOnlyHorizontalDragRecognizer>(
                () => _EdgeOnlyHorizontalDragRecognizer(edgeWidth: 32.0),
                (_EdgeOnlyHorizontalDragRecognizer instance) {
                  instance
                    ..onDown = (DragDownDetails d) {
                      _swipeBackCtrl.stop();
                      _edgeDragStartX = d.globalPosition.dx;
                    }
                    ..onStart = (DragStartDetails d) {
                      if (_edgeDragStartX == null) return;
                      _dismissKeyboard();
                    }
                    ..onUpdate = (DragUpdateDetails d) {
                      if (_edgeDragStartX == null) return;
                      final double next =
                          (_swipeOffsetX + d.delta.dx).clamp(0.0, screenWidth);
                      if (next != _swipeOffsetX) {
                        setState(() => _swipeOffsetX = next);
                      }
                    }
                    ..onEnd = (DragEndDetails d) {
                      if (_edgeDragStartX == null) return;
                      final double velocity = d.primaryVelocity ?? 0.0;
                      final double popThreshold =
                          math.max(96.0, screenWidth * 0.30);
                      final bool shouldPop =
                          _swipeOffsetX >= popThreshold || velocity >= 360.0;
                      _edgeDragStartX = null;
                      if (shouldPop) {
                        setState(() => _swipeOffsetX = 0.0);
                        widget.onBack();
                      } else {
                        _springBack();
                      }
                    }
                    ..onCancel = () {
                      _edgeDragStartX = null;
                      _springBack();
                    };
                },
              ),
            },
            child: translatedBody,
          )
        : translatedBody;

    return Scaffold(
      key: const Key('phone_fullscreen_chat'),
      backgroundColor: BfPalette.bg(isDark),
      body: body,
    );
  }
}

class _EdgeOnlyHorizontalDragRecognizer
    extends HorizontalDragGestureRecognizer {
  _EdgeOnlyHorizontalDragRecognizer({required this.edgeWidth});

  final double edgeWidth;

  @override
  bool isPointerAllowed(PointerEvent event) {
    if (event.position.dx > edgeWidth) {
      return false;
    }
    return super.isPointerAllowed(event);
  }
}
