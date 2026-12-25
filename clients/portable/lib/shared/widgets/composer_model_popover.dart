import 'dart:async';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../proto/gen/vendors.gen.dart';
import '../state/account_state.dart';
import '../state/app_providers.dart';
import '../state/cluster_state.dart';
import '../state/presence_state.dart';
import '../state/workspace_state.dart';
import '../theme/bf_ui_primitives.dart';
import 'bf_top_toast.dart';
import 'bot_devices_dual_section.dart';
import 'composer_floating_popover.dart';
import 'composer_model_popover_footer.dart';

part 'composer_model_list_widgets.dart';

/// Dedicated anchored floating popover for model, thinking tier, service tier,
/// and execution device selection — 1:1 Desktop `ComposerModelPopover.svelte`.
///
/// Completely separated from permission mode selection:
/// - Always floats directly above the model pill (`width = min(332, screenW - 24)`).
/// - Header: `选择模型` (zero "模型与权限", zero "应用" button).
/// - Instant apply via `chat.bot.update(5900)` on every model / tier / service tap.
/// - Multi-vendor accordion when >1 vendor has visible models; flat list for 1 vendor.
class ComposerModelPopover extends ConsumerStatefulWidget {
  const ComposerModelPopover({
    super.key,
    required this.bot,
  });

  static const double popoverWidth = 332.0;

  final BotItem bot;

  static Future<void> show(
    BuildContext triggerContext, {
    required BotItem bot,
  }) {
    return showComposerFloatingPopover<void>(
      triggerContext: triggerContext,
      width: popoverWidth,
      maxHeight: 460.0,
      align: ComposerPopoverAlign.left,
      cardKey: const Key('composer_model_popover_card'),
      barrierLabel: '关闭模型选择浮层',
      builder: (_) => ComposerModelPopover(bot: bot),
    );
  }

  @override
  ConsumerState<ComposerModelPopover> createState() =>
      _ComposerModelPopoverState();
}

class _ComposerModelPopoverState extends ConsumerState<ComposerModelPopover> {
  late String _vendorId;
  late String _modelId;
  late String _reasoningTier;
  late String _serviceTier;
  String? _manualExpandedVendor;
  bool _manualCollapsedAll = false;
  bool _deviceListOpen = false;
  bool _switchingDevice = false;
  int _commitSeq = 0;

  @override
  void initState() {
    super.initState();
    final CatalogModelsState catalogState = ref.read(catalogModelsProvider);
    final String execDev = widget.bot.execDeviceId.trim();
    final List<VendorSpec> catalogVendors = catalogState.snapshotForDevice(execDev) != null
        ? catalogState.resolveVendors(deviceId: execDev)
        : ref.read(liveCatalogVendorsProvider);
    final NormalizedModelTierSelection init =
        ModelTierSelectionHelper.normalize(
      vendorId: widget.bot.vendorId,
      modelId: widget.bot.modelId,
      reasoningTier: widget.bot.reasoningTier,
      serviceTier: widget.bot.serviceTier,
      permMode: widget.bot.permMode,
      catalogVendors: catalogVendors,
    );
    _vendorId = init.vendorId;
    _modelId = init.modelId;
    _reasoningTier = init.reasoningTier;
    _serviceTier = init.serviceTier;
    WidgetsBinding.instance.addPostFrameCallback((_) {
      if (!mounted) return;
      if (execDev.isNotEmpty) {
        unawaited(
          ref.read(catalogModelsProvider.notifier).refreshFromCatalog(deviceId: execDev),
        );
      }
      if (resolveEligibleQuotaNodes(ref.read(clusterProvider)).length <= 1) {
        unawaited(ref.read(clusterProvider.notifier).refreshCluster());
      }
    });
  }

