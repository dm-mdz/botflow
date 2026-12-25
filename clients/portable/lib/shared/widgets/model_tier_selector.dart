// ignore: deprecated_member_use
import 'package:flutter/material.dart';

import '../proto/gen/vendors.gen.dart';
import '../state/cluster_state.dart';
import '../state/model_tier_aggregator.dart';
import '../state/workspace_state.dart';
import '../theme/bf_ui_primitives.dart';
import 'composer_perm_popover.dart';
import 'model_tier_selector_parts.dart';

export 'model_tier_selector_parts.dart';

/// Unified model, reasoning-tier (including `agy.xhigh`), service-tier, and permission
/// selector section used by Bot editor (`PlushEditorSheet`).
///
/// - When `vendorGroups.length <= 1`, models render flat without accordion chrome.
/// - When `vendorGroups.length > 1`, vendors render as a single-open accordion:
///   only the currently selected vendor is expanded by default, and tapping another
///   vendor header expands that vendor while collapsing the rest.
class ModelTierSelectorSection extends StatefulWidget {
  const ModelTierSelectorSection({
    super.key,
    required this.vendorId,
    required this.modelId,
    required this.reasoningTier,
    required this.serviceTier,
    required this.permMode,
    this.vendorGroups,
    this.showVendorDropdown = false,
    this.onVendorChanged,
    this.onVendorModelSelected,
    this.onVendorModelTierSelected,
    required this.onModelChanged,
    required this.onReasoningTierChanged,
    required this.onServiceTierChanged,
    required this.onPermModeChanged,
    this.isModelVisible,
    this.execDeviceNodes,
    this.activeExecDeviceId,
    this.onSelectExecDevice,
    this.execDeviceSwitching = false,
  });

  final String vendorId;
  final String modelId;
  final String reasoningTier;
  final String serviceTier;
  final String permMode;
  final List<VendorSpec>? vendorGroups;
  final bool showVendorDropdown;
  final ValueChanged<String>? onVendorChanged;
  final void Function(String vendorId, String modelId)? onVendorModelSelected;
  final void Function(String vendorId, String modelId, String reasoningTier)?
      onVendorModelTierSelected;
  final ValueChanged<String> onModelChanged;
  final ValueChanged<String> onReasoningTierChanged;
  final ValueChanged<String> onServiceTierChanged;
  final ValueChanged<String> onPermModeChanged;

  /// Optional cross-device visibility predicate (`BF-483` `modelVisibilityProvider`).
  /// Currently selected `(vendorId, modelId)` is ALWAYS kept visible so selection
  /// never dangles.
  final bool Function(String vendorId, String modelId)? isModelVisible;

  /// Optional desktop compute nodes for the icon-free collapsible「工作设备」
  /// accordion directly below「思考强度」(`BF-481`).
  final List<ClusterNode>? execDeviceNodes;
  final String? activeExecDeviceId;
  final ValueChanged<ClusterNode>? onSelectExecDevice;
  final bool execDeviceSwitching;

  static String baseModelLabel(String displayName) =>
      stripModelTierSuffix(displayName);

  /// Deduplicates same-base model variants (e.g. `Model (Low)` / `Model (High)`)
  /// into a single selectable base model entry while preserving the selected variant.
  static List<VendorModelSpec> deduplicateBaseModels(
    List<VendorModelSpec> models,
    String activeModelId,
  ) {
    final Map<String, VendorModelSpec> grouped = <String, VendorModelSpec>{};
    for (final VendorModelSpec m in models) {
      final String key = baseModelLabel(m.displayName).toLowerCase();
      if (!grouped.containsKey(key) || m.id == activeModelId) {
        grouped[key] = m;
      }
    }
    return grouped.values.toList();
  }

  @override
  State<ModelTierSelectorSection> createState() =>
      _ModelTierSelectorSectionState();
}

