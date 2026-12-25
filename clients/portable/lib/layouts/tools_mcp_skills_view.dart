import 'dart:async';
import 'dart:convert';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../shared/proto/gen/rpc.gen.dart';
import '../shared/state/app_providers.dart';
import '../shared/state/workspace_state.dart';
import '../shared/theme/bf_ui_primitives.dart';

/// Global MCP & Scoped Skills manager (`BF-495`):
/// - Removes all per-Bot MCP assignment UI (`按 Bot 分配工具与资产`).
/// - MCP connections are strictly global (`+ 添加 MCP` + global enable/disable toggle).
/// - Skills (`+ 添加技能`) preserve per-project / per-role-Bot scope filtering.
class ToolsMcpSkillsView extends ConsumerStatefulWidget {
  const ToolsMcpSkillsView({
    super.key,
    this.initialTab = 'mcp',
  });

  /// `'mcp'` | `'skills'`
  final String initialTab;

  @override
  ConsumerState<ToolsMcpSkillsView> createState() => _ToolsMcpSkillsViewState();
}

class _PortableAssetRow {
  const _PortableAssetRow({
    required this.id,
    required this.kind,
    required this.name,
    required this.detail,
    required this.enabled,
    this.source = 'custom',
    this.specMap = const <String, Object?>{},
    this.transport = 'stdio',
    this.projId = 'all',
    this.scope = 'all',
  });

  final String id;
  final String kind;
  final String name;
  final String detail;
  final bool enabled;
  final String source;
  final Map<String, Object?> specMap;
  final String transport;
  final String projId;
  final String scope;

  _PortableAssetRow copyWith({
    bool? enabled,
    String? scope,
    Map<String, Object?>? specMap,
  }) =>
      _PortableAssetRow(
        id: id,
        kind: kind,
        name: name,
        detail: detail,
        enabled: enabled ?? this.enabled,
        source: source,
        specMap: specMap ?? this.specMap,
        transport: transport,
        projId: projId,
        scope: scope ?? this.scope,
      );
}

class _ToolsMcpSkillsViewState extends ConsumerState<ToolsMcpSkillsView> {
  late String _tab;
  String _selectedProjId = 'all';
  String _selectedScope = 'all';
  bool _adding = false;
  final TextEditingController _nameCtrl = TextEditingController();
  final TextEditingController _detailCtrl = TextEditingController();
  final List<_PortableAssetRow> _items = <_PortableAssetRow>[];

  @override
  void initState() {
    super.initState();
    _tab = widget.initialTab == 'skills' ? 'skills' : 'mcp';
    WidgetsBinding.instance.addPostFrameCallback((_) => unawaited(_loadAssets()));
  }

  @override
  void dispose() {
    _nameCtrl.dispose();
    _detailCtrl.dispose();
    super.dispose();
  }

