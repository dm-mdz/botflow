// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../proto/gen/vendors.gen.dart';
import '../state/app_providers.dart';
import '../state/cluster_state.dart';
import '../state/workspace_state.dart';
import '../theme/bf_ui_primitives.dart';
import 'bf_top_toast.dart';
import 'chat_popovers_and_sheets.dart';
import 'desktop_modal_frame.dart';
import 'plush_avatar.dart';
import 'plush_compositor.dart';
import 'plush_look_picker.dart';

/// Unified Desktop-aligned Bot create / edit / temporary worker form (mirrors `BotModal.svelte`):
/// - Permanent Bot create (`chat.bot.create(5899)`) & edit (`chat.bot.update(5900)`)
/// - Temporary Worker spawn preset (`chat.bot.worker.spawn(5934)`), preserving
///   `项目活跃上限 7 个` quota hint and parent-role inheritance inside the exact same
///   Desktop-aligned form layout.
class PlushEditorSheet extends ConsumerStatefulWidget {
  const PlushEditorSheet({
    super.key,
    this.existingBot,
    this.initialTemporaryWorker = false,
    this.initialParentBot,
    this.onSpawned,
  });

  final BotItem? existingBot;
  final bool initialTemporaryWorker;
  final BotItem? initialParentBot;
  final ValueChanged<BotItem>? onSpawned;

  static Future<BotItem?> show(
    BuildContext context, {
    BotItem? existingBot,
    bool initialTemporaryWorker = false,
    BotItem? initialParentBot,
    ValueChanged<BotItem>? onSpawned,
  }) {
    return showBfAdaptiveModal<BotItem>(
      context: context,
      maxWidth: 560,
      maxHeightFactor: 0.90,
      builder: (_) => PlushEditorSheet(
        existingBot: existingBot,
        initialTemporaryWorker: initialTemporaryWorker,
        initialParentBot: initialParentBot,
        onSpawned: onSpawned,
      ),
    );
  }

  @override
  ConsumerState<PlushEditorSheet> createState() => _PlushEditorSheetState();
}

class _PlushEditorSheetState extends ConsumerState<PlushEditorSheet> {
  late final TextEditingController _nameCtrl;
  late final TextEditingController _roleCtrl;
  late final TextEditingController _promptOrTaskCtrl;
  late bool _isTempWorker;
  late String _vendorId;
  late String _modelId;
  late String _reasoningTier;
  late String _serviceTier;
  late String _permMode;
  late PlushLook _look;
  late bool _pinned;
  late bool _vaultFillTerm;
  late bool _vaultFillBrowser;
  int? _selectedGroupId;
  int? _selectedParentId;
  bool _plushPickerExpanded = true;
  bool _saving = false;
  String? _errorMsg;

  bool get _isEdit => widget.existingBot != null;

  @override
  void initState() {
    super.initState();
    final BotItem? bot = widget.existingBot;
    _isTempWorker = !_isEdit && widget.initialTemporaryWorker;
    _plushPickerExpanded = !_isTempWorker;
    _nameCtrl = TextEditingController(text: bot?.name ?? '');
    _roleCtrl = TextEditingController(text: bot?.roleTitle ?? '');
    _promptOrTaskCtrl = TextEditingController();
    _pinned = bot?.pinned ?? false;
    _vaultFillTerm = bot?.vaultFillTerm ?? false;
    _vaultFillBrowser = bot?.vaultFillBrowser ?? false;
    _selectedGroupId = bot?.groupId;

    final List<VendorSpec> catalogVendors =
        ref.read(liveCatalogVendorsProvider);
    final VendorSpec defaultVendor = catalogVendors.firstWhere(
      (VendorSpec v) => v.models.isNotEmpty,
      orElse: () => catalogVendors.first,
    );
    final NormalizedModelTierSelection init =
        ModelTierSelectionHelper.normalize(
      vendorId: bot?.vendorId ?? defaultVendor.id,
      modelId: bot?.modelId ?? defaultVendor.defaultModel,
      reasoningTier: bot?.reasoningTier ?? defaultVendor.defaultTier,
      serviceTier: bot?.serviceTier ?? 'default',
      permMode: bot?.permMode ?? defaultVendor.defaultPermMode,
      catalogVendors: catalogVendors,
    );
    _vendorId = init.vendorId;
    _modelId = init.modelId;
    _reasoningTier = init.reasoningTier;
    _serviceTier = init.serviceTier;
    _permMode = init.permMode;
    _look = PlushLook.resolve(
      seed: bot?.name ?? 'new_bot',
      avatarJson: bot?.avatarJson,
      accentColor: bot != null ? Color(bot.accentColorValue) : null,
      isManager: bot?.isManager ?? false,
    );
    if (_isTempWorker && widget.initialParentBot != null) {
      _syncFromParent(widget.initialParentBot!);
    }
  }