class _ModelTierSelectorSectionState extends State<ModelTierSelectorSection> {
  String? _expandedVendorId;
  bool _execDeviceExpanded = false;

  String get _canonicalVendorId => ModelTierSelectionHelper.vendorSpecFor(
        widget.vendorId,
        catalogVendors: widget.vendorGroups,
      ).id;

  @override
  void initState() {
    super.initState();
    _expandedVendorId = _canonicalVendorId;
  }

  @override
  void didUpdateWidget(covariant ModelTierSelectorSection oldWidget) {
    super.didUpdateWidget(oldWidget);
    final String prevId = ModelTierSelectionHelper.vendorSpecFor(
      oldWidget.vendorId,
      catalogVendors: oldWidget.vendorGroups,
    ).id;
    final String nextId = _canonicalVendorId;
    if (prevId != nextId) {
      _expandedVendorId = nextId;
    }
  }

  bool _isBaseVisible(String vendorId, AggregatedBaseModel base) {
    final bool Function(String, String)? pred = widget.isModelVisible;
    if (pred == null) {
      return true;
    }
    if (!pred(vendorId, base.baseId)) {
      return false;
    }
    if (base.modelIds.isNotEmpty &&
        base.modelIds.every((String id) => !pred(vendorId, id))) {
      return false;
    }
    return true;
  }

  List<AggregatedBaseModel> _visibleBasesForGroup(
    VendorSpec grp,
    NormalizedModelTierSelection normalized,
  ) {
    final List<AggregatedBaseModel> bases = aggregateVendorBaseModels(grp);
    final AggregatedBaseModel? activeBase = grp.id == normalized.vendorId
        ? findBaseModelForId(bases, normalized.modelId)
        : null;
    return bases.where((AggregatedBaseModel b) {
      final bool isSelected =
          activeBase != null && activeBase.baseId == b.baseId;
      return isSelected || _isBaseVisible(grp.id, b);
    }).toList();
  }

  List<VendorSpec> _effectiveVendorGroups(
    VendorSpec currentVendor,
    NormalizedModelTierSelection normalized,
  ) {
    final List<VendorSpec> source;
    if (widget.vendorGroups != null && widget.vendorGroups!.isNotEmpty) {
      source = widget.vendorGroups!;
    } else if (widget.showVendorDropdown ||
        widget.onVendorChanged != null ||
        widget.onVendorModelSelected != null ||
        widget.onVendorModelTierSelected != null) {
      source = bfVendors;
    } else {
      return <VendorSpec>[currentVendor];
    }

    final List<VendorSpec> deduped = <VendorSpec>[];
    final Set<String> seen = <String>{};
    for (final VendorSpec spec in source) {
      if (seen.add(spec.id)) {
        deduped.add(spec);
      }
    }
    if (!seen.contains(currentVendor.id)) {
      deduped.insert(0, currentVendor);
    }
    // Hide vendors with 0 visible models (including empty-model vendors and fully hidden vendors).
    return deduped
        .where((VendorSpec spec) =>
            _visibleBasesForGroup(spec, normalized).isNotEmpty)
        .toList();
  }

  void _handleBaseTap(
    VendorSpec grp,
    AggregatedBaseModel base,
    NormalizedModelTierSelection normalized,
  ) {
    final String desiredTier = grp.id == normalized.vendorId
        ? normalized.reasoningTier
        : grp.defaultTier;
    final ({String modelId, String tier}) resolved =
        resolveModelIdForTier(base, desiredTier, base.defaultModelId);
    final String nextTier =
        resolved.tier.isNotEmpty ? resolved.tier : grp.defaultTier;
    if (widget.onVendorModelTierSelected != null) {
      widget.onVendorModelTierSelected!(grp.id, resolved.modelId, nextTier);
      return;
    }
    if (grp.id == normalized.vendorId) {
      widget.onModelChanged(resolved.modelId);
      if (nextTier.isNotEmpty && nextTier != normalized.reasoningTier) {
        widget.onReasoningTierChanged(nextTier);
      }
      return;
    }
    if (widget.onVendorModelSelected != null) {
      widget.onVendorModelSelected!(grp.id, resolved.modelId);
      return;
    }
    widget.onVendorChanged?.call(grp.id);
    widget.onModelChanged(resolved.modelId);
  }