  Future<void> _loadAssets() async {
    try {
      final Map<String, Object?> resp = await ref.read(primaryConnectorProvider).call(
        'acct.asset.list',
        const <String, Object?>{},
        linkId: BfRpcIds.acctAssetList,
      );
      final Object? raw = resp['items'] ?? resp['assets'];
      if (raw is! List<Object?> || !mounted) {
        return;
      }
      final List<_PortableAssetRow> loaded = <_PortableAssetRow>[];
      for (final Object? entry in raw) {
        if (entry is! Map<Object?, Object?>) {
          continue;
        }
        final String kind = (entry['kind'] ?? '').toString().trim().toLowerCase();
        if (kind != 'mcp' && kind != 'skill') {
          continue;
        }
        Map<String, Object?> meta = <String, Object?>{};
        final Object? cfgRaw =
            entry['spec_json'] ?? entry['config_json'] ?? entry['content'];
        if (cfgRaw is String && cfgRaw.trim().startsWith('{')) {
          try {
            final Object? dec = jsonDecode(cfgRaw);
            if (dec is Map<Object?, Object?>) {
              meta = <String, Object?>{
                for (final MapEntry<Object?, Object?> e in dec.entries)
                  if (e.key != null) e.key.toString(): e.value,
              };
            }
          } on Object {
            // Keep plain string detail fallback.
          }
        }
        final String sourceRaw = (entry['source'] ?? '').toString().trim();
        final String source = sourceRaw.isEmpty ? 'custom' : sourceRaw;
        final String cmdDetail = () {
          final Object? cmd = meta['command'] ?? meta['cmd'];
          if (cmd != null && cmd.toString().trim().isNotEmpty) {
            final Object? args = meta['args'];
            if (args is List<Object?> && args.isNotEmpty) {
              return '${cmd.toString().trim()} ${args.map((Object? a) => a.toString()).join(' ')}';
            }
            return cmd.toString().trim();
          }
          return (meta['summary'] ?? meta['url'] ?? cfgRaw ?? '').toString().trim();
        }();
        bool enabled = true;
        if (meta.containsKey('enabled')) {
          enabled = meta['enabled'] != false;
        } else if (entry.containsKey('enabled')) {
          enabled = entry['enabled'] != false;
        } else if (entry['assignments'] is List<Object?> &&
            (entry['assignments']! as List<Object?>).isNotEmpty) {
          final List<Object?> assigns = entry['assignments']! as List<Object?>;
          enabled = assigns.any(
            (Object? a) => a is Map<Object?, Object?> && a['enabled'] != false,
          );
        }
        loaded.add(
          _PortableAssetRow(
            id: (entry['id'] ?? '${kind}_${loaded.length}').toString(),
            kind: kind,
            name: (entry['name'] ?? '').toString().trim(),
            detail: cmdDetail,
            enabled: enabled,
            source: source,
            specMap: Map<String, Object?>.unmodifiable(meta),
            transport: (meta['transport'] ?? 'stdio').toString(),
            projId: (meta['projId'] ?? 'all').toString(),
            scope: (meta['scope'] ?? 'all').toString(),
          ),
        );
      }
      setState(() {
        _items
          ..clear()
          ..addAll(loaded);
      });
    } on Object {
      // Keep local list when offline.
    }
  }

  Future<void> _addItem() async {
    final String name = _nameCtrl.text.trim();
    final String detail = _detailCtrl.text.trim();
    if (name.isEmpty) {
      return;
    }
    final bool isMcp = _tab == 'mcp';
    final String resolvedDetail = detail.isEmpty
        ? (isMcp ? 'npx -y @modelcontextprotocol/server' : '自定义技能规则')
        : detail;
    final Map<String, Object?> specMap = <String, Object?>{
      if (isMcp) 'command': resolvedDetail else 'summary': resolvedDetail,
      if (isMcp) 'transport': 'stdio',
      'projId': isMcp ? 'all' : _selectedProjId,
      'scope': isMcp ? 'all' : _selectedScope,
      'enabled': true,
    };
    final _PortableAssetRow item = _PortableAssetRow(
      id: '${isMcp ? 'mcp' : 'skill'}_${DateTime.now().millisecondsSinceEpoch}',
      kind: isMcp ? 'mcp' : 'skill',
      name: name,
      detail: resolvedDetail,
      enabled: true,
      source: 'custom',
      specMap: Map<String, Object?>.unmodifiable(specMap),
      projId: isMcp ? 'all' : _selectedProjId,
      scope: isMcp ? 'all' : _selectedScope,
    );
    setState(() {
      _items.insert(0, item);
      _nameCtrl.clear();
      _detailCtrl.clear();
      _adding = false;
    });
    try {
      await ref.read(primaryConnectorProvider).call(
        'acct.asset.upsert',
        <String, Object?>{
          'kind': item.kind,
          'name': item.name,
          'source': item.source,
          'spec_json': jsonEncode(specMap),
        },
        linkId: BfRpcIds.acctAssetUpsert,
      );
    } on Object {
      // Optimistic local state preserved.
    }
  }