  @override
  void dispose() {
    _nameCtrl.dispose();
    _roleCtrl.dispose();
    _promptOrTaskCtrl.dispose();
    super.dispose();
  }

  void _syncFromParent(BotItem parent) {
    final List<VendorSpec> catalogVendors =
        ref.read(liveCatalogVendorsProvider);
    final NormalizedModelTierSelection norm =
        ModelTierSelectionHelper.normalize(
      vendorId: parent.vendorId,
      modelId: parent.modelId,
      reasoningTier: parent.reasoningTier,
      serviceTier: parent.serviceTier,
      permMode: parent.permMode,
      catalogVendors: catalogVendors,
    );
    _selectedParentId = parent.id;
    _vendorId = norm.vendorId;
    _modelId = norm.modelId;
    _reasoningTier = norm.reasoningTier;
    _serviceTier = norm.serviceTier;
    _permMode = norm.permMode;
    if (_roleCtrl.text.trim().isEmpty) {
      _roleCtrl.text = parent.roleTitle;
    }
    _look = PlushLook.resolve(
      seed: parent.name,
      avatarJson: parent.avatarJson,
      accentColor: Color(parent.accentColorValue),
      isManager: false,
    );
  }

  Future<void> _submit(List<BotItem> parents) async {
    if (_saving) {
      return;
    }
    if (_isTempWorker) {
      await _submitTemporaryWorker(parents);
      return;
    }
    await _submitPermanentBot();
  }

  Future<void> _submitTemporaryWorker(List<BotItem> parents) async {
    if (parents.isEmpty) {
      setState(() => _errorMsg = '当前项目暂无可继承的常驻岗位');
      return;
    }
    final BotItem parent = parents.firstWhere(
      (BotItem b) => b.id == _selectedParentId,
      orElse: () => parents.first,
    );
    setState(() {
      _saving = true;
      _errorMsg = null;
    });
    final WorkerOpResult<BotItem> res =
        await ref.read(workspaceProvider.notifier).spawnWorker(
              parentBot: parent,
              label: _nameCtrl.text.trim().isNotEmpty
                  ? _nameCtrl.text.trim()
                  : null,
              workDir: _promptOrTaskCtrl.text.trim().isNotEmpty
                  ? _promptOrTaskCtrl.text.trim()
                  : null,
              permMode: _permMode,
            );
    if (!mounted) {
      return;
    }
    if (res.ok && res.data != null) {
      if (Navigator.of(context).canPop()) {
        Navigator.of(context).pop(res.data);
      }
      widget.onSpawned?.call(res.data!);
    } else {
      setState(() {
        _saving = false;
        _errorMsg = res.message.isNotEmpty ? res.message : '创建临时工失败';
      });
    }
  }