  Future<void> _commitSelection(BotItem liveBot) async {
    final int seq = ++_commitSeq;
    final bool ok = await ref.read(workspaceProvider.notifier).updateBot(
          botId: liveBot.id,
          vendorId: _vendorId,
          modelId: _modelId,
          reasoningTier: _reasoningTier,
          serviceTier: _serviceTier,
        );
    if (!mounted || seq != _commitSeq || ok) {
      return;
    }
    final BotItem latestBot =
        ref.read(workspaceProvider).botById(liveBot.id) ?? liveBot;
    final List<VendorSpec> catalogVendors =
        ref.read(liveCatalogVendorsProvider);
    final NormalizedModelTierSelection reverted =
        ModelTierSelectionHelper.normalize(
      vendorId: latestBot.vendorId,
      modelId: latestBot.modelId,
      reasoningTier: latestBot.reasoningTier,
      serviceTier: latestBot.serviceTier,
      permMode: latestBot.permMode,
      catalogVendors: catalogVendors,
    );
    setState(() {
      _vendorId = reverted.vendorId;
      _modelId = reverted.modelId;
      _reasoningTier = reverted.reasoningTier;
      _serviceTier = reverted.serviceTier;
    });
    showBfTopToast(context, '更新模型与思考档位失败，已保持原配置', kind: BfToastKind.error);
  }

  bool _isBaseVisible(
    ModelVisibilityState vis,
    String vendorId,
    AggregatedBaseModel base,
  ) {
    if (!vis.isModelVisible(vendorId, base.baseId)) {
      return false;
    }
    if (base.modelIds.isNotEmpty &&
        base.modelIds.every((String id) => !vis.isModelVisible(vendorId, id))) {
      return false;
    }
    return true;
  }

  String _quotaBadgeForVendor(String vendorId, List<QuotaBucketItem> buckets) {
    final String target = normalizeCatalogVendorId(vendorId);
    final List<QuotaBucketItem> matching = <QuotaBucketItem>[
      for (final QuotaBucketItem b in buckets)
        if (normalizeCatalogVendorId(b.vendorId) == target) b,
    ];
    return formatVendorQuotaSummaryBadge(target, matching);
  }

  ({List<_ResolvedVendorGroup> groups, bool hadAnyRawModels}) _buildGroups({
    required List<QuotaBucketItem> buckets,
    required Map<String, VendorHarnessDiag> diags,
    required CatalogModelsState catalogState,
    required List<VendorSpec> catalogVendors,
    required ModelVisibilityState vis,
  }) {
    final Set<String> readyIds = <String>{};
    if (diags.isNotEmpty) {
      for (final VendorHarnessDiag d in diags.values) {
        if (d.ready) {
          readyIds.add(normalizeCatalogVendorId(d.vendor));
        }
      }
    } else {
      for (final QuotaBucketItem b in buckets) {
        final String id = normalizeCatalogVendorId(b.vendorId);
        if (id.isEmpty ||
            b.remainingLabel.contains('未登录') ||
            b.remainingLabel.contains('未绑定') ||
            b.remainingLabel.toLowerCase().contains('unlinked')) {
          continue;
        }
        readyIds.add(id);
      }
    }
    if (catalogState.loaded ||
        catalogState.snapshotForDevice(widget.bot.execDeviceId) != null) {
      final Map<String, VendorHarnessDiag> normDiags =
          <String, VendorHarnessDiag>{
        for (final MapEntry<String, VendorHarnessDiag> entry in diags.entries)
          normalizeCatalogVendorId(entry.key): entry.value,
      };
      for (final VendorSpec spec in catalogVendors) {
        final String id = normalizeCatalogVendorId(spec.id);
        final VendorHarnessDiag? diag = normDiags[id];
        if (catalogState.hasLiveModels(id, deviceId: widget.bot.execDeviceId) &&
            (diag == null || diag.ready)) {
          readyIds.add(id);
        }
      }
    }

    final VendorSpec current = ModelTierSelectionHelper.vendorSpecFor(
      _vendorId,
      catalogVendors: catalogVendors,
    );
    final List<VendorSpec> candidateSpecs = <VendorSpec>[];
    final Set<String> seen = <String>{};
    for (final VendorSpec spec in catalogVendors) {
      if ((spec.id == current.id ||
              readyIds.contains(normalizeCatalogVendorId(spec.id))) &&
          seen.add(spec.id)) {
        candidateSpecs.add(spec);
      }
    }
    if (candidateSpecs.isEmpty) {
      candidateSpecs.add(current);
    }

    bool hadAnyRaw = false;
    final List<_ResolvedVendorGroup> out = <_ResolvedVendorGroup>[];
    for (final VendorSpec spec in candidateSpecs) {
      final List<AggregatedBaseModel> bases = aggregateVendorBaseModels(spec);
      if (bases.isNotEmpty) {
        hadAnyRaw = true;
      }
      final AggregatedBaseModel? selectedBase =
          spec.id == current.id ? findBaseModelForId(bases, _modelId) : null;
      final List<AggregatedBaseModel> visibleBases = bases.where((
        AggregatedBaseModel b,
      ) {
        final bool isSel =
            selectedBase != null && selectedBase.baseId == b.baseId;
        return isSel || _isBaseVisible(vis, spec.id, b);
      }).toList();
      if (visibleBases.isEmpty) {
        continue;
      }
      out.add(
        _ResolvedVendorGroup(
          vendor: spec,
          bases: visibleBases,
          quotaBadge: _quotaBadgeForVendor(spec.id, buckets),
        ),
      );
    }
    return (groups: out, hadAnyRawModels: hadAnyRaw);
  }

