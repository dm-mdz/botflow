import 'dart:convert';
import 'dart:typed_data';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../state/account_state.dart';
import '../state/app_providers.dart';
import '../theme/bf_ui_primitives.dart';
import 'bf_top_toast.dart';
import 'desktop_modal_frame.dart';
import 'plush_avatar.dart';
import 'plush_compositor.dart';

/// 3-mode personal account avatar: uploaded Base64 image, custom Plush look, or clean initial.
class AccountAvatar extends StatelessWidget {
  const AccountAvatar({
    super.key,
    required this.accountName,
    required this.avatarJson,
    this.size = 40,
    this.onTap,
  });

  final String accountName;
  final String avatarJson;
  final double size;
  final VoidCallback? onTap;

  Widget _buildInitial(BuildContext context) {
    final String clean = accountName.trim();
    final String initial = clean.isEmpty ? 'U' : clean.substring(0, 1).toUpperCase();
    final ColorScheme scheme = Theme.of(context).colorScheme;
    return Container(
      key: const Key('account_avatar_initial'),
      width: size,
      height: size,
      decoration: BoxDecoration(
        color: scheme.primaryContainer,
        shape: BoxShape.circle,
        border: Border.all(color: scheme.primary.withAlpha(110)),
      ),
      alignment: Alignment.center,
      child: Text(
        initial,
        style: TextStyle(
          fontSize: (size * 0.40).clamp(12.0, 24.0),
          fontWeight: FontWeight.w700,
          color: scheme.onPrimaryContainer,
        ),
      ),
    );
  }

  Widget _buildBody(BuildContext context) {
    final String trimmed = avatarJson.trim();
    if (trimmed.startsWith('{')) {
      try {
        final Object? decoded = jsonDecode(trimmed);
        if (decoded is Map<Object?, Object?>) {
          final String kind = (decoded['kind'] ?? '').toString().trim();
          final String b64 = (decoded['data_b64'] ?? decoded['dataB64'] ?? '').toString().trim();
          if (kind == 'image' && b64.isNotEmpty) {
            final Uint8List bytes = base64Decode(b64);
            if (bytes.isNotEmpty) {
              return ClipOval(
                key: const Key('account_avatar_image'),
                child: Image.memory(
                  bytes,
                  width: size,
                  height: size,
                  fit: BoxFit.cover,
                  gaplessPlayback: true,
                  errorBuilder: (_, __, ___) => _buildInitial(context),
                ),
              );
            }
          }
          final PlushLook? plush = PlushLook.tryParseAvatarJson(trimmed);
          if (plush != null) {
            return Container(
              key: const Key('account_avatar_plush'),
              width: size,
              height: size,
              decoration: BoxDecoration(
                color: BfPalette.cardSubtle(BfPalette.isDark(context)),
                shape: BoxShape.circle,
                border: Border.all(color: BfPalette.border(BfPalette.isDark(context))),
              ),
              alignment: Alignment.center,
              child: PlushAvatar(
                accentColor: plush.bodyColor,
                label: accountName,
                avatarJson: trimmed,
                size: size * 0.88,
              ),
            );
          }
        }
      } on Object {
        return _buildInitial(context);
      }
    }
    return _buildInitial(context);
  }

  @override
  Widget build(BuildContext context) {
    final Widget body = _buildBody(context);
    if (onTap == null) {
      return body;
    }
    return GestureDetector(
      key: const Key('account_avatar_tap_target'),
      onTap: onTap,
      behavior: HitTestBehavior.opaque,
      child: body,
    );
  }
}

/// Account avatar customization sheet wired to `dev.account.avatar_set(6424)`.
class AccountAvatarEditorSheet extends ConsumerStatefulWidget {
  const AccountAvatarEditorSheet({super.key});

  static Future<bool?> show(BuildContext context) {
    return showBfAdaptiveModal<bool>(
      context: context,
      maxWidth: 480,
      maxHeightFactor: 0.78,
      builder: (_) => const AccountAvatarEditorSheet(),
    );
  }

  @override
  ConsumerState<AccountAvatarEditorSheet> createState() =>
      _AccountAvatarEditorSheetState();
}

