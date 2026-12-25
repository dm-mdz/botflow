// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../proto/gen/vendors.gen.dart';
import '../state/app_providers.dart';
import '../state/workspace_state.dart';
import '../theme/bf_ui_primitives.dart';
import 'bf_top_toast.dart';
import 'desktop_modal_frame.dart';
import 'plush_avatar.dart';

/// Frameless overlapping 3D plush avatar cluster for named group conversations
/// (`BF-403`, 0 idle animation frames):
/// - Zero heavy/dark outer box frame
/// - 2 members: two large overlapping plushies (`size * 0.72` each) separated by a crisp 1.5px ring
/// - 3-4 members: tight zero-gap 2x2 / triangle overlap so every Bot face stays legible at `>= 34dp`.
class GroupAvatar extends StatelessWidget {
  const GroupAvatar({
    super.key,
    required this.members,
    this.size = 40,
  });

  final List<BotItem> members;
  final double size;

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final Color ringColor = BfPalette.card(isDark);
    final List<BotItem> shown = members.take(4).toList();

    if (shown.isEmpty) {
      return SizedBox(
        key: const Key('group_avatar_empty'),
        width: size,
        height: size,
        child: Center(
          child: Container(
            width: size * 0.88,
            height: size * 0.88,
            decoration: BoxDecoration(
              color: BfPalette.cardSubtle(isDark),
              shape: BoxShape.circle,
              border: Border.all(color: BfPalette.border(isDark)),
            ),
            alignment: Alignment.center,
            child: BfLinearIcon(
              BfIconKind.users,
              size: size * 0.48,
              color: BfPalette.textSecondary(isDark),
            ),
          ),
        ),
      );
    }

    if (shown.length == 1) {
      final BotItem b = shown.first;
      return SizedBox(
        key: const Key('group_avatar_mosaic'),
        width: size,
        height: size,
        child: Center(
          child: PlushAvatar(
            accentColor: Color(b.accentColorValue),
            label: b.name,
            avatarJson: b.avatarJson,
            isManager: b.isManager,
            interactive: false,
            size: size * 0.92,
          ),
        ),
      );
    }

    if (shown.length == 2) {
      final double tileSize = size * 0.72;
      final double vPad = (size - tileSize) * 0.5;
      return SizedBox(
        key: const Key('group_avatar_mosaic'),
        width: size,
        height: size,
        child: Stack(
          clipBehavior: Clip.none,
          children: <Widget>[
            Positioned(
              left: -1,
              top: vPad - 1.5,
              child: _OverlapPlushTile(
                bot: shown[0],
                tileSize: tileSize,
                ringColor: ringColor,
                isDark: isDark,
              ),
            ),
            Positioned(
              right: -1,
              bottom: vPad - 1.5,
              child: _OverlapPlushTile(
                bot: shown[1],
                tileSize: tileSize,
                ringColor: ringColor,
                isDark: isDark,
              ),
            ),
          ],
        ),
      );
    }

    if (shown.length == 3) {
      final double tileSize = size * 0.60;
      return SizedBox(
        key: const Key('group_avatar_mosaic'),
        width: size,
        height: size,
        child: Stack(
          clipBehavior: Clip.none,
          children: <Widget>[
            Positioned(
              left: (size - tileSize) * 0.5,
              top: -1,
              child: _OverlapPlushTile(
                bot: shown[0],
                tileSize: tileSize,
                ringColor: ringColor,
                isDark: isDark,
              ),
            ),
            Positioned(
              left: -1,
              bottom: -1,
              child: _OverlapPlushTile(
                bot: shown[1],
                tileSize: tileSize,
                ringColor: ringColor,
                isDark: isDark,
              ),
            ),
            Positioned(
              right: -1,
              bottom: -1,
              child: _OverlapPlushTile(
                bot: shown[2],
                tileSize: tileSize,
                ringColor: ringColor,
                isDark: isDark,
              ),
            ),
          ],
        ),
      );
    }

