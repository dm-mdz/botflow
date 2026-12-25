import 'dart:typed_data';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../state/app_providers.dart';
import '../state/approvals_state.dart';
import '../state/cluster_state.dart';
import '../state/interaction_overlay_selector.dart';
import '../state/interaction_registry.dart';
import '../theme/bf_ui_primitives.dart';
import 'review_checklist_card.dart';
import 'secure_input_vault_modal.dart';

/// Registers all 6 built-in portable interaction plugins into [registry] (`BF-402` / `BF-499`):
/// `takeover`, `secure_input`, `acp_perm`, `task_decision`, `elicitation`, `review_checklist`.
InteractionRegistry registerBuiltinPortableInteractions(
  InteractionRegistry registry,
) {
  registry
    ..register(const TakeoverInteractionHandler())
    ..register(const SecureInputInteractionHandler())
    ..register(const AcpPermInteractionHandler())
    ..register(const TaskDecisionInteractionHandler())
    ..register(const ElicitationInteractionHandler())
    ..register(const ReviewChecklistInteractionHandler());
  return registry;
}

/// Global Riverpod registry pre-populated with all 5 built-in interaction plugins (`BF-402`).
final Provider<InteractionRegistry> interactionRegistryProvider =
    Provider<InteractionRegistry>(
  (Ref ref) => registerBuiltinPortableInteractions(InteractionRegistry()),
);

/// Currently active foreground interaction overlay (if explicitly triggered or pushed).
final StateProvider<InteractionRequest?> activeInteractionOverlayProvider =
    StateProvider<InteractionRequest?>((Ref ref) => null);

/// 1. `takeover`: Remote computer / browser takeover card with one-tap fullscreen
///    takeover (`全屏接管`) and hand-back-to-AI (`交还 AI`).
class TakeoverInteractionHandler extends InteractionHandler {
  const TakeoverInteractionHandler();

  @override
  String get kind => InteractionKinds.takeover;

  @override
  InteractionDisplayMode get displayMode => InteractionDisplayMode.bannerOverlay;

  @override
  int get priority => 95;

  @override
  Widget buildInlineCard(
    BuildContext context,
    InteractionRequest request,
    InteractionActions actions,
  ) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final String targetLabel = request.targetDeviceName.isNotEmpty
        ? request.targetDeviceName
        : (request.targetDeviceId ?? '主运行电脑');

    return BfSurfaceCard(
      key: Key('interaction_card_takeover_${request.id}'),
      darkMode: isDark,
      borderRadius: 16,
      padding: const EdgeInsets.all(12),
      child: Column(
        crossAxisAlignment: CrossAxisAlignment.stretch,
        mainAxisSize: MainAxisSize.min,
        children: <Widget>[
          Row(
            children: <Widget>[
              BfLinearIcon(
                request.isBrowser ? BfIconKind.globe : BfIconKind.remoteScreen,
                size: 16,
                color: BfPalette.brandOrange,
              ),
              const SizedBox(width: 7),
              Expanded(
                child: Text(
                  '${request.isBrowser ? '浏览器接管' : '远程电脑接管'} · $targetLabel',
                  maxLines: 1,
                  overflow: TextOverflow.ellipsis,
                  style: TextStyle(
                    fontSize: 13,
                    fontWeight: FontWeight.w700,
                    color: primaryFg,
                  ),
                ),
              ),
              const SizedBox(width: 8),
              const BfStatusPill(
                label: '等待接管',
                color: BfPalette.brandOrange,
                dot: true,
              ),
            ],
          ),
          if (request.detail.trim().isNotEmpty) ...<Widget>[
            const SizedBox(height: 5),
            Text(
              request.detail,
              maxLines: 2,
              overflow: TextOverflow.ellipsis,
              style: TextStyle(fontSize: 12, color: secondaryFg),
            ),
          ],
          const SizedBox(height: 10),
          Row(
            children: <Widget>[
              Expanded(
                child: FilledButton.icon(
                  key: Key('interaction_takeover_fullscreen_${request.id}'),
                  onPressed: () =>
                      actions.onEnterTakeoverFullscreen?.call(request),
                  icon: BfLinearIcon(
                    BfIconKind.expand,
                    size: 14,
                    color: BfPalette.ctaFg(isDark),
                  ),
                  label: const Text('一键全屏接管'),
                ),
              ),
              const SizedBox(width: 8),
              OutlinedButton(
                key: Key('interaction_takeover_handback_${request.id}'),
                onPressed: () => actions.onHandBackTakeoverToAi?.call(request),
                child: const Text('交还 AI'),
              ),
            ],
          ),
        ],
      ),
    );
  }
}

