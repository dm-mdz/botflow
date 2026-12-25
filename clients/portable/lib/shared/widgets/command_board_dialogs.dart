// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../state/app_providers.dart';
import '../state/workspace_state.dart';
import '../theme/bf_ui_primitives.dart';
import 'desktop_modal_frame.dart';

/// Shared custom reject/deny reason dialog enforcing P3-REQ-024 non-empty validation.
Future<String?> showRejectReasonDialog(
  BuildContext context, {
  required String title,
  String hintText = '请填写驳回/拒绝原因（必填）',
}) {
  return showBfDesktopDialog<String>(
    context: context,
    builder: (BuildContext dialogContext) => _RejectReasonDialog(
      title: title,
      hintText: hintText,
    ),
  );
}

class _RejectReasonDialog extends StatefulWidget {
  const _RejectReasonDialog({
    required this.title,
    required this.hintText,
  });

  final String title;
  final String hintText;

  @override
  State<_RejectReasonDialog> createState() => _RejectReasonDialogState();
}

class _RejectReasonDialogState extends State<_RejectReasonDialog> {
  final TextEditingController _ctrl = TextEditingController();
  String? _error;

  @override
  void dispose() {
    _ctrl.dispose();
    super.dispose();
  }

  void _confirm() {
    final String reason = _ctrl.text.trim();
    if (reason.isEmpty) {
      setState(() => _error = '原因不能为空，请说明具体修改或拒绝理由');
      return;
    }
    Navigator.of(context).pop(reason);
  }

  @override
  Widget build(BuildContext context) {
    return BfDesktopModalFrame(
      key: const Key('reject_reason_dialog'),
      title: widget.title,
      maxWidth: 440,
      actions: <Widget>[
        BfModalButton.secondary(
          label: '取消',
          onPressed: () => Navigator.of(context).pop(),
        ),
        BfModalButton.primary(
          key: const Key('reject_reason_confirm_btn'),
          label: '确认提交',
          onPressed: _confirm,
        ),
      ],
      child: TextField(
        key: const Key('reject_reason_input'),
        controller: _ctrl,
        maxLines: 3,
        autofocus: true,
        decoration: InputDecoration(
          hintText: widget.hintText,
          errorText: _error,
          border: const OutlineInputBorder(),
          isDense: true,
        ),
        onChanged: (_) {
          if (_error != null) {
            setState(() => _error = null);
          }
        },
      ),
    );
  }
}

/// Bottom sheet editor for project stages (`chat.proj.update(5891)`).
class ProjectStageEditorSheet extends StatefulWidget {
  const ProjectStageEditorSheet({
    super.key,
    required this.projectName,
    required this.initialStages,
  });

  final String projectName;
  final List<ProjectStage> initialStages;

  @override
  State<ProjectStageEditorSheet> createState() =>
      _ProjectStageEditorSheetState();
}

class _ProjectStageEditorSheetState extends State<ProjectStageEditorSheet> {
  late List<ProjectStage> _stages;
  final TextEditingController _newStageCtrl = TextEditingController();

  @override
  void initState() {
    super.initState();
    _stages = List<ProjectStage>.from(widget.initialStages);
  }

  @override
  void dispose() {
    _newStageCtrl.dispose();
    super.dispose();
  }

  void _addStage() {
    final String title = _newStageCtrl.text.trim();
    if (title.isEmpty) {
      return;
    }
    setState(() {
      _stages.add(
        ProjectStage(
          id: 'st_${DateTime.now().millisecondsSinceEpoch}_${_stages.length}',
          title: title,
          completed: false,
        ),
      );
      _newStageCtrl.clear();
    });
  }

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    return BfDesktopModalFrame(
      key: const Key('project_stage_editor_sheet'),
      wrapInDialog: false,
      title: '编辑项目阶段 · ${widget.projectName}',
      maxWidth: 480,
      actions: <Widget>[
        BfModalButton.secondary(
          label: '取消',
          onPressed: () => Navigator.of(context).maybePop(),
        ),
        BfModalButton.primary(
          key: const Key('stage_editor_save_btn'),
          label: '保存',
          onPressed: () => Navigator.of(context).pop(_stages),
        ),
      ],
      child: Column(
        mainAxisSize: MainAxisSize.min,
        crossAxisAlignment: CrossAxisAlignment.stretch,
        children: <Widget>[
          for (int i = 0; i < _stages.length; i++)
            ListTile(
              dense: true,
              contentPadding: EdgeInsets.zero,
              leading: Checkbox(
                value: _stages[i].completed,
                visualDensity: VisualDensity.compact,
                onChanged: (bool? v) {
                  setState(() {
                    _stages[i] = _stages[i].copyWith(completed: v ?? false);
                  });
                },
              ),
              title: Text(_stages[i].title),
              trailing: IconButton(
                icon: BfLinearIcon(
                  BfIconKind.trash,
                  size: 16,
                  color: BfPalette.textSecondary(isDark),
                ),
                onPressed: () => setState(() => _stages.removeAt(i)),
              ),
            ),
          const SizedBox(height: 8),
          Row(
            children: <Widget>[
              Expanded(
                child: TextField(
                  key: const Key('stage_editor_new_input'),
                  controller: _newStageCtrl,
                  decoration: const InputDecoration(
                    hintText: '新增阶段名称…',
                    border: OutlineInputBorder(),
                    isDense: true,
                  ),
                ),
              ),
              const SizedBox(width: 8),
              BfModalButton.secondary(
                key: const Key('stage_editor_add_btn'),
                label: '添加',
                onPressed: _addStage,
              ),
            ],
          ),
        ],
      ),
    );
  }
}