    final double tileSize = size * 0.56;
    return SizedBox(
      key: const Key('group_avatar_mosaic'),
      width: size,
      height: size,
      child: Stack(
        clipBehavior: Clip.none,
        children: <Widget>[
          Positioned(
            left: -1,
            top: -1,
            child: _OverlapPlushTile(
              bot: shown[0],
              tileSize: tileSize,
              ringColor: ringColor,
              isDark: isDark,
            ),
          ),
          Positioned(
            right: -1,
            top: -1,
            child: _OverlapPlushTile(
              bot: shown[1],
              tileSize: tileSize,
              ringColor: ringColor,
              isDark: isDark,
            ),
          ),
          Positioned(
            left: -1,
            bottom: -1,
            child: _OverlapPlushTile(
              bot: shown[2],
              tileSize: tileSize,
              ringColor: ringColor,
              isDark: isDark,
            ),
          ),
          Positioned(
            right: -1,
            bottom: -1,
            child: _OverlapPlushTile(
              bot: shown[3],
              tileSize: tileSize,
              ringColor: ringColor,
              isDark: isDark,
            ),
          ),
        ],
      ),
    );
  }
}

class _OverlapPlushTile extends StatelessWidget {
  const _OverlapPlushTile({
    required this.bot,
    required this.tileSize,
    required this.ringColor,
    required this.isDark,
  });

  final BotItem bot;
  final double tileSize;
  final Color ringColor;
  final bool isDark;

  @override
  Widget build(BuildContext context) {
    final Color accent = Color(bot.accentColorValue);
    return Container(
      width: tileSize,
      height: tileSize,
      decoration: BoxDecoration(
        color: accent.withValues(alpha: isDark ? 0.18 : 0.12),
        shape: BoxShape.circle,
        border: Border.all(color: ringColor, width: 1.5),
      ),
      alignment: Alignment.center,
      child: PlushAvatar(
        accentColor: accent,
        label: bot.name,
        avatarJson: bot.avatarJson,
        isManager: bot.isManager,
        interactive: false,
        size: tileSize,
      ),
    );
  }
}

/// Modal / sheet for creating or editing a named group conversation
/// (`chat.conv.create(5907)` / `chat.conv.update(5908)`).
class CreateGroupConvSheet extends ConsumerStatefulWidget {
  const CreateGroupConvSheet({
    super.key,
    this.existingConv,
  });

  final ConversationItem? existingConv;

  static Future<ConversationItem?> show(
    BuildContext context, {
    ConversationItem? existingConv,
  }) {
    return showBfAdaptiveModal<ConversationItem>(
      context: context,
      maxWidth: 480,
      maxHeightFactor: 0.78,
      builder: (_) => CreateGroupConvSheet(existingConv: existingConv),
    );
  }

  @override
  ConsumerState<CreateGroupConvSheet> createState() =>
      _CreateGroupConvSheetState();
}

class _CreateGroupConvSheetState extends ConsumerState<CreateGroupConvSheet> {
  late final TextEditingController _titleCtrl;
  late final Set<int> _selectedIds;
  bool _saving = false;

  bool get _isEdit => widget.existingConv != null;

  @override
  void initState() {
    super.initState();
    _titleCtrl = TextEditingController(text: widget.existingConv?.title ?? '');
    _selectedIds =
        Set<int>.from(widget.existingConv?.memberBotIds ?? const <int>[]);
  }

  @override
  void dispose() {
    _titleCtrl.dispose();
    super.dispose();
  }