  Future<void> _submitPermanentBot() async {
    final String name = _nameCtrl.text.trim();
    if (name.isEmpty) {
      setState(() => _errorMsg = '请输入 Bot 名称');
      showBfTopToast(context, '请输入 Bot 名称', kind: BfToastKind.error);
      return;
    }
    setState(() {
      _saving = true;
      _errorMsg = null;
    });
    final String avatarJson = _look.toAvatarJson();
    final int colorVal = _look.bodyColor.toARGB32();
    final WorkspaceNotifier notifier = ref.read(workspaceProvider.notifier);

    if (_isEdit) {
      final BotItem existing = widget.existingBot!;
      final bool ok = await notifier.updateBot(
        botId: existing.id,
        name: name,
        roleTitle: _roleCtrl.text.trim(),
        vendorId: _vendorId,
        modelId: _modelId,
        reasoningTier: _reasoningTier,
        serviceTier: _serviceTier,
        permMode: _permMode,
        accentColorValue: colorVal,
        avatarJson: avatarJson,
        pinned: _pinned,
        groupId: _selectedGroupId,
        vaultFillTerm: _vaultFillTerm,
        vaultFillBrowser: _vaultFillBrowser,
      );
      if (!mounted) {
        return;
      }
      setState(() => _saving = false);
      if (ok && Navigator.of(context).canPop()) {
        Navigator.of(context)
            .pop(ref.read(workspaceProvider).botById(existing.id));
      } else if (!ok) {
        setState(() => _errorMsg = '保存 Bot 失败，请重试');
      }
      return;
    }

    final WorkspaceState ws = ref.read(workspaceProvider);
    final int projId = ws.selectedProjectId;
    final int groupId = _selectedGroupId ??
        (ws.groupsForActiveProject.isNotEmpty
            ? ws.groupsForActiveProject.first.id
            : 1);
    final List<ClusterNode> computers = ref.read(clusterProvider).computerNodes;
    final String execDeviceId =
        computers.isNotEmpty ? computers.first.deviceId : 'dev-mac-m4';

    final BotItem? created = await notifier.createBot(
      projId: projId,
      groupId: groupId,
      name: name,
      roleTitle: _roleCtrl.text.trim(),
      vendorId: _vendorId,
      modelId: _modelId,
      reasoningTier: _reasoningTier,
      serviceTier: _serviceTier,
      permMode: _permMode,
      execDeviceId: execDeviceId,
      accentColorValue: colorVal,
      avatarJson: avatarJson,
      vaultFillTerm: _vaultFillTerm,
      vaultFillBrowser: _vaultFillBrowser,
    );
    if (!mounted) {
      return;
    }
    setState(() => _saving = false);
    if (created != null && Navigator.of(context).canPop()) {
      Navigator.of(context).pop(created);
    } else if (created == null) {
      setState(() => _errorMsg = '创建 Bot 失败，请重试');
    }
  }

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final WorkspaceState ws = ref.watch(workspaceProvider);
    final List<VendorSpec> catalogVendors =
        ref.watch(liveCatalogVendorsProvider);
    final ModelVisibilityState vis = ref.watch(modelVisibilityProvider);
    final List<BotGroupItem> groups = ws.groupsForActiveProject;
    final List<BotItem> parents = ws.botsForActiveProject
        .where((BotItem b) => !b.ephemeral)
        .toList();

    if (_isTempWorker && _selectedParentId == null && parents.isNotEmpty) {
      _syncFromParent(parents.first);
    }
    if (!_isTempWorker && _selectedGroupId == null && groups.isNotEmpty) {
      _selectedGroupId = groups.first.id;
    }

    final String title = _isEdit
        ? '修改 Bot'
        : (_isTempWorker ? '新建临时工 Bot' : '新建 Bot');
    final String submitLabel = _saving
        ? (_isTempWorker ? '派生中…' : '保存中…')
        : (_isTempWorker ? '创建临时工' : '保存');