/// Dialog for creating, renaming, or archiving a project (`chat.proj.create/update/archive`).
class ProjectEditDialog extends ConsumerStatefulWidget {
  const ProjectEditDialog({
    super.key,
    this.existingProject,
  });

  final ProjectItem? existingProject;

  static Future<void> show(
    BuildContext context, {
    ProjectItem? existingProject,
  }) {
    return showBfDesktopDialog<void>(
      context: context,
      builder: (_) => ProjectEditDialog(existingProject: existingProject),
    );
  }

  @override
  ConsumerState<ProjectEditDialog> createState() => _ProjectEditDialogState();
}

class _ProjectEditDialogState extends ConsumerState<ProjectEditDialog> {
  late final TextEditingController _nameCtrl;
  late bool _extDirector;

  bool get _isEdit => widget.existingProject != null;

  @override
  void initState() {
    super.initState();
    _nameCtrl = TextEditingController(text: widget.existingProject?.name ?? '');
    _extDirector = widget.existingProject?.extDirector ?? false;
  }

  @override
  void dispose() {
    _nameCtrl.dispose();
    super.dispose();
  }

  Future<void> _submit() async {
    final String name = _nameCtrl.text.trim();
    if (name.isEmpty) {
      return;
    }
    final WorkspaceNotifier notifier = ref.read(workspaceProvider.notifier);
    if (_isEdit) {
      await notifier.updateProject(
        projId: widget.existingProject!.id,
        name: name,
        extDirector: _extDirector,
      );
    } else {
      await notifier.createProject(name: name);
    }
    if (mounted && Navigator.of(context).canPop()) {
      Navigator.of(context).pop();
    }
  }

  @override
  Widget build(BuildContext context) {
    final ProjectItem? existing = widget.existingProject;
    return BfDesktopModalFrame(
      key: const Key('project_edit_dialog'),
      title: _isEdit ? '编辑项目' : '新建项目',
      maxWidth: 460,
      footerLeading: existing != null
          ? BfModalButton.secondary(
              key: const Key('project_archive_btn'),
              label: existing.archived ? '取消归档' : '归档项目',
              onPressed: () async {
                await ref.read(workspaceProvider.notifier).archiveProject(
                      projId: existing.id,
                      archived: !existing.archived,
                    );
                if (context.mounted) {
                  Navigator.of(context).pop();
                }
              },
            )
          : null,
      actions: <Widget>[
        BfModalButton.secondary(
          label: '取消',
          onPressed: () => Navigator.of(context).pop(),
        ),
        BfModalButton.primary(
          key: const Key('project_save_btn'),
          label: _isEdit ? '保存' : '创建',
          onPressed: _submit,
        ),
      ],
      child: Column(
        mainAxisSize: MainAxisSize.min,
        crossAxisAlignment: CrossAxisAlignment.stretch,
        children: <Widget>[
          TextField(
            key: const Key('project_name_input'),
            controller: _nameCtrl,
            autofocus: true,
            decoration: const InputDecoration(
              labelText: '项目名称',
              border: OutlineInputBorder(),
              isDense: true,
            ),
          ),
          if (existing != null) ...<Widget>[
            const SizedBox(height: 10),
            SwitchListTile(
              key: const Key('project_ext_director_switch'),
              contentPadding: EdgeInsets.zero,
              dense: true,
              title: const Text('外部总控模式'),
              subtitle: const Text('允许外部主控接管项目任务编排'),
              value: _extDirector,
              onChanged: (bool v) => setState(() => _extDirector = v),
            ),
          ],
        ],
      ),
    );
  }
}