  Future<void> _toggleItem(_PortableAssetRow item) async {
    final bool next = !item.enabled;
    final Map<String, Object?> nextSpec = Map<String, Object?>.from(item.specMap)
      ..['enabled'] = next;
    setState(() {
      final int idx = _items.indexWhere((_PortableAssetRow e) => e.id == item.id);
      if (idx >= 0) {
        _items[idx] = item.copyWith(
          enabled: next,
          specMap: Map<String, Object?>.unmodifiable(nextSpec),
        );
      }
    });
    try {
      await ref.read(primaryConnectorProvider).call(
        'acct.asset.upsert',
        <String, Object?>{
          if (int.tryParse(item.id) != null) 'id': int.parse(item.id),
          'kind': item.kind,
          'name': item.name,
          'source': item.source,
          'spec_json': jsonEncode(nextSpec),
        },
        linkId: BfRpcIds.acctAssetUpsert,
      );
    } on Object {
      // Keep toggled state when offline.
    }
  }

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final WorkspaceState ws = ref.watch(workspaceProvider);
    final bool isMcp = _tab == 'mcp';
    final List<_PortableAssetRow> rows = _items.where((_PortableAssetRow e) {
      if (e.kind != (isMcp ? 'mcp' : 'skill')) {
        return false;
      }
      if (isMcp) {
        return true;
      }
      final bool projOk = _selectedProjId == 'all' ||
          e.projId == 'all' ||
          e.projId == _selectedProjId;
      final bool scopeOk = _selectedScope == 'all' ||
          e.scope == 'all' ||
          e.scope == _selectedScope;
      return projOk && scopeOk;
    }).toList();