  Future<void> _submit() async {
    final String title = _titleCtrl.text.trim();
    if (title.isEmpty || _selectedIds.length < 2) {
      showBfTopToast(context, '请填写群名称并至少选择 2 位 Bot 成员', kind: BfToastKind.error);
      return;
    }
    setState(() => _saving = true);
    final WorkspaceNotifier notifier = ref.read(workspaceProvider.notifier);
    if (_isEdit) {
      final ConversationItem conv = widget.existingConv!;
      final bool ok = await notifier.updateConversation(
        convId: conv.id,
        title: title,
        memberBotIds: _selectedIds.toList(),
      );
      if (!mounted) {
        return;
      }
      setState(() => _saving = false);
      if (ok && Navigator.of(context).canPop()) {
        Navigator.of(context)
            .pop(ref.read(workspaceProvider).conversationById(conv.id));
      }
      return;
    }

    final int projId = ref.read(workspaceProvider).selectedProjectId;
    final ConversationItem? created = await notifier.createConversation(
      projId: projId,
      title: title,
      isGroup: true,
      memberBotIds: _selectedIds.toList(),
    );
    if (!mounted) {
      return;
    }
    setState(() => _saving = false);
    if (created != null && Navigator.of(context).canPop()) {
      Navigator.of(context).pop(created);
    }
  }

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final List<BotItem> bots =
        ref.watch(workspaceProvider).botsForActiveProject;

    return BfDesktopModalFrame(
      key: const Key('create_group_conv_sheet'),
      wrapInDialog: false,
      title: _isEdit ? '编辑群聊成员' : '新建命名群聊',
      maxWidth: 480,
      scrollable: true,
      actions: <Widget>[
        BfModalButton.secondary(
          label: '取消',
          onPressed: _saving ? null : () => Navigator.of(context).maybePop(),
        ),
        BfModalButton.primary(
          key: const Key('group_conv_submit_btn'),
          label: _saving ? '提交中…' : (_isEdit ? '保存' : '创建'),
          onPressed: _saving ? null : _submit,
        ),
      ],
      child: Column(
        mainAxisSize: MainAxisSize.min,
        crossAxisAlignment: CrossAxisAlignment.stretch,
        children: <Widget>[
          TextField(
            key: const Key('group_conv_title_input'),
            controller: _titleCtrl,
            decoration: const InputDecoration(
              labelText: '群聊名称',
              hintText: '例如：前端与测试联调群',
              border: OutlineInputBorder(),
              isDense: true,
            ),
          ),
          const SizedBox(height: 14),
          Text(
            '选择群聊成员（已选 ${_selectedIds.length} 位）',
            style: TextStyle(
              fontSize: 12.5,
              fontWeight: FontWeight.w600,
              color: secondaryFg,
            ),
          ),
          const SizedBox(height: 6),
          Material(
            color: BfPalette.cardSubtle(isDark),
            shape: RoundedRectangleBorder(
              borderRadius: BorderRadius.circular(10),
              side: BorderSide(color: BfPalette.border(isDark)),
            ),
            clipBehavior: Clip.antiAlias,
            child: Column(
              mainAxisSize: MainAxisSize.min,
              children: <Widget>[
                for (final BotItem bot in bots)
                  CheckboxListTile(
                    key: Key('group_member_cb_${bot.id}'),
                    dense: true,
                    visualDensity: VisualDensity.compact,
                    value: _selectedIds.contains(bot.id),
                    secondary: PlushAvatar(
                      accentColor: Color(bot.accentColorValue),
                      label: bot.name,
                      avatarJson: bot.avatarJson,
                      size: 30,
                    ),
                    title: Text(
                      bot.name,
                      style: TextStyle(
                        fontSize: 13,
                        fontWeight: FontWeight.w600,
                        color: primaryFg,
                      ),
                    ),
                    subtitle: Text(
                      bot.roleTitle,
                      style: TextStyle(fontSize: 11.5, color: secondaryFg),
                    ),
                    onChanged: (bool? checked) {
                      setState(() {
                        if (checked == true) {
                          _selectedIds.add(bot.id);
                        } else {
                          _selectedIds.remove(bot.id);
                        }
                      });
                    },
                  ),
              ],
            ),
          ),
        ],
      ),
    );
  }
}

/// Modal / sheet displaying group members with edit (`chat.conv.update`) and dissolve (`chat.conv.dissolve`).
class GroupMembersSheet extends ConsumerWidget {
  const GroupMembersSheet({
    super.key,
    required this.convId,
  });