/// 2. `secure_input`: 0x04 encrypted password vault dialog/card with immediate zeroing.
class SecureInputInteractionHandler extends InteractionHandler {
  const SecureInputInteractionHandler();

  @override
  String get kind => InteractionKinds.secureInput;

  @override
  InteractionDisplayMode get displayMode => InteractionDisplayMode.modalDialog;

  @override
  int get priority => 100;

  @override
  Widget buildInlineCard(
    BuildContext context,
    InteractionRequest request,
    InteractionActions actions,
  ) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    return BfSurfaceCard(
      key: Key('interaction_card_secure_input_${request.id}'),
      darkMode: isDark,
      borderRadius: 16,
      padding: const EdgeInsets.all(12),
      child: Row(
        children: <Widget>[
          const BfLinearIcon(BfIconKind.lock, size: 18, color: BfPalette.sky),
          const SizedBox(width: 10),
          Expanded(
            child: Column(
              crossAxisAlignment: CrossAxisAlignment.start,
              mainAxisSize: MainAxisSize.min,
              children: <Widget>[
                Text(
                  request.title.isNotEmpty ? request.title : '0x04 安全凭据录入',
                  style: TextStyle(
                    fontSize: 13,
                    fontWeight: FontWeight.w700,
                    color: primaryFg,
                  ),
                ),
                Text(
                  request.detail.isNotEmpty
                      ? request.detail
                      : '密文经 0x04 通道直达主电脑保险箱，提交后立即擦零',
                  maxLines: 2,
                  overflow: TextOverflow.ellipsis,
                  style: TextStyle(fontSize: 11.5, color: secondaryFg),
                ),
              ],
            ),
          ),
          const SizedBox(width: 8),
          FilledButton(
            key: Key('interaction_secure_open_${request.id}'),
            onPressed: () => openModal(context, request, actions),
            child: const Text('安全录入'),
          ),
        ],
      ),
    );
  }

  @override
  Future<void> openModal(
    BuildContext context,
    InteractionRequest request,
    InteractionActions actions,
  ) async {
    await showDialog<void>(
      context: context,
      builder: (BuildContext dialogContext) => SecureInputVaultModal(
        request: request,
        actions: actions,
      ),
    );
  }
}

/// 3. `acp_perm`: ACP tool execution permission approval card.
class AcpPermInteractionHandler extends InteractionHandler {
  const AcpPermInteractionHandler();

  @override
  String get kind => InteractionKinds.acpPerm;

  @override
  int get priority => 85;