  void _handlePickBase(
    BotItem liveBot,
    VendorSpec vendor,
    AggregatedBaseModel base,
    List<VendorSpec> catalogVendors,
  ) {
    final String desiredTier =
        vendor.id == _vendorId ? _reasoningTier : vendor.defaultTier;
    final ({String modelId, String tier}) resolved =
        resolveModelIdForTier(base, desiredTier, base.defaultModelId);
    final String nextTier =
        resolved.tier.isNotEmpty ? resolved.tier : vendor.defaultTier;
    final NormalizedModelTierSelection normalized =
        ModelTierSelectionHelper.normalize(
      vendorId: vendor.id,
      modelId: resolved.modelId,
      reasoningTier: nextTier,
      serviceTier: _serviceTier,
      permMode: liveBot.permMode,
      catalogVendors: catalogVendors,
    );
    setState(() {
      _vendorId = normalized.vendorId;
      _modelId = normalized.modelId;
      _reasoningTier = normalized.reasoningTier;
      _serviceTier = normalized.serviceTier;
      _manualExpandedVendor = normalized.vendorId;
      _manualCollapsedAll = false;
    });
    unawaited(_commitSelection(liveBot));
  }

  void _handleSelectTier(
    BotItem liveBot,
    AggregatedBaseModel? activeBase,
    String tier,
    List<VendorSpec> catalogVendors,
  ) {
    final ({String modelId, String tier}) resolved = activeBase != null &&
            activeBase.isSiblingMapped
        ? resolveModelIdForTier(activeBase, tier, _modelId)
        : (modelId: _modelId, tier: tier.trim().toLowerCase());
    final NormalizedModelTierSelection normalized =
        ModelTierSelectionHelper.normalize(
      vendorId: _vendorId,
      modelId: resolved.modelId,
      reasoningTier: resolved.tier,
      serviceTier: _serviceTier,
      permMode: liveBot.permMode,
      catalogVendors: catalogVendors,
    );
    setState(() {
      _modelId = normalized.modelId;
      _reasoningTier = normalized.reasoningTier;
    });
    unawaited(_commitSelection(liveBot));
  }

  void _handleSelectServiceTier(BotItem liveBot, String serviceTier) {
    setState(() => _serviceTier = serviceTier);
    unawaited(_commitSelection(liveBot));
  }

  Future<void> _handleSwitchExecDevice(
    BotItem liveBot,
    ClusterNode target,
  ) async {
    if (_switchingDevice) {
      return;
    }
    setState(() => _switchingDevice = true);
    await switchBotExecDeviceWithPrompt(
      context: context,
      ref: ref,
      bot: liveBot,
      vendorId: _vendorId,
      target: target,
    );
    if (mounted) {
      setState(() => _switchingDevice = false);
    }
  }

  void _toggleVendorExpansion(String vendorId, bool isExpanded) {
    setState(() {
      if (isExpanded) {
        _manualExpandedVendor = null;
        _manualCollapsedAll = true;
      } else {
        _manualExpandedVendor = vendorId;
        _manualCollapsedAll = false;
      }
    });
  }

  Future<void> _handleForceRefreshModels(String execDevId) async {
    final CatalogForceRefreshResult res = await ref
        .read(catalogModelsProvider.notifier)
        .forceRefreshCatalog(
          deviceId: execDevId.isNotEmpty ? execDevId : null,
        );
    if (!mounted || res.ok || res.message.isEmpty) {
      return;
    }
    showBfTopToast(context, res.message, kind: BfToastKind.error);
  }

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color mutedFg = BfPalette.textMuted(isDark);