class _AccountAvatarEditorSheetState
    extends ConsumerState<AccountAvatarEditorSheet> {
  late String _mode; // 'plush' | 'initial'
  late PlushLook _look;
  bool _saving = false;

  @override
  void initState() {
    super.initState();
    final AccountState acct = ref.read(accountProvider);
    final PlushLook? parsed = PlushLook.tryParseAvatarJson(acct.avatarJson);
    _mode = parsed != null ? 'plush' : 'initial';
    _look = parsed ??
        const PlushLook(shape: 'cloud', color: '#F97316', eyes: 'smile');
  }

  String get _previewJson =>
      _mode == 'plush' ? _look.toAvatarJson(kind: 'plush') : '';

  Future<void> _save() async {
    setState(() => _saving = true);
    final bool ok = await ref
        .read(accountProvider.notifier)
        .setAccountAvatar(_previewJson);
    if (!mounted) {
      return;
    }
    setState(() => _saving = false);
    if (ok && Navigator.of(context).canPop()) {
      Navigator.of(context).pop(true);
    } else if (!ok) {
      showBfTopToast(context, '保存头像失败，请重试', kind: BfToastKind.error);
    }
  }

  @override
  Widget build(BuildContext context) {
    final AccountState acct = ref.watch(accountProvider);
    return BfDesktopModalFrame(
      key: const Key('account_avatar_editor_sheet'),
      wrapInDialog: false,
      title: '编辑个人账号头像',
      maxWidth: 480,
      footerKey: const Key('account_avatar_bottom_bar'),
      scrollable: false,
      contentPadding: EdgeInsets.zero,
      actions: <Widget>[
        BfModalButton.secondary(
          label: '取消',
          onPressed: _saving ? null : () => Navigator.of(context).maybePop(false),
        ),
        BfModalButton.primary(
          key: const Key('account_avatar_save_btn'),
          label: _saving ? '保存中…' : '保存',
          onPressed: _saving ? null : _save,
        ),
      ],
      child: ListView(
        padding: const EdgeInsets.fromLTRB(18, 14, 18, 18),
        children: <Widget>[
          Center(
            child: AccountAvatar(
              accountName: acct.accountName,
              avatarJson: _previewJson,
              size: 84,
            ),
          ),
          const SizedBox(height: 14),
          BfPillSegmentedControl<String>(
            segments: const <BfPillSegment<String>>[
              BfPillSegment<String>(value: 'plush', label: '毛绒形象'),
              BfPillSegment<String>(value: 'initial', label: '首字母徽标'),
            ],
            selected: _mode,
            invertedActive: true,
            onChanged: (String next) => setState(() => _mode = next),
          ),
          if (_mode == 'plush') ...<Widget>[
            const SizedBox(height: 14),
            Text('身形', style: Theme.of(context).textTheme.titleSmall),
            const SizedBox(height: 6),
            Wrap(
              spacing: 6,
              runSpacing: 6,
              children: PlushLook.allShapes.map((String shape) {
                return BfSelectPill(
                  label: PlushLook.shapeLabels[shape] ?? shape,
                  selected: _look.shape == shape,
                  onTap: () =>
                      setState(() => _look = _look.copyWith(shape: shape)),
                );
              }).toList(),
            ),
            const SizedBox(height: 12),
            Text('颜色', style: Theme.of(context).textTheme.titleSmall),
            const SizedBox(height: 6),
            Wrap(
              spacing: 8,
              runSpacing: 8,
              children: PlushLook.bodyPalette.map((String hex) {
                final bool sel = _look.color.toUpperCase() == hex.toUpperCase();
                return GestureDetector(
                  onTap: () => setState(() => _look = _look.copyWith(color: hex)),
                  child: Container(
                    width: 28,
                    height: 28,
                    decoration: BoxDecoration(
                      color: PlushLook.parseHexColor(hex),
                      shape: BoxShape.circle,
                      border: Border.all(
                        color: sel
                            ? Theme.of(context).colorScheme.onSurface
                            : Colors.transparent,
                        width: 2.5,
                      ),
                    ),
                  ),
                );
              }).toList(),
            ),
            const SizedBox(height: 12),
            Text('眼睛', style: Theme.of(context).textTheme.titleSmall),
            const SizedBox(height: 6),
            Wrap(
              spacing: 6,
              runSpacing: 6,
              children: PlushLook.allEyes.map((String eye) {
                return BfSelectPill(
                  label: PlushLook.eyeLabels[eye] ?? eye,
                  selected: _look.eyes == eye,
                  onTap: () =>
                      setState(() => _look = _look.copyWith(eyes: eye)),
                );
              }).toList(),
            ),
          ],
        ],
      ),
    );
  }
}