  @override
  Widget buildInlineCard(
    BuildContext context,
    InteractionRequest request,
    InteractionActions actions,
  ) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    return BfSurfaceCard(
      key: Key('interaction_card_acp_perm_${request.id}'),
      darkMode: isDark,
      borderRadius: 16,
      padding: const EdgeInsets.all(12),
      child: Column(
        crossAxisAlignment: CrossAxisAlignment.stretch,
        mainAxisSize: MainAxisSize.min,
        children: <Widget>[
          Row(
            children: <Widget>[
              BfLinearIcon(
                BfIconKind.shield,
                size: 16,
                color: request.isHighRisk ? BfPalette.rose : BfPalette.amber,
              ),
              const SizedBox(width: 7),
              Expanded(
                child: Text(
                  request.title,
                  maxLines: 1,
                  overflow: TextOverflow.ellipsis,
                  style: TextStyle(
                    fontSize: 13,
                    fontWeight: FontWeight.w700,
                    color: primaryFg,
                  ),
                ),
              ),
              const SizedBox(width: 8),
              BfStatusPill(
                label: request.isHighRisk ? '高风险' : '权限审批',
                color: request.isHighRisk ? BfPalette.rose : BfPalette.amber,
              ),
            ],
          ),
          if (request.detail.isNotEmpty) ...<Widget>[
            const SizedBox(height: 5),
            Text(
              request.detail,
              maxLines: 2,
              overflow: TextOverflow.ellipsis,
              style: TextStyle(fontSize: 12, color: secondaryFg),
            ),
          ],
          const SizedBox(height: 10),
          Wrap(
            spacing: 8,
            runSpacing: 6,
            children: <Widget>[
              OutlinedButton(
                key: Key('interaction_acp_deny_${request.id}'),
                onPressed: () => actions.onAnswerAcpPerm?.call(
                  request,
                  'deny',
                  reason: '用户手动拒绝',
                ),
                child: const Text('拒绝'),
              ),
              FilledButton(
                key: Key('interaction_acp_allow_once_${request.id}'),
                onPressed: () =>
                    actions.onAnswerAcpPerm?.call(request, 'allow_once'),
                child: const Text('仅本次允许'),
              ),
              if (request.allowAlwaysGrant)
                OutlinedButton(
                  key: Key('interaction_acp_allow_always_${request.id}'),
                  onPressed: () =>
                      actions.onAnswerAcpPerm?.call(request, 'allow_always'),
                  child: const Text('总是允许'),
                ),
            ],
          ),
        ],
      ),
    );
  }
}

/// 4. `task_decision`: Structured decision option card (`task.decision.answer`).
class TaskDecisionInteractionHandler extends InteractionHandler {
  const TaskDecisionInteractionHandler();

  @override
  String get kind => InteractionKinds.taskDecision;

  @override
  int get priority => 80;

  @override
  Widget buildInlineCard(
    BuildContext context,
    InteractionRequest request,
    InteractionActions actions,
  ) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final List<String> opts = request.options.isNotEmpty
        ? request.options
        : const <String>['确认推进', '暂缓'];
    return BfSurfaceCard(
      key: Key('interaction_card_task_decision_${request.id}'),
      darkMode: isDark,
      borderRadius: 16,
      padding: const EdgeInsets.all(12),
      child: Column(
        crossAxisAlignment: CrossAxisAlignment.stretch,
        mainAxisSize: MainAxisSize.min,
        children: <Widget>[
          Row(
            crossAxisAlignment: CrossAxisAlignment.start,
            children: <Widget>[
              const BfStatusPill(
                label: '待决策',
                color: BfPalette.brandOrange,
              ),
              const SizedBox(width: 8),
              Expanded(
                child: Text(
                  request.title,
                  maxLines: 2,
                  overflow: TextOverflow.ellipsis,
                  style: TextStyle(
                    fontSize: 13,
                    fontWeight: FontWeight.w700,
                    color: primaryFg,
                  ),
                ),
              ),
            ],
          ),
          if (request.detail.isNotEmpty) ...<Widget>[
            const SizedBox(height: 4),
            Text(
              request.detail,
              style: TextStyle(fontSize: 12, color: secondaryFg),
            ),
          ],
          const SizedBox(height: 9),
          Wrap(
            spacing: 8,
            runSpacing: 6,
            children: <Widget>[
              for (int i = 0; i < opts.length; i++)
                BfSelectPill(
                  key: Key('interaction_decision_opt_${request.id}_$i'),
                  label: opts[i],
                  selected: i == 0,
                  compact: true,
                  onTap: () => actions.onAnswerDecision?.call(request, opts[i]),
                ),
            ],
          ),
        ],
      ),
    );
  }
}

/// 5. `elicitation`: Structured user inquiry / input prompt card.
class ElicitationInteractionHandler extends InteractionHandler {
  const ElicitationInteractionHandler();

  @override
  String get kind => InteractionKinds.elicitation;

  @override
  int get priority => 75;

  @override
  Widget buildInlineCard(
    BuildContext context,
    InteractionRequest request,
    InteractionActions actions,
  ) {
    return _ElicitationCardBody(request: request, actions: actions);
  }
}