    final BotItem liveBot =
        ref.watch(workspaceProvider).botById(widget.bot.id) ?? widget.bot;
    final CatalogModelsState catalogState = ref.watch(catalogModelsProvider);
    final String execDevId = liveBot.execDeviceId.trim();
    final List<VendorSpec> catalogVendors =
        catalogState.snapshotForDevice(execDevId) != null
            ? catalogState.resolveVendors(deviceId: execDevId)
            : ref.watch(liveCatalogVendorsProvider);
    final bool targetCatalogOffline = catalogState.isDeviceOffline(execDevId);
    final ModelVisibilityState vis = ref.watch(modelVisibilityProvider);
    final ClusterState cluster = ref.watch(clusterProvider);
    final ({List<_ResolvedVendorGroup> groups, bool hadAnyRawModels})
        groupState = _buildGroups(
      buckets: ref.watch(accountProvider).quotaBuckets,
      diags: ref.watch(harnessDiagProvider),
      catalogState: catalogState,
      catalogVendors: catalogVendors,
      vis: vis,
    );
    final List<_ResolvedVendorGroup> groups = groupState.groups;
    final bool isMultiVendor = groups.length > 1;
    final String? defaultExpanded =
        groups.any((_ResolvedVendorGroup g) => g.vendor.id == _vendorId)
            ? _vendorId
            : (groups.isNotEmpty ? groups.first.vendor.id : null);
    final String? expandedVendorId;
    if (!isMultiVendor) {
      expandedVendorId = groups.isNotEmpty ? groups.first.vendor.id : null;
    } else if (_manualCollapsedAll) {
      expandedVendorId = null;
    } else if (_manualExpandedVendor != null &&
        groups.any(
          (_ResolvedVendorGroup g) => g.vendor.id == _manualExpandedVendor,
        )) {
      expandedVendorId = _manualExpandedVendor;
    } else {
      expandedVendorId = defaultExpanded;
    }

    final VendorSpec activeVendor = ModelTierSelectionHelper.vendorSpecFor(
      _vendorId,
      catalogVendors: catalogVendors,
    );
    final List<AggregatedBaseModel> activeBases =
        aggregateVendorBaseModels(activeVendor);
    final AggregatedBaseModel? activeBase =
        findBaseModelForId(activeBases, _modelId);
    final List<String> tierChoices =
        activeBase != null ? activeBase.tiers : activeVendor.reasoningTiers;
    final bool hasServiceTier =
        activeVendor.supportsFast || activeVendor.id == 'codex';
    // BF-692: Always render working device picker bar whenever a Bot is selected,
    // listing all `can_run_bot` compute nodes (incl. greyed offline devices).
    final List<ClusterNode> computers = cluster.computeNodes;
    const bool showFooter = true;