    return ListView(
      key: const Key('tools_mcp_skills_view'),
      padding: const EdgeInsets.all(14),
      children: <Widget>[
        BfPillSegmentedControl<String>(
          key: const Key('tools_mcp_skills_tabs'),
          selected: _tab,
          segments: const <BfPillSegment<String>>[
            BfPillSegment<String>(
              value: 'mcp',
              label: 'MCP',
              itemKey: Key('tools_tab_mcp'),
            ),
            BfPillSegment<String>(
              value: 'skills',
              label: '技能',
              itemKey: Key('tools_tab_skills'),
            ),
          ],
          onChanged: (String v) => setState(() {
            _tab = v;
            _adding = false;
          }),
        ),
        const SizedBox(height: 12),
        Row(
          children: <Widget>[
            Expanded(
              child: Text(
                isMcp ? 'MCP（全局启停，自动生效）' : '技能（按项目 / 岗位 Bot 生效）',
                style: TextStyle(
                  fontSize: 13,
                  fontWeight: FontWeight.w700,
                  color: primaryFg,
                ),
              ),
            ),
            FilledButton(
              key: Key(isMcp ? 'tools_add_mcp_btn' : 'tools_add_skill_btn'),
              onPressed: () => setState(() => _adding = !_adding),
              child: Text(isMcp ? '+ 添加 MCP' : '+ 添加技能'),
            ),
          ],
        ),
        if (!isMcp) ...<Widget>[
          const SizedBox(height: 8),
          Wrap(
            key: const Key('skills_scope_filter_bar'),
            spacing: 6,
            runSpacing: 6,
            children: <Widget>[
              BfSelectPill(
                label: '全部项目',
                selected: _selectedProjId == 'all',
                compact: true,
                onTap: () => setState(() {
                  _selectedProjId = 'all';
                  _selectedScope = 'all';
                }),
              ),
              for (final ProjectItem p in ws.projects)
                BfSelectPill(
                  label: p.name,
                  selected: _selectedProjId == '${p.id}',
                  compact: true,
                  onTap: () => setState(() {
                    _selectedProjId = '${p.id}';
                    _selectedScope = 'all';
                  }),
                ),
              BfSelectPill(
                label: '全部岗位',
                selected: _selectedScope == 'all',
                compact: true,
                accentColor: BfPalette.sky,
                onTap: () => setState(() => _selectedScope = 'all'),
              ),
              for (final BotItem b in ws.botsForActiveProject)
                BfSelectPill(
                  label: b.name,
                  selected: _selectedScope == 'bot:${b.id}',
                  compact: true,
                  accentColor: BfPalette.sky,
                  onTap: () => setState(() => _selectedScope = 'bot:${b.id}'),
                ),
            ],
          ),
        ],
        if (_adding) ...<Widget>[
          const SizedBox(height: 10),
          BfSurfaceCard(
            key: Key(isMcp ? 'tools_mcp_form' : 'tools_skill_form'),
            darkMode: isDark,
            borderRadius: 14,
            padding: const EdgeInsets.all(12),
            child: Column(
              crossAxisAlignment: CrossAxisAlignment.stretch,
              children: <Widget>[
                TextField(
                  key: const Key('tools_asset_name_input'),
                  controller: _nameCtrl,
                  decoration: InputDecoration(
                    labelText: isMcp ? 'MCP 名称' : '技能名称',
                    border: const OutlineInputBorder(),
                    isDense: true,
                  ),
                ),
                const SizedBox(height: 8),
                TextField(
                  key: const Key('tools_asset_detail_input'),
                  controller: _detailCtrl,
                  decoration: InputDecoration(
                    labelText: isMcp ? '启动命令或服务 URL' : '技能说明与规则',
                    border: const OutlineInputBorder(),
                    isDense: true,
                  ),
                ),
                const SizedBox(height: 8),
                Row(
                  mainAxisAlignment: MainAxisAlignment.end,
                  children: <Widget>[
                    TextButton(
                      onPressed: () => setState(() => _adding = false),
                      child: const Text('取消'),
                    ),
                    const SizedBox(width: 6),
                    FilledButton(
                      key: const Key('tools_asset_save_btn'),
                      onPressed: _addItem,
                      child: const Text('保存'),
                    ),
                  ],
                ),
              ],
            ),
          ),
        ],
        const SizedBox(height: 10),
        if (rows.isEmpty)
          BfSurfaceCard(
            darkMode: isDark,
            borderRadius: 14,
            padding: const EdgeInsets.all(18),
            child: Text(
              isMcp
                  ? '暂无 MCP，点击上方「+ 添加 MCP」配置全局服务。'
                  : '当前范围暂无技能，点击上方「+ 添加技能」。',
              textAlign: TextAlign.center,
              style: TextStyle(fontSize: 12.5, color: secondaryFg),
            ),
          )
        else
          for (final _PortableAssetRow item in rows)
            Padding(
              padding: const EdgeInsets.only(bottom: 8),
              child: BfSurfaceCard(
                key: Key('tools_asset_row_${item.id}'),
                darkMode: isDark,
                borderRadius: 14,
                padding: const EdgeInsets.symmetric(
                  horizontal: 12,
                  vertical: 10,
                ),
                child: Row(
                  children: <Widget>[
                    Expanded(
                      child: Column(
                        crossAxisAlignment: CrossAxisAlignment.start,
                        children: <Widget>[
                          Text(
                            item.name,
                            style: TextStyle(
                              fontSize: 13,
                              fontWeight: FontWeight.w700,
                              color: primaryFg,
                            ),
                          ),
                          const SizedBox(height: 2),
                          Text(
                            item.detail,
                            maxLines: 1,
                            overflow: TextOverflow.ellipsis,
                            style: TextStyle(fontSize: 11.5, color: secondaryFg),
                          ),
                        ],
                      ),
                    ),
                    Switch.adaptive(
                      key: Key('tools_asset_toggle_${item.id}'),
                      value: item.enabled,
                      onChanged: (_) => _toggleItem(item),
                    ),
                  ],
                ),
              ),
            ),
      ],
    );
  }
}