class _ElicitationCardBody extends StatefulWidget {
  const _ElicitationCardBody({required this.request, required this.actions});

  final InteractionRequest request;
  final InteractionActions actions;

  @override
  State<_ElicitationCardBody> createState() => _ElicitationCardBodyState();
}

class _ElicitationCardBodyState extends State<_ElicitationCardBody> {
  final TextEditingController _ctrl = TextEditingController();

  @override
  void dispose() {
    _ctrl.dispose();
    super.dispose();
  }

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    return BfSurfaceCard(
      key: Key('interaction_card_elicitation_${widget.request.id}'),
      darkMode: isDark,
      borderRadius: 16,
      padding: const EdgeInsets.all(12),
      child: Column(
        crossAxisAlignment: CrossAxisAlignment.stretch,
        mainAxisSize: MainAxisSize.min,
        children: <Widget>[
          Text(
            widget.request.title.isNotEmpty ? widget.request.title : '需要补充信息',
            style: TextStyle(
              fontSize: 13,
              fontWeight: FontWeight.w700,
              color: primaryFg,
            ),
          ),
          if (widget.request.detail.isNotEmpty) ...<Widget>[
            const SizedBox(height: 4),
            Text(
              widget.request.detail,
              style: TextStyle(fontSize: 12, color: secondaryFg),
            ),
          ],
          const SizedBox(height: 8),
          Row(
            children: <Widget>[
              Expanded(
                child: TextField(
                  key: Key('interaction_elicit_input_${widget.request.id}'),
                  controller: _ctrl,
                  decoration: const InputDecoration(
                    hintText: '输入回复内容…',
                    isDense: true,
                    contentPadding:
                        EdgeInsets.symmetric(horizontal: 10, vertical: 8),
                  ),
                ),
              ),
              const SizedBox(width: 8),
              FilledButton(
                key: Key('interaction_elicit_submit_${widget.request.id}'),
                onPressed: () {
                  final String text = _ctrl.text.trim();
                  if (text.isEmpty) {
                    return;
                  }
                  _ctrl.clear();
                  widget.actions.onSubmitElicitation
                      ?.call(widget.request, text);
                },
                child: const Text('提交'),
              ),
            ],
          ),
        ],
      ),
    );
  }
}

/// Unified host rendering any active [InteractionRequest] via [InteractionRegistry] (`BF-402`).
/// Mount once at shell root (`AdaptiveShell`); new interaction kinds plug into the registry
/// with ZERO modifications to `PhoneShell` or `AdaptiveShell`.
class InteractionHost extends ConsumerWidget {
  const InteractionHost({
    super.key,
    required this.child,
    this.actionsOverride,
  });

  final Widget child;
  final InteractionActions? actionsOverride;