    return Column(
      key: const Key('composer_model_popover'),
      mainAxisSize: MainAxisSize.min,
      crossAxisAlignment: CrossAxisAlignment.stretch,
      children: <Widget>[
        Padding(
          padding: const EdgeInsets.fromLTRB(14, 10, 10, 8),
          child: Row(
            children: <Widget>[
              Text(
                '选择模型',
                style: TextStyle(
                  fontSize: 13,
                  fontWeight: FontWeight.w600,
                  color: primaryFg,
                ),
              ),
              if (targetCatalogOffline) ...<Widget>[
                const SizedBox(width: 8),
                const Flexible(
                  child: Text(
                    '设备离线 · 缓存目录',
                    key: Key('composer_catalog_offline_hint'),
                    maxLines: 1,
                    overflow: TextOverflow.ellipsis,
                    style: TextStyle(
                      fontSize: 10.5,
                      fontWeight: FontWeight.w600,
                      color: BfPalette.amber,
                    ),
                  ),
                ),
              ],
              const Spacer(),
              InkWell(
                key: const Key('portable_refresh_models_btn'),
                borderRadius: BorderRadius.circular(7),
                onTap: catalogState.refreshing
                    ? null
                    : () => unawaited(_handleForceRefreshModels(execDevId)),
                child: Padding(
                  padding: const EdgeInsets.symmetric(horizontal: 6, vertical: 3.5),
                  child: Row(
                    mainAxisSize: MainAxisSize.min,
                    children: <Widget>[
                      if (catalogState.refreshing)
                        const SizedBox(
                          width: 11,
                          height: 11,
                          child: CircularProgressIndicator(strokeWidth: 1.6),
                        )
                      else
                        const BfLinearIcon(
                          BfIconKind.refresh,
                          size: 12,
                          color: BfPalette.sky,
                        ),
                      const SizedBox(width: 4),
                      Text(
                        '刷新模型',
                        style: TextStyle(
                          fontSize: 11,
                          fontWeight: FontWeight.w600,
                          color: catalogState.refreshing ? mutedFg : BfPalette.sky,
                        ),
                      ),
                    ],
                  ),
                ),
              ),
            ],
          ),
        ),
        if ((catalogState.refreshHint ?? '').isNotEmpty)
          Padding(
            padding: const EdgeInsets.fromLTRB(14, 0, 14, 6),
            child: Text(
              catalogState.refreshHint!,
              key: const Key('portable_refresh_models_hint'),
              maxLines: 1,
              overflow: TextOverflow.ellipsis,
              style: TextStyle(fontSize: 10.5, color: mutedFg),
            ),
          ),
        ComposerPopoverHairline(isDark: isDark),
        Flexible(
          child: SingleChildScrollView(
            padding: const EdgeInsets.fromLTRB(12, 10, 12, 10),
            child: groups.isEmpty
                ? Padding(
                    key: const Key('composer_model_all_hidden'),
                    padding: const EdgeInsets.symmetric(
                      horizontal: 6,
                      vertical: 8,
                    ),
                    child: Text(
                      groupState.hadAnyRawModels
                          ? '所有模型均已隐藏，可在设置 → Bot 模型与权限中恢复显示'
                          : '暂无可用模型，请先在设置中同步或开启厂商模型',
                      style: TextStyle(fontSize: 12, color: mutedFg),
                    ),
                  )
                : Column(
                    key: isMultiVendor
                        ? const Key('model_vendor_accordion')
                        : const Key('composer_model_groups'),
                    mainAxisSize: MainAxisSize.min,
                    crossAxisAlignment: CrossAxisAlignment.stretch,
                    children: <Widget>[
                      for (int i = 0; i < groups.length; i++) ...<Widget>[
                        if (i > 0) const SizedBox(height: 8),
                        _buildVendorGroup(
                          context: context,
                          liveBot: liveBot,
                          grp: groups[i],
                          isMultiVendor: isMultiVendor,
                          isExpanded: !isMultiVendor ||
                              expandedVendorId == groups[i].vendor.id,
                          activeBase: groups[i].vendor.id == _vendorId
                              ? activeBase
                              : null,
                          vis: vis,
                          catalogVendors: catalogVendors,
                        ),
                      ],
                    ],
                  ),
          ),
        ),
        if (showFooter) ...<Widget>[
          ComposerPopoverHairline(isDark: isDark),
          ComposerModelPopoverFooter(
            vendorId: _vendorId,
            tierChoices: tierChoices,
            selectedTier: _reasoningTier,
            hasServiceTier: hasServiceTier,
            selectedServiceTier: _serviceTier,
            computers: computers,
            activeExecDeviceId: liveBot.execDeviceId,
            deviceListOpen: _deviceListOpen,
            switchingDevice: _switchingDevice,
            loadingDevices: cluster.refreshing,
            onRefreshDevices: () {
              if (!mounted || ref.read(clusterProvider).refreshing) return;
              unawaited(ref.read(clusterProvider.notifier).refreshCluster());
            },
            onSelectTier: (String tier) =>
                _handleSelectTier(liveBot, activeBase, tier, catalogVendors),
            onSelectServiceTier: (String st) =>
                _handleSelectServiceTier(liveBot, st),
            onToggleDeviceList: () =>
                setState(() => _deviceListOpen = !_deviceListOpen),
            onSelectExecDevice: (ClusterNode node) =>
                _handleSwitchExecDevice(liveBot, node),
          ),
        ],
      ],
    );
  }
}