  void _handleTierTap(
    AggregatedBaseModel? activeBase,
    String tier,
    NormalizedModelTierSelection normalized,
  ) {
    if (activeBase != null && activeBase.isSiblingMapped) {
      final ({String modelId, String tier}) resolved =
          resolveModelIdForTier(activeBase, tier, normalized.modelId);
      if (widget.onVendorModelTierSelected != null) {
        widget.onVendorModelTierSelected!(
          normalized.vendorId,
          resolved.modelId,
          resolved.tier,
        );
        return;
      }
      if (resolved.modelId != normalized.modelId) {
        widget.onModelChanged(resolved.modelId);
      }
      widget.onReasoningTierChanged(resolved.tier);
      return;
    }
    widget.onReasoningTierChanged(tier.trim().toLowerCase());
  }

  Widget _buildModelChips(
    VendorSpec grp,
    NormalizedModelTierSelection normalized,
  ) {
    final List<AggregatedBaseModel> visibleBases =
        _visibleBasesForGroup(grp, normalized);
    if (visibleBases.isEmpty) {
      return const Text(
        '所有模型均已隐藏，可在设置 → Bot 模型与权限中恢复显示',
        key: Key('model_selector_all_hidden_hint'),
        style: TextStyle(fontSize: 11.5, color: Color(0xFF71717A)),
      );
    }
    final AggregatedBaseModel? activeBase = grp.id == normalized.vendorId
        ? findBaseModelForId(visibleBases, normalized.modelId)
        : null;
    return Wrap(
      spacing: 6,
      runSpacing: 6,
      children: visibleBases.map((AggregatedBaseModel base) {
        final bool isSelected =
            activeBase != null && activeBase.baseId == base.baseId;
        final bool hiddenNow = !_isBaseVisible(grp.id, base);
        return BfSelectPill(
          key: Key('model_opt_${base.baseId}'),
          label: hiddenNow ? '${base.label} · 已隐藏' : base.label,
          selected: isSelected,
          onTap: () => _handleBaseTap(grp, base, normalized),
        );
      }).toList(),
    );
  }

  Widget _buildVendorAccordion(
    BuildContext context,
    List<VendorSpec> groups,
    NormalizedModelTierSelection normalized,
  ) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final Color borderColor = BfPalette.border(isDark);
    final Color subtleBg = BfPalette.cardSubtle(isDark);

