// ignore: deprecated_member_use
import 'package:flutter/material.dart';

import '../theme/bf_ui_primitives.dart';
import 'plush_compositor.dart';

/// Compact Desktop-aligned Plush customization panel (mirrors `BotPlushTabs.svelte`):
/// Shape (9 silhouettes), body color palette, eye expressions, eyewear & accessories.
/// Uses functional [onUpdateLook] so rapid same-frame multi-taps never lose state.
class PlushLookPicker extends StatelessWidget {
  const PlushLookPicker({
    super.key,
    required this.look,
    required this.onUpdateLook,
  });

  final PlushLook look;
  final void Function(PlushLook Function(PlushLook current) updater)
      onUpdateLook;

  void _toggleAccessory(String accId) {
    final String? slot = PlushLook.accessorySlots[accId];
    onUpdateLook((PlushLook cur) {
      final List<String> next = List<String>.from(cur.accessories);
      if (next.contains(accId)) {
        next.remove(accId);
      } else {
        if (slot != null) {
          next.removeWhere((String id) => PlushLook.accessorySlots[id] == slot);
        }
        next.add(accId);
      }
      return cur.copyWith(accessories: next);
    });
  }

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final TextStyle sectionStyle = TextStyle(
      fontSize: 12,
      fontWeight: FontWeight.w600,
      color: secondaryFg,
    );

    return Column(
      crossAxisAlignment: CrossAxisAlignment.stretch,
      children: <Widget>[
        Text('身形（9 套毛绒轮廓）', style: sectionStyle),
        const SizedBox(height: 6),
        Wrap(
          spacing: 6,
          runSpacing: 6,
          children: PlushLook.allShapes.map((String shape) {
            return BfSelectPill(
              key: Key('plush_shape_$shape'),
              label: PlushLook.shapeLabels[shape] ?? shape,
              selected: look.shape == shape,
              compact: true,
              onTap: () =>
                  onUpdateLook((PlushLook cur) => cur.copyWith(shape: shape)),
            );
          }).toList(),
        ),
        const SizedBox(height: 10),
        Text('毛色色盘', style: sectionStyle),
        const SizedBox(height: 6),
        Wrap(
          spacing: 8,
          runSpacing: 8,
          children: PlushLook.bodyPalette.map((String hex) {
            final bool selected =
                look.color.toUpperCase() == hex.toUpperCase();
            return GestureDetector(
              key: Key('plush_color_$hex'),
              onTap: () =>
                  onUpdateLook((PlushLook cur) => cur.copyWith(color: hex)),
              child: Container(
                width: 30,
                height: 30,
                decoration: BoxDecoration(
                  color: PlushLook.parseHexColor(hex),
                  shape: BoxShape.circle,
                  border: Border.all(
                    color: selected
                        ? Theme.of(context).colorScheme.onSurface
                        : Colors.transparent,
                    width: 2.5,
                  ),
                ),
              ),
            );
          }).toList(),
        ),
        const SizedBox(height: 10),
        Text('眼睛表情', style: sectionStyle),
        const SizedBox(height: 6),
        Wrap(
          spacing: 6,
          runSpacing: 6,
          children: PlushLook.allEyes.map((String eyes) {
            return BfSelectPill(
              key: Key('plush_eyes_$eyes'),
              label: PlushLook.eyeLabels[eyes] ?? eyes,
              selected: look.eyes == eyes,
              compact: true,
              onTap: () =>
                  onUpdateLook((PlushLook cur) => cur.copyWith(eyes: eyes)),
            );
          }).toList(),
        ),
        const SizedBox(height: 10),
        Text('眼镜与配饰（头/颈/身分区）', style: sectionStyle),
        const SizedBox(height: 6),
        Wrap(
          spacing: 6,
          runSpacing: 6,
          children: <Widget>[
            BfSelectPill(
              label: '无眼镜',
              selected: look.eyewear == null,
              compact: true,
              onTap: () => onUpdateLook(
                (PlushLook cur) => cur.copyWith(clearEyewear: true),
              ),
            ),
            BfSelectPill(
              key: const Key('plush_eyewear_round'),
              label: '圆框眼镜',
              selected: look.eyewear == 'round',
              compact: true,
              onTap: () => onUpdateLook(
                (PlushLook cur) => cur.copyWith(eyewear: 'round'),
              ),
            ),
            BfSelectPill(
              key: const Key('plush_eyewear_square'),
              label: '方框眼镜',
              selected: look.eyewear == 'square',
              compact: true,
              onTap: () => onUpdateLook(
                (PlushLook cur) => cur.copyWith(eyewear: 'square'),
              ),
            ),
            for (final String accId in PlushLook.accessorySlots.keys)
              BfSelectPill(
                key: Key('plush_acc_$accId'),
                label: PlushLook.accessoryLabels[accId] ?? accId,
                selected: look.accessories.contains(accId),
                compact: true,
                onTap: () => _toggleAccessory(accId),
              ),
          ],
        ),
      ],
    );
  }
}