  InteractionActions _defaultActions(WidgetRef ref, {String activeId = ''}) {
    final ApprovalsNotifier approvals = ref.read(approvalsProvider.notifier);
    void clearExplicit() =>
        ref.read(activeInteractionOverlayProvider.notifier).state = null;
    return InteractionActions(
      onEnterTakeoverFullscreen: (InteractionRequest req) async {
        final String devId = req.targetDeviceId ?? '';
        final ClusterNode? node =
            devId.isEmpty ? null : ref.read(clusterProvider).nodeById(devId);
        startRemoteDesktopSession(
          ref,
          deviceId: node?.deviceId ?? (devId.isNotEmpty ? devId : 'primary'),
          deviceName: node?.displayName ??
              (req.targetDeviceName.isNotEmpty ? req.targetDeviceName : '主运行电脑'),
          todoId: req.id,
        );
        markInteractionOverlayDismissed(ref, req.id);
        clearExplicit();
      },
      onHandBackTakeoverToAi: (InteractionRequest req) async {
        clearRemoteDesktopSession(ref);
        await approvals.answerTodo(
          todoId: req.id, action: 'allow_once', reason: 'handback_to_ai',
        );
        clearExplicit();
      },
      onSubmitSecureVault: (InteractionRequest req, String label, Uint8List secretBytes) async {
        try {
          final bool ok = await approvals.submitVaultSecret(
            label: label, scope: 'todo:${req.id}', secretBytes: secretBytes, resolveTodoId: req.id,
          );
          if (ok) clearExplicit();
          return ok;
        } on Object {
          return false;
        }
      },
      onAnswerAcpPerm: (InteractionRequest req, String action, {String? reason}) async {
        final bool ok = await approvals.answerTodo(todoId: req.id, action: action, reason: reason);
        clearExplicit();
        return ok;
      },
      onAnswerDecision: (InteractionRequest req, String option, {String note = ''}) async {
        final bool ok = await approvals.answerDecision(
          decisionId: req.id,
          decisionUid: req.decisionUid,
          todoId: req.id,
          option: option,
          note: note,
        );
        if (ok) clearExplicit();
        return ok;
      },
      onSubmitElicitation: (InteractionRequest req, String answerText) async {
        final bool ok = await approvals.answerTodo(todoId: req.id, action: 'allow_once', reason: answerText);
        clearExplicit();
        return ok;
      },
      onSubmitReviewChecklist: (InteractionRequest req, {required String action, String? answerJson, String? note}) async {
        final bool ok = await approvals.answerTodo(
          todoId: req.id, action: action, reason: note, answerJson: answerJson,
        );
        if (ok) clearExplicit();
        return ok;
      },
      onDismiss: () {
        if (activeId.isNotEmpty) markInteractionOverlayDismissed(ref, activeId);
        clearExplicit();
      },
    );
  }

  @override
  Widget build(BuildContext context, WidgetRef ref) {
    final InteractionRequest? explicit =
        ref.watch(activeInteractionOverlayProvider);
    final InteractionRegistry registry = ref.watch(interactionRegistryProvider);
    final int? fullScreenConvId = ref.watch(phoneFullScreenConvIdProvider);
    final InteractionRequest? active = explicit ??
        selectPendingInteractionOverlay(
          approvals: ref.watch(approvalsProvider),
          registry: registry,
          dismissedIds: ref.watch(dismissedInteractionOverlayIdsProvider),
          activeTabIndex: ref.watch(phoneTabIndexProvider),
          fullScreenConvId: fullScreenConvId,
          remoteTakeoverActive: ref.watch(activeRemoteSessionProvider) != null,
        );
    final InteractionActions actions =
        actionsOverride ?? _defaultActions(ref, activeId: active?.id ?? '');
    final Widget? overlayCard =
        active == null ? null : registry.buildInlineCard(context, active, actions);
    final bool inFullscreenChat = fullScreenConvId != null && fullScreenConvId > 0;
    final double bottomOffset =
        (inFullscreenChat ? 88.0 : 84.0) + MediaQuery.viewInsetsOf(context).bottom;
    final bool isDark = BfPalette.isDark(context);

    return Stack(
      key: const Key('interaction_host_root'),
      children: <Widget>[
        child,
        if (overlayCard != null && active != null)
          Positioned(
            left: 16,
            right: 16,
            bottom: bottomOffset,
            child: SafeArea(
              top: false,
              child: Center(
                child: ConstrainedBox(
                  constraints: const BoxConstraints(maxWidth: 460),
                  child: Stack(
                    children: <Widget>[
                      Padding(padding: const EdgeInsets.only(top: 12), child: overlayCard),
                      if (actions.onDismiss != null)
                        Positioned(
                          top: 0,
                          right: 0,
                          child: Material(
                            color: BfPalette.card(isDark),
                            shape: CircleBorder(side: BorderSide(color: BfPalette.border(isDark))),
                            elevation: 1,
                            child: InkWell(
                              key: Key('interaction_overlay_dismiss_${active.id}'),
                              customBorder: const CircleBorder(),
                              onTap: actions.onDismiss,
                              child: SizedBox(
                                width: 24,
                                height: 24,
                                child: Center(
                                  child: BfLinearIcon(BfIconKind.close, size: 13, color: BfPalette.textSecondary(isDark)),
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
          ),
      ],
    );
  }
}