    return Column(
      key: const Key('model_vendor_accordion'),
      crossAxisAlignment: CrossAxisAlignment.stretch,
      children: <Widget>[
        for (int i = 0; i < groups.length; i++)
          () {
            final VendorSpec grp = groups[i];
            final bool isCurrent = grp.id == normalized.vendorId;
            final bool isExpanded = _expandedVendorId == grp.id;
            final List<AggregatedBaseModel> uniqueModels =
                _visibleBasesForGroup(grp, normalized);
            return Padding(
              padding: EdgeInsets.only(bottom: i == groups.length - 1 ? 0 : 6),
              child: Container(
                key: Key('model_vendor_group_${grp.id}'),
                decoration: BoxDecoration(
                  color: BfPalette.card(isDark),
                  borderRadius: BorderRadius.circular(12),
                  border: Border.all(
                    color: isCurrent
                        ? BfPalette.sky.withAlpha(110)
                        : borderColor,
                  ),
                ),
                child: Column(
                  crossAxisAlignment: CrossAxisAlignment.stretch,
                  children: <Widget>[
                    InkWell(
                      key: Key('model_vendor_toggle_${grp.id}'),
                      borderRadius: BorderRadius.circular(12),
                      onTap: () => setState(() {
                        _expandedVendorId = isExpanded ? null : grp.id;
                      }),
                      child: Padding(
                        padding: const EdgeInsets.symmetric(
                          horizontal: 11,
                          vertical: 9,
                        ),
                        child: Row(
                          children: <Widget>[
                            AnimatedRotation(
                              duration: const Duration(milliseconds: 160),
                              turns: isExpanded ? 0.5 : 0.0,
                              child: BfLinearIcon(
                                BfIconKind.chevronDown,
                                size: 13,
                                color: secondaryFg,
                              ),
                            ),
                            const SizedBox(width: 8),
                            Expanded(
                              child: Row(
                                children: <Widget>[
                                  Flexible(
                                    child: Text(
                                      grp.label,
                                      maxLines: 1,
                                      overflow: TextOverflow.ellipsis,
                                      style: TextStyle(
                                        fontSize: 13,
                                        fontWeight: FontWeight.w600,
                                        color: primaryFg,
                                      ),
                                    ),
                                  ),
                                  if (isCurrent) ...<Widget>[
                                    const SizedBox(width: 6),
                                    Container(
                                      key: Key(
                                        'model_vendor_current_badge_${grp.id}',
                                      ),
                                      padding: const EdgeInsets.symmetric(
                                        horizontal: 6,
                                        vertical: 1.5,
                                      ),
                                      decoration: BoxDecoration(
                                        color: BfPalette.sky.withAlpha(26),
                                        borderRadius: BorderRadius.circular(99),
                                      ),
                                      child: const Text(
                                        '当前',
                                        style: TextStyle(
                                          fontSize: 10.5,
                                          fontWeight: FontWeight.w600,
                                          color: BfPalette.sky,
                                        ),
                                      ),
                                    ),
                                  ],
                                ],
                              ),
                            ),
                            const SizedBox(width: 8),
                            Container(
                              padding: const EdgeInsets.symmetric(
                                horizontal: 6,
                                vertical: 1.5,
                              ),
                              decoration: BoxDecoration(
                                color: subtleBg,
                                borderRadius: BorderRadius.circular(99),
                              ),
                              child: Text(
                                '${uniqueModels.length} 个模型',
                                style: TextStyle(
                                  fontSize: 10.5,
                                  color: secondaryFg,
                                ),
                              ),
                            ),
                          ],
                        ),
                      ),
                    ),
                    if (isExpanded)
                      Padding(
                        key: Key('model_vendor_body_${grp.id}'),
                        padding: const EdgeInsets.fromLTRB(11, 0, 11, 10),
                        child: Column(
                          crossAxisAlignment: CrossAxisAlignment.stretch,
                          children: <Widget>[
                            Divider(color: borderColor, height: 1),
                            const SizedBox(height: 8),
                            _buildModelChips(grp, normalized),
                          ],
                        ),
                      ),
                  ],
                ),
              ),
            );
          }(),
      ],
    );
  }

  VendorSpec _resolveActiveVendor() {
    final String lower = normalizeCatalogVendorId(widget.vendorId);
    final List<VendorSpec>? passed = widget.vendorGroups;
    if (passed != null) {
      for (final VendorSpec spec in passed) {
        if (spec.id.toLowerCase() == lower) {
          return spec;
        }
      }
    }
    return ModelTierSelectionHelper.vendorSpecFor(
      widget.vendorId,
      catalogVendors: passed,
    );
  }

  @override
  Widget build(BuildContext context) {
    final VendorSpec vendor = _resolveActiveVendor();
    final NormalizedModelTierSelection normalized =
        ModelTierSelectionHelper.normalize(
      vendorId: widget.vendorId,
      modelId: widget.modelId,
      reasoningTier: widget.reasoningTier,
      serviceTier: widget.serviceTier,
      permMode: widget.permMode,
      vendorSpec: vendor,
    );
    final List<VendorSpec> groups =
        _effectiveVendorGroups(vendor, normalized);
    final List<AggregatedBaseModel> activeBases =
        aggregateVendorBaseModels(vendor);
    final AggregatedBaseModel? activeBase =
        findBaseModelForId(activeBases, normalized.modelId);
    final List<String> tierChoices =
        activeBase != null ? activeBase.tiers : vendor.reasoningTiers;
    final List<ClusterNode> computers = (widget.execDeviceNodes ?? const <ClusterNode>[])
        .where((ClusterNode n) => n.isComputer)
        .toList();

    return Column(
      crossAxisAlignment: CrossAxisAlignment.stretch,
      children: <Widget>[
        Text(
          groups.length > 1
              ? '选择模型（按厂商折叠）'
              : '选择模型（${(groups.isNotEmpty ? groups.first : vendor).label}）',
          style: Theme.of(context).textTheme.titleSmall,
        ),
        const SizedBox(height: 6),
        if (groups.length > 1)
          _buildVendorAccordion(context, groups, normalized)
        else
          _buildModelChips(groups.isNotEmpty ? groups.first : vendor, normalized),
        if (tierChoices.length > 1) ...<Widget>[
          const SizedBox(height: 10),
          ModelThinkingTierFooter(
            isDark: BfPalette.isDark(context),
            tierChoices: tierChoices,
            selectedTier: normalized.reasoningTier,
            onSelectTier: (String tier) =>
                _handleTierTap(activeBase, tier, normalized),
          ),
        ],
        if (computers.isNotEmpty) ...<Widget>[
          const SizedBox(height: 8),
          ModelExecDeviceAccordion(
            isDark: BfPalette.isDark(context),
            activeVendorId: normalized.vendorId,
            computers: computers,
            activeExecDeviceId: widget.activeExecDeviceId ?? '',
            expanded: _execDeviceExpanded,
            switching: widget.execDeviceSwitching,
            onToggleExpanded: () =>
                setState(() => _execDeviceExpanded = !_execDeviceExpanded),
            onSelectExecDevice: widget.onSelectExecDevice,
          ),
        ],
        if (vendor.supportsFast && vendor.serviceTiers.isNotEmpty) ...<Widget>[
          const SizedBox(height: 12),
          Text('服务档位', style: Theme.of(context).textTheme.titleSmall),
          const SizedBox(height: 6),
          Wrap(
            spacing: 6,
            runSpacing: 6,
            children: vendor.serviceTiers.map((String tier) {
              return BfSelectPill(
                key: Key('service_tier_$tier'),
                label: tier,
                selected: normalized.serviceTier == tier,
                onTap: () => widget.onServiceTierChanged(tier),
              );
            }).toList(),
          ),
        ],
        const SizedBox(height: 12),
        Text('权限模式', style: Theme.of(context).textTheme.titleSmall),
        const SizedBox(height: 6),
        for (final VendorPermMode mode in vendor.permModes)
          () {
            final ({BfIconKind iconKind, IconData icon, Color? accent}) permStyle =
                bfPermModeStyle(mode.id);
            final bool selected = normalized.permMode == mode.id;
            return ListTile(
              key: Key('perm_opt_${mode.id}'),
              dense: true,
              selected: selected,
              leading: BfLinearIcon(permStyle.iconKind, size: 18, color: permStyle.accent ?? (selected ? BfPalette.sky : null)),
              trailing: selected ? const Icon(Icons.check, size: 17, color: BfPalette.sky) : null,
              title: Text(
                formatComposerPermLabel(mode.name, mode.id, skipPerms: mode.skipPerms),
                style: permStyle.accent != null ? TextStyle(color: permStyle.accent, fontWeight: FontWeight.w600) : null,
              ),
              subtitle: Text(formatComposerPermDescription(mode.description, mode.id)),
              onTap: () => widget.onPermModeChanged(mode.id),
            );
          }(),
      ],
    );
  }
}