  final int convId;

  static Future<void> show(BuildContext context, int convId) {
    return showBfAdaptiveModal<void>(
      context: context,
      maxWidth: 440,
      maxHeightFactor: 0.72,
      builder: (_) => GroupMembersSheet(convId: convId),
    );
  }

  @override
  Widget build(BuildContext context, WidgetRef ref) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final WorkspaceState ws = ref.watch(workspaceProvider);
    final List<VendorSpec> catalogVendors =
        ref.watch(liveCatalogVendorsProvider);
    final ConversationItem? conv = ws.conversationById(convId);
    if (conv == null) {
      return const BfDesktopModalFrame(
        wrapInDialog: false,
        title: '群聊成员',
        child: SizedBox(height: 96, child: Center(child: Text('会话不存在'))),
      );
    }
    final List<BotItem> members = conv.memberBotIds
        .map(ws.botById)
        .whereType<BotItem>()
        .toList();

    return BfDesktopModalFrame(
      key: const Key('group_members_sheet'),
      wrapInDialog: false,
      title: conv.title,
      maxWidth: 440,
      headerTrailing: !conv.dissolved
          ? BfModalButton.secondary(
              key: const Key('group_edit_members_btn'),
              label: '编辑',
              onPressed: () {
                Navigator.of(context).pop();
                CreateGroupConvSheet.show(context, existingConv: conv);
              },
            )
          : null,
      footerLeading: !conv.dissolved
          ? BfModalButton.danger(
              key: const Key('group_dissolve_btn'),
              label: '解散群聊',
              onPressed: () async {
                final bool ok = await ref
                    .read(workspaceProvider.notifier)
                    .dissolveConversation(conv.id);
                if (ok && context.mounted && Navigator.of(context).canPop()) {
                  Navigator.of(context).pop();
                }
              },
            )
          : null,
      actions: <Widget>[
        BfModalButton.secondary(
          label: '关闭',
          onPressed: () => Navigator.of(context).maybePop(),
        ),
      ],
      child: Column(
        mainAxisSize: MainAxisSize.min,
        crossAxisAlignment: CrossAxisAlignment.stretch,
        children: <Widget>[
          Row(
            children: <Widget>[
              GroupAvatar(members: members, size: 38),
              const SizedBox(width: 12),
              Expanded(
                child: Column(
                  crossAxisAlignment: CrossAxisAlignment.start,
                  children: <Widget>[
                    Text(
                      conv.title,
                      style: TextStyle(
                        fontSize: 14,
                        fontWeight: FontWeight.w600,
                        color: primaryFg,
                      ),
                    ),
                    const SizedBox(height: 2),
                    Text(
                      conv.dissolved
                          ? '已解散（仅保留只读历史）'
                          : '${members.length} 位 Bot 成员',
                      style: TextStyle(fontSize: 12, color: secondaryFg),
                    ),
                  ],
                ),
              ),
            ],
          ),
          const SizedBox(height: 12),
          Divider(color: BfPalette.border(isDark), height: 1),
          const SizedBox(height: 6),
          for (final BotItem b in members)
            ListTile(
              dense: true,
              contentPadding: const EdgeInsets.symmetric(horizontal: 4),
              leading: PlushAvatar(
                accentColor: Color(b.accentColorValue),
                label: b.name,
                avatarJson: b.avatarJson,
                size: 32,
              ),
              title: Text(
                b.name,
                style: TextStyle(
                  fontSize: 13,
                  fontWeight: FontWeight.w600,
                  color: primaryFg,
                ),
              ),
              subtitle: Text(
                '${ModelTierSelectionHelper.vendorSpecFor(b.vendorId, catalogVendors: catalogVendors).shortLabel} · '
                '${formatComposerModelPill(b.vendorId, b.modelId, b.reasoningTier, catalogVendors: catalogVendors, serviceTier: b.serviceTier)}',
                style: TextStyle(fontSize: 11.5, color: secondaryFg),
              ),
            ),
        ],
      ),
    );
  }
}