    return BfDesktopModalFrame(
      key: Key(
        _isTempWorker ? 'phone_spawn_worker_sheet' : 'plush_editor_sheet',
      ),
      wrapInDialog: false,
      title: title,
      maxWidth: 560,
      footerKey: const Key('plush_editor_bottom_bar'),
      scrollable: false,
      contentPadding: EdgeInsets.zero,
      actions: <Widget>[
        BfModalButton.secondary(
          label: '取消',
          onPressed: _saving ? null : () => Navigator.of(context).maybePop(),
        ),
        BfModalButton.primary(
          key: Key(
            _isTempWorker ? 'spawn_worker_submit_btn' : 'plush_editor_save_btn',
          ),
          label: submitLabel,
          onPressed: (_saving || (_isTempWorker && parents.isEmpty))
              ? null
              : () => _submit(parents),
        ),
      ],
      child: ListView(
        padding: EdgeInsets.fromLTRB(
          18,
          14,
          18,
          18 + MediaQuery.viewInsetsOf(context).bottom,
        ),
        children: <Widget>[
          if (!_isEdit) ...<Widget>[
            BfPillSegmentedControl<bool>(
              key: const Key('bot_form_mode_toggle'),
              selected: _isTempWorker,
              segments: const <BfPillSegment<bool>>[
                BfPillSegment<bool>(
                  value: false,
                  label: '常驻 Bot',
                  itemKey: Key('bot_form_mode_permanent'),
                ),
                BfPillSegment<bool>(
                  value: true,
                  label: '弹性临时工',
                  itemKey: Key('bot_form_mode_worker'),
                ),
              ],
              onChanged: (bool next) {
                setState(() {
                  _isTempWorker = next;
                  _errorMsg = null;
                  _plushPickerExpanded = !next;
                  if (next && parents.isNotEmpty) {
                    _syncFromParent(
                      parents.firstWhere(
                        (BotItem b) => b.id == _selectedParentId,
                        orElse: () => parents.first,
                      ),
                    );
                  }
                });
              },
            ),
            const SizedBox(height: 12),
          ],

          // Live Plush Avatar preview (shared across Create / Edit / Temporary Worker)
          Center(
            child: Column(
              children: <Widget>[
                PlushAvatar(
                  accentColor: _look.bodyColor,
                  label: _nameCtrl.text.isEmpty
                      ? (_isTempWorker ? '临时工' : '新 Bot')
                      : _nameCtrl.text,
                  avatarJson: _look.toAvatarJson(),
                  size: 86,
                  isManager: widget.existingBot?.isManager ?? false,
                  interactive: true,
                ),
                const SizedBox(height: 6),
                GestureDetector(
                  behavior: HitTestBehavior.opaque,
                  onTap: () => setState(
                    () => _plushPickerExpanded = !_plushPickerExpanded,
                  ),
                  child: Text(
                    _plushPickerExpanded ? '收起毛绒造型定制 ▲' : '展开毛绒造型定制 ▼',
                    style: const TextStyle(
                      fontSize: 11.5,
                      fontWeight: FontWeight.w600,
                      color: BfPalette.sky,
                    ),
                  ),
                ),
              ],
            ),
          ),

          if (_isTempWorker) ...<Widget>[
            const SizedBox(height: 12),
            Container(
              padding: const EdgeInsets.symmetric(horizontal: 12, vertical: 9),
              decoration: BoxDecoration(
                color: BfPalette.brandOrange
                    .withValues(alpha: isDark ? 0.14 : 0.08),
                borderRadius: BorderRadius.circular(12),
                border: Border.all(
                  color: BfPalette.brandOrange.withValues(alpha: 0.30),
                ),
              ),
              child: Text(
                '基于常驻岗位快速派生并行分身（项目活跃上限 ${ws.workerQuotaMax ?? 7} 个），完工可一键收缩归档',
                style: TextStyle(fontSize: 12, color: primaryFg),
              ),
            ),
            const SizedBox(height: 10),
            Text(
              '继承岗位（父 Bot）',
              style: TextStyle(
                fontSize: 12,
                fontWeight: FontWeight.w600,
                color: secondaryFg,
              ),
            ),
            const SizedBox(height: 6),
            if (parents.isNotEmpty)
              Wrap(
                spacing: 8,
                runSpacing: 6,
                children: <Widget>[
                  for (final BotItem p in parents)
                    BfSelectPill(
                      key: Key('spawn_parent_${p.id}'),
                      label: p.name,
                      selected: p.id == _selectedParentId,
                      compact: true,
                      onTap: () => setState(() => _syncFromParent(p)),
                    ),
                ],
              ),
          ],

          const SizedBox(height: 14),
          TextField(
            key: Key(
              _isTempWorker
                  ? 'spawn_worker_name_input'
                  : 'plush_editor_name_input',
            ),
            controller: _nameCtrl,
            decoration: InputDecoration(
              labelText: _isTempWorker ? '分身名称（留空自动编号）' : 'Bot 名称',
              hintText: _isTempWorker ? '例如：研发·1' : '例如：架构师 / 审片员',
              border: const OutlineInputBorder(),
              isDense: true,
            ),
            onChanged: (_) => setState(() {}),
          ),
          const SizedBox(height: 10),
          TextField(
            key: const Key('plush_editor_role_input'),
            controller: _roleCtrl,
            decoration: const InputDecoration(
              labelText: '岗位职责',
              hintText: '例如：架构师 / 研发 / 测试',
              border: OutlineInputBorder(),
              isDense: true,
            ),
          ),

          ClipRect(
            child: AnimatedSize(
              duration: const Duration(milliseconds: 180),
              curve: Curves.easeOutCubic,
              alignment: Alignment.topCenter,
              child: _plushPickerExpanded
                  ? Padding(
                      padding: const EdgeInsets.only(top: 12),
                      child: PlushLookPicker(
                        look: _look,
                        onUpdateLook:
                            (PlushLook Function(PlushLook current) updater) =>
                                setState(() => _look = updater(_look)),
                      ),
                    )
                  : const SizedBox.shrink(),
            ),
          ),

          if (!_isTempWorker && groups.isNotEmpty) ...<Widget>[
            const SizedBox(height: 12),
            Text(
              '所属分组',
              style: TextStyle(
                fontSize: 12,
                fontWeight: FontWeight.w600,
                color: secondaryFg,
              ),
            ),
            const SizedBox(height: 6),
            Wrap(
              spacing: 6,
              runSpacing: 6,
              children: <Widget>[
                for (final BotGroupItem g in groups)
                  BfSelectPill(
                    key: Key('plush_group_${g.id}'),
                    label: g.name,
                    selected: _selectedGroupId == g.id,
                    compact: true,
                    onTap: () => setState(() => _selectedGroupId = g.id),
                  ),
              ],
            ),
          ],

          const Divider(height: 24),
          Text(
            _isTempWorker
                ? '厂商、模型、推理强度与权限（继承自父岗位）'
                : '厂商、模型、推理强度与权限模式',
            style: Theme.of(context).textTheme.titleSmall,
          ),
          const SizedBox(height: 8),
          ModelTierSelectorSection(
            vendorId: _vendorId,
            modelId: _modelId,
            reasoningTier: _reasoningTier,
            serviceTier: _serviceTier,
            permMode: _permMode,
            vendorGroups: catalogVendors,
            isModelVisible: vis.isModelVisible,
            onVendorModelTierSelected: (
              String nextVendor,
              String nextModel,
              String nextTier,
            ) {
              final NormalizedModelTierSelection normalized =
                  ModelTierSelectionHelper.normalize(
                vendorId: nextVendor,
                modelId: nextModel,
                reasoningTier: nextTier,
                serviceTier: _serviceTier,
                permMode: _permMode,
                catalogVendors: catalogVendors,
              );
              setState(() {
                _vendorId = normalized.vendorId;
                _modelId = normalized.modelId;
                _reasoningTier = normalized.reasoningTier;
                _serviceTier = normalized.serviceTier;
                _permMode = normalized.permMode;
              });
            },
            onVendorModelSelected: (String nextVendor, String nextModel) {
              final NormalizedModelTierSelection normalized =
                  ModelTierSelectionHelper.normalize(
                vendorId: nextVendor,
                modelId: nextModel,
                reasoningTier: _reasoningTier,
                serviceTier: _serviceTier,
                permMode: _permMode,
                catalogVendors: catalogVendors,
              );
              setState(() {
                _vendorId = normalized.vendorId;
                _modelId = normalized.modelId;
                _reasoningTier = normalized.reasoningTier;
                _serviceTier = normalized.serviceTier;
                _permMode = normalized.permMode;
              });
            },
            onModelChanged: (String v) => setState(() => _modelId = v),
            onReasoningTierChanged: (String v) =>
                setState(() => _reasoningTier = v),
            onServiceTierChanged: (String v) =>
                setState(() => _serviceTier = v),
            onPermModeChanged: (String v) => setState(() => _permMode = v),
          ),

          const SizedBox(height: 12),
          TextField(
            key: Key(
              _isTempWorker
                  ? 'spawn_worker_task_input'
                  : 'plush_editor_prompt_input',
            ),
            controller: _promptOrTaskCtrl,
            maxLines: 2,
            decoration: InputDecoration(
              labelText: _isTempWorker ? '临时任务说明 / 独立目录（可选）' : '角色提示词（可选）',
              hintText: _isTempWorker
                  ? '描述该分身的临时任务或工作目录…'
                  : '定义该 Bot 的职责与协作风格…',
              border: const OutlineInputBorder(),
              isDense: true,
            ),
          ),

          if (!_isTempWorker) ...<Widget>[
            const SizedBox(height: 6),
            SwitchListTile.adaptive(
              key: const Key('plush_editor_pinned_switch'),
              contentPadding: EdgeInsets.zero,
              title: Text(
                '置顶此 Bot',
                style: TextStyle(fontSize: 13.5, color: primaryFg),
              ),
              value: _pinned,
              onChanged: (bool v) => setState(() => _pinned = v),
            ),
            const Divider(height: 18),
            Row(
              children: <Widget>[
                const BfLinearIcon(
                  BfIconKind.shield,
                  size: 15,
                  color: BfPalette.sky,
                ),
                const SizedBox(width: 6),
                Text(
                  '无明文代填授权',
                  style: TextStyle(
                    fontSize: 13,
                    fontWeight: FontWeight.w700,
                    color: primaryFg,
                  ),
                ),
              ],
            ),
            const SizedBox(height: 2),
            Text(
              '由核心直接注入目标终端/输入框，AI 永远无法读取密码明文',
              style: TextStyle(fontSize: 11.5, color: secondaryFg),
            ),
            SwitchListTile.adaptive(
              key: const Key('bot_vault_fill_term_toggle'),
              contentPadding: EdgeInsets.zero,
              title: Text(
                '终端代填',
                style: TextStyle(fontSize: 13.5, color: primaryFg),
              ),
              value: _vaultFillTerm,
              onChanged: (bool v) async {
                final bool prev = _vaultFillTerm;
                setState(() => _vaultFillTerm = v);
                if (_isEdit) {
                  final bool ok = await ref
                      .read(workspaceProvider.notifier)
                      .updateBot(botId: widget.existingBot!.id, vaultFillTerm: v);
                  if (!ok && mounted) {
                    setState(() => _vaultFillTerm = prev);
                    showBfTopToast(context, '更新终端代填权限失败', kind: BfToastKind.error);
                  }
                }
              },
            ),
            SwitchListTile.adaptive(
              key: const Key('bot_vault_fill_browser_toggle'),
              contentPadding: EdgeInsets.zero,
              title: Text(
                '浏览器代填',
                style: TextStyle(fontSize: 13.5, color: primaryFg),
              ),
              value: _vaultFillBrowser,
              onChanged: (bool v) async {
                final bool prev = _vaultFillBrowser;
                setState(() => _vaultFillBrowser = v);
                if (_isEdit) {
                  final bool ok = await ref
                      .read(workspaceProvider.notifier)
                      .updateBot(
                        botId: widget.existingBot!.id,
                        vaultFillBrowser: v,
                      );
                  if (!ok && mounted) {
                    setState(() => _vaultFillBrowser = prev);
                    showBfTopToast(context, '更新浏览器代填权限失败', kind: BfToastKind.error);
                  }
                }
              },
            ),
          ],

          if (_errorMsg != null && _errorMsg!.isNotEmpty) ...<Widget>[
            const SizedBox(height: 8),
            Text(
              _errorMsg!,
              key: Key(
                _isTempWorker ? 'spawn_worker_error' : 'plush_editor_error',
              ),
              style: const TextStyle(fontSize: 12, color: BfPalette.rose),
            ),
          ],
        ],
      ),
    );
  }
}
