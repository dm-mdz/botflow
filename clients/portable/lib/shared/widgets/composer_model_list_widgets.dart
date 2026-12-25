part of 'composer_model_popover.dart';

/// Resolved vendor group rendered inside [ComposerModelPopover].
class ResolvedVendorGroup {
  const ResolvedVendorGroup({
    required this.vendor,
    required this.bases,
    required this.quotaBadge,
  });

  final VendorSpec vendor;
  final List<AggregatedBaseModel> bases;
  final String quotaBadge;
}

typedef _ResolvedVendorGroup = ResolvedVendorGroup;

extension _ComposerModelPopoverListBuilders on _ComposerModelPopoverState {
  Widget _buildModelRows({
    required BuildContext context,
    required BotItem liveBot,
    required ResolvedVendorGroup grp,
    required AggregatedBaseModel? activeBase,
    required ModelVisibilityState vis,
    required List<VendorSpec> catalogVendors,
  }) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color mutedFg = BfPalette.textMuted(isDark);

    return Column(
      mainAxisSize: MainAxisSize.min,
      crossAxisAlignment: CrossAxisAlignment.stretch,
      children: <Widget>[
        for (int i = 0; i < grp.bases.length; i++)
          () {
            final AggregatedBaseModel base = grp.bases[i];
            final bool isSelected = grp.vendor.id == _vendorId &&
                activeBase != null &&
                activeBase.baseId == base.baseId;
            final bool isHidden = !_isBaseVisible(vis, grp.vendor.id, base);

            return Padding(
              padding: EdgeInsets.only(bottom: i == grp.bases.length - 1 ? 0 : 2),
              child: Material(
                color: isSelected
                    ? BfPalette.sky.withValues(alpha: isDark ? 0.16 : 0.10)
                    : Colors.transparent,
                shape: RoundedRectangleBorder(
                  borderRadius: BorderRadius.circular(8),
                  side: BorderSide(
                    color: isSelected
                        ? BfPalette.sky.withValues(alpha: 0.32)
                        : Colors.transparent,
                  ),
                ),
                clipBehavior: Clip.antiAlias,
                child: InkWell(
                  key: Key('model_opt_${base.baseId}'),
                  onTap: () => _handlePickBase(liveBot, grp.vendor, base, catalogVendors),
                  child: Padding(
                    padding: const EdgeInsets.symmetric(horizontal: 10, vertical: 7.5),
                    child: Row(
                      children: <Widget>[
                        Expanded(
                          child: Text(
                            base.label,
                            maxLines: 1,
                            overflow: TextOverflow.ellipsis,
                            style: TextStyle(
                              fontSize: 13,
                              fontWeight: isSelected ? FontWeight.w600 : FontWeight.w500,
                              color: isSelected ? BfPalette.sky : primaryFg,
                            ),
                          ),
                        ),
                        if (isHidden) ...<Widget>[
                          const SizedBox(width: 6),
                          Container(
                            key: const Key('composer_model_hidden_badge'),
                            padding: const EdgeInsets.symmetric(horizontal: 5.5, vertical: 1),
                            decoration: BoxDecoration(
                              color: BfPalette.cardElevated(isDark),
                              borderRadius: BorderRadius.circular(999),
                              border: Border.all(color: BfPalette.borderSubtle(isDark)),
                            ),
                            child: Text('已隐藏', style: TextStyle(fontSize: 10, color: mutedFg)),
                          ),
                        ],
                        if (base.tiers.length > 1) ...<Widget>[
                          const SizedBox(width: 6),
                          Text(
                            '${base.tiers.length} 档思考',
                            style: TextStyle(fontSize: 11, fontFamily: 'monospace', color: mutedFg),
                          ),
                        ],
                        if (isSelected) ...<Widget>[
                          const SizedBox(width: 6),
                          const BfLinearIcon(BfIconKind.check, size: 14, color: BfPalette.sky),
                        ],
                      ],
                    ),
                  ),
                ),
              ),
            );
          }(),
      ],
    );
  }

  Widget _buildVendorGroup({
    required BuildContext context,
    required BotItem liveBot,
    required ResolvedVendorGroup grp,
    required bool isMultiVendor,
    required bool isExpanded,
    required AggregatedBaseModel? activeBase,
    required ModelVisibilityState vis,
    required List<VendorSpec> catalogVendors,
  }) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color mutedFg = BfPalette.textMuted(isDark);
    final bool isCurrentVendor = grp.vendor.id == _vendorId;

    return Column(
      key: Key('model_vendor_group_${grp.vendor.id}'),
      mainAxisSize: MainAxisSize.min,
      crossAxisAlignment: CrossAxisAlignment.stretch,
      children: <Widget>[
        if (isMultiVendor)
          Material(
            color: BfPalette.cardElevated(isDark),
            shape: RoundedRectangleBorder(
              borderRadius: BorderRadius.circular(9),
              side: BorderSide(
                color: isExpanded
                    ? BfPalette.sky.withValues(alpha: 0.28)
                    : BfPalette.borderSubtle(isDark),
              ),
            ),
            clipBehavior: Clip.antiAlias,
            child: InkWell(
              key: Key('model_vendor_toggle_${grp.vendor.id}'),
              onTap: () => _toggleVendorExpansion(grp.vendor.id, isExpanded),
              child: Padding(
                padding: const EdgeInsets.symmetric(horizontal: 9, vertical: 7),
                child: Row(
                  children: <Widget>[
                    BfLinearIcon(
                      isExpanded ? BfIconKind.chevronDown : BfIconKind.chevronRight,
                      size: 13.5,
                      color: isExpanded ? primaryFg : mutedFg,
                    ),
                    const SizedBox(width: 6),
                    Expanded(
                      child: Row(
                        children: <Widget>[
                          Flexible(
                            child: Text(
                              grp.vendor.label,
                              maxLines: 1,
                              overflow: TextOverflow.ellipsis,
                              style: TextStyle(fontSize: 12.5, fontWeight: FontWeight.w600, color: primaryFg),
                            ),
                          ),
                          if (isCurrentVendor) ...<Widget>[
                            const SizedBox(width: 6),
                            Container(
                              key: Key('model_vendor_current_badge_${grp.vendor.id}'),
                              padding: const EdgeInsets.symmetric(horizontal: 6, vertical: 1),
                              decoration: BoxDecoration(
                                color: BfPalette.sky.withValues(alpha: isDark ? 0.20 : 0.12),
                                borderRadius: BorderRadius.circular(999),
                              ),
                              child: const Text(
                                '当前',
                                style: TextStyle(fontSize: 10, fontWeight: FontWeight.w600, color: BfPalette.sky),
                              ),
                            ),
                          ],
                        ],
                      ),
                    ),
                    const SizedBox(width: 6),
                    if (grp.quotaBadge.isNotEmpty) ...<Widget>[
                      Text(
                        grp.quotaBadge,
                        style: TextStyle(fontSize: 10.5, fontFamily: 'monospace', color: mutedFg),
                      ),
                      const SizedBox(width: 6),
                    ],
                    Text(
                      '${grp.bases.length} 个模型',
                      style: TextStyle(fontSize: 10.5, fontFamily: 'monospace', color: mutedFg),
                    ),
                  ],
                ),
              ),
            ),
          )
        else
          Padding(
            padding: const EdgeInsets.fromLTRB(4, 0, 4, 4),
            child: Row(
              children: <Widget>[
                Expanded(
                  child: Text(
                    grp.vendor.label,
                    maxLines: 1,
                    overflow: TextOverflow.ellipsis,
                    style: TextStyle(fontSize: 11.5, fontWeight: FontWeight.w600, color: mutedFg),
                  ),
                ),
                if (grp.quotaBadge.isNotEmpty)
                  Text(
                    grp.quotaBadge,
                    style: TextStyle(fontSize: 10.5, fontFamily: 'monospace', color: mutedFg),
                  ),
              ],
            ),
          ),
        if (isExpanded)
          Padding(
            key: Key('model_vendor_body_${grp.vendor.id}'),
            padding: EdgeInsets.only(top: isMultiVendor ? 4 : 0),
            child: _buildModelRows(
              context: context,
              liveBot: liveBot,
              grp: grp,
              activeBase: activeBase,
              vis: vis,
              catalogVendors: catalogVendors,
            ),
          ),
      ],
    );
  }
}
