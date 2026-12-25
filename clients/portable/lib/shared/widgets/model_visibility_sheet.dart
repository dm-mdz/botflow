// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../proto/gen/vendors.gen.dart';
import '../state/app_providers.dart';
import '../state/workspace_state.dart';
import '../theme/bf_ui_primitives.dart';
import 'desktop_modal_frame.dart';

/// Cross-device model visibility manager (`BF-483`), backed strictly by C1
/// `modelVisibilityProvider` (`7937 catalog.list` & `7938 catalog.hidden_models.set`).
/// Embeddable inside Settings (`Bot 模型与权限`) or opened as an adaptive modal sheet.
class ModelVisibilitySheet extends ConsumerWidget {
  const ModelVisibilitySheet({
    super.key,
    this.embedded = false,
  });

  final bool embedded;

  static Future<void> show(BuildContext context) {
    return showBfAdaptiveModal<void>(
      context: context,
      maxWidth: 520,
      maxHeightFactor: 0.82,
      builder: (_) => const ModelVisibilitySheet(),
    );
  }

  @override
  Widget build(BuildContext context, WidgetRef ref) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final ModelVisibilityState vis = ref.watch(modelVisibilityProvider);
    final List<VendorSpec> catalogVendors =
        ref.watch(liveCatalogVendorsProvider);
    final WorkspaceState ws = ref.watch(workspaceProvider);
    final int hiddenCount = vis.hiddenModelKeys.length;

    final Map<String, List<AggregatedBaseModel>> basesByVendor =
        <String, List<AggregatedBaseModel>>{
      for (final VendorSpec vendor in catalogVendors)
        normalizeCatalogVendorId(vendor.id): aggregateVendorBaseModels(vendor),
    };
    final Set<String> inUseKeys = <String>{
      for (final BotItem b in ws.bots)
        () {
          final String vid = normalizeCatalogVendorId(b.vendorId);
          final List<AggregatedBaseModel> vBases =
              basesByVendor[vid] ?? const <AggregatedBaseModel>[];
          final AggregatedBaseModel? matched =
              findBaseModelForId(vBases, b.modelId);
          final String baseId = matched?.baseId ??
              extractModelBaseAndTier(vid, b.modelId).baseId;
          return ModelVisibilityState.makeKey(vid, baseId);
        }(),
    };

    final List<Widget> vendorCards = <Widget>[
      for (final VendorSpec vendor in catalogVendors)
        () {
          final List<AggregatedBaseModel> bases =
              basesByVendor[normalizeCatalogVendorId(vendor.id)] ??
                  aggregateVendorBaseModels(vendor);
          if (bases.isEmpty) {
            return const SizedBox.shrink();
          }
          return Padding(
            padding: const EdgeInsets.only(bottom: 10),
            child: BfSurfaceCard(
              key: Key('model_vis_vendor_${vendor.id}'),
              darkMode: isDark,
              borderRadius: 14,
              padding: const EdgeInsets.fromLTRB(12, 10, 12, 6),
              child: Column(
                crossAxisAlignment: CrossAxisAlignment.stretch,
                children: <Widget>[
                  Row(
                    children: <Widget>[
                      Text(
                        vendor.label,
                        style: TextStyle(
                          fontSize: 13,
                          fontWeight: FontWeight.w700,
                          color: primaryFg,
                        ),
                      ),
                      const Spacer(),
                      Text(
                        '${bases.length} 个模型',
                        style: TextStyle(fontSize: 11, color: secondaryFg),
                      ),
                    ],
                  ),
                  const SizedBox(height: 6),
                  Divider(color: BfPalette.border(isDark), height: 1),
                  for (final AggregatedBaseModel base in bases)
                    () {
                      final bool visible =
                          vis.isModelVisible(vendor.id, base.baseId);
                      final bool inUse = inUseKeys.contains(
                        ModelVisibilityState.makeKey(vendor.id, base.baseId),
                      );
                      return Padding(
                        padding: const EdgeInsets.symmetric(vertical: 4),
                        child: Row(
                          children: <Widget>[
                            Expanded(
                              child: Column(
                                crossAxisAlignment: CrossAxisAlignment.start,
                                children: <Widget>[
                                  Row(
                                    children: <Widget>[
                                      Flexible(
                                        child: Text(
                                          base.label,
                                          maxLines: 1,
                                          overflow: TextOverflow.ellipsis,
                                          style: TextStyle(
                                            fontSize: 12.5,
                                            fontWeight: FontWeight.w600,
                                            color: visible
                                                ? primaryFg
                                                : secondaryFg,
                                          ),
                                        ),
                                      ),
                                      if (inUse) ...<Widget>[
                                        const SizedBox(width: 6),
                                        const BfStatusPill(
                                          label: '使用中',
                                          color: BfPalette.sky,
                                        ),
                                      ],
                                    ],
                                  ),
                                  Text(
                                    base.baseId,
                                    maxLines: 1,
                                    overflow: TextOverflow.ellipsis,
                                    style: TextStyle(
                                      fontSize: 10.5,
                                      fontFamily: 'monospace',
                                      color: secondaryFg,
                                    ),
                                  ),
                                ],
                              ),
                            ),
                            Switch.adaptive(
                              key: Key(
                                'model_vis_toggle_${vendor.id}_${base.baseId}',
                              ),
                              value: visible,
                              onChanged: vis.saving
                                  ? null
                                  : (bool nextVisible) {
                                      ref
                                          .read(
                                            modelVisibilityProvider.notifier,
                                          )
                                          .setModelVisible(
                                            vendor.id,
                                            base.baseId,
                                            nextVisible,
                                          );
                                    },
                            ),
                          ],
                        ),
                      );
                    }(),
                ],
              ),
            ),
          );
        }(),
    ];

    final Widget header = Row(
      children: <Widget>[
        Expanded(
          child: Column(
            crossAxisAlignment: CrossAxisAlignment.start,
            children: <Widget>[
              Text(
                '模型可见性管理',
                style: TextStyle(
                  fontSize: embedded ? 13.5 : 15,
                  fontWeight: FontWeight.w700,
                  color: primaryFg,
                ),
              ),
              const SizedBox(height: 2),
              Text(
                hiddenCount == 0
                    ? '关闭开关可在各端模型选择器中隐藏对应模型（当前已选模型保底可见）'
                    : '已跨端隐藏 $hiddenCount 个模型 · 修改实时同步主电脑与全部设备',
                style: TextStyle(fontSize: 11.5, color: secondaryFg),
              ),
            ],
          ),
        ),
        if (hiddenCount > 0)
          TextButton(
            key: const Key('model_vis_show_all_btn'),
            onPressed: vis.saving
                ? null
                : () => ref
                    .read(modelVisibilityProvider.notifier)
                    .setHiddenModelKeys(const <String>[]),
            child: const Text('全部显示'),
          ),
      ],
    );

    final Widget? errBanner = vis.lastError != null
        ? Padding(
            padding: const EdgeInsets.only(bottom: 10),
            child: Container(
              key: const Key('model_vis_error_banner'),
              padding: const EdgeInsets.symmetric(horizontal: 10, vertical: 8),
              decoration: BoxDecoration(
                color: BfPalette.rose.withValues(alpha: isDark ? 0.18 : 0.10),
                borderRadius: BorderRadius.circular(10),
                border: Border.all(
                  color: BfPalette.rose.withValues(alpha: 0.45),
                ),
              ),
              child: Text(
                vis.lastError!,
                style: const TextStyle(fontSize: 12, color: BfPalette.rose),
              ),
            ),
          )
        : null;

    if (embedded) {
      return Column(
        key: const Key('model_visibility_sheet'),
        crossAxisAlignment: CrossAxisAlignment.stretch,
        children: <Widget>[
          header,
          const SizedBox(height: 10),
          if (errBanner != null) errBanner,
          ...vendorCards,
        ],
      );
    }

    return Padding(
      key: const Key('model_visibility_sheet'),
      padding: const EdgeInsets.all(16),
      child: Column(
        crossAxisAlignment: CrossAxisAlignment.stretch,
        children: <Widget>[
          Row(
            children: <Widget>[
              Expanded(child: header),
              IconButton(
                key: const Key('model_vis_close_btn'),
                onPressed: () => Navigator.of(context).pop(),
                icon: BfLinearIcon(
                  BfIconKind.close,
                  size: 16,
                  color: secondaryFg,
                ),
              ),
            ],
          ),
          const SizedBox(height: 10),
          if (errBanner != null) errBanner,
          Expanded(
            child: ListView(children: vendorCards),
          ),
        ],
      ),
    );
  }
}
