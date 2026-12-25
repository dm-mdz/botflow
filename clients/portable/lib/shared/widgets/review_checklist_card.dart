// ignore: deprecated_member_use
import 'package:flutter/material.dart';

import '../state/interaction_registry.dart';
import '../state/todos_tasks_models.dart';
import '../theme/bf_ui_primitives.dart';

export '../state/todos_tasks_models.dart'
    show ReviewChecklistItemSpec, ReviewChecklistPayloadSpec;

/// 6. `review_checklist`: Declarative checkable review checklist card (`BF-499`, 0 Emoji).
class ReviewChecklistInteractionHandler extends InteractionHandler {
  const ReviewChecklistInteractionHandler();

  @override
  String get kind => InteractionKinds.reviewChecklist;

  @override
  int get priority => 82;

  @override
  Widget buildInlineCard(BuildContext context, InteractionRequest request, InteractionActions actions) =>
      ReviewChecklistCard(request: request, actions: actions);
}

class ReviewChecklistCard extends StatefulWidget {
  const ReviewChecklistCard({super.key, required this.request, required this.actions});

  final InteractionRequest request;
  final InteractionActions actions;

  @override
  State<ReviewChecklistCard> createState() => _ReviewChecklistCardState();
}

class _ReviewChecklistCardState extends State<ReviewChecklistCard> {
  late ReviewChecklistPayloadSpec _spec;
  late Map<String, bool> _checked;
  final Map<String, TextEditingController> _notes = <String, TextEditingController>{};
  final Set<String> _openNotes = <String>{};
  final TextEditingController _globalNote = TextEditingController();
  bool _submitting = false;
  bool _submitted = false;

  @override
  void initState() {
    super.initState();
    _initSpec();
  }

  void _disposeNotes() {
    for (final TextEditingController c in _notes.values) {
      c.dispose();
    }
    _notes.clear();
  }

  @override
  void didUpdateWidget(covariant ReviewChecklistCard oldWidget) {
    super.didUpdateWidget(oldWidget);
    if (oldWidget.request.id != widget.request.id) {
      _disposeNotes();
      _openNotes.clear();
      _globalNote.clear();
      _submitting = false;
      _submitted = false;
      _initSpec();
    }
  }

  void _initSpec() {
    _spec = ReviewChecklistPayloadSpec.parse(metadata: widget.request.metadata, fallbackDetail: widget.request.detail);
    _checked = <String, bool>{for (final ReviewChecklistItemSpec it in _spec.items) it.id: it.checked};
    for (final ReviewChecklistItemSpec it in _spec.items) {
      _notes[it.id] = TextEditingController(text: it.note);
      if (it.note.trim().isNotEmpty) _openNotes.add(it.id);
    }
  }

  @override
  void dispose() {
    _disposeNotes();
    _globalNote.dispose();
    super.dispose();
  }

  int get _checkedCount => _spec.items.where((ReviewChecklistItemSpec it) => _checked[it.id] == true).length;
  bool get _hasMissingReq => _spec.items.any((ReviewChecklistItemSpec it) => it.required && _checked[it.id] != true);
  bool get _canSubmit => _spec.items.isNotEmpty && !_hasMissingReq && (_spec.allowPartial || _checkedCount == _spec.items.length);

  Future<void> _submit(String action) async {
    if (_submitting || _submitted) return;
    setState(() => _submitting = true);
    try {
      final String? ansJson = action == 'allow_once'
          ? _spec.encodeReceiptJson(
              checkedMap: _checked,
              notesMap: _notes.map((String k, TextEditingController v) => MapEntry<String, String>(k, v.text)),
              globalNote: _globalNote.text,
            )
          : null;
      final String note = _globalNote.text.trim();
      final bool ok = await (widget.actions.onSubmitReviewChecklist?.call(
            widget.request,
            action: action,
            answerJson: ansJson,
            note: note.isEmpty ? null : note,
          ) ??
          Future<bool>.value(true));
      if (mounted && ok) setState(() => _submitted = true);
    } finally {
      if (mounted) setState(() => _submitting = false);
    }
  }

  Color _badgeColor(String b) => switch (b.toUpperCase()) { 'P0' => BfPalette.rose, 'P1' => BfPalette.amber, _ => BfPalette.sky };

  Widget _buildItemRow(ReviewChecklistItemSpec it, bool isDark, Color fg, Color subFg) {
    final bool isOn = _checked[it.id] == true;
    final bool noteOpen = _openNotes.contains(it.id);
    final String id = widget.request.id;
    return Padding(
      key: Key('checklist_item_${id}_${it.id}'),
      padding: const EdgeInsets.only(bottom: 4),
      child: Column(crossAxisAlignment: CrossAxisAlignment.stretch, children: <Widget>[
        Row(children: <Widget>[
          GestureDetector(
            key: Key('checklist_check_${id}_${it.id}'),
            behavior: HitTestBehavior.opaque,
            onTap: () => setState(() => _checked[it.id] = !isOn),
            child: SizedBox(width: 36, height: 36, child: Center(child: Container(
              width: 18,
              height: 18,
              decoration: BoxDecoration(
                color: isOn ? BfPalette.sky : Colors.transparent,
                borderRadius: BorderRadius.circular(5),
                border: Border.all(color: isOn ? BfPalette.sky : BfPalette.textMuted(isDark), width: 1.5),
              ),
              alignment: Alignment.center,
              child: isOn ? const BfLinearIcon(BfIconKind.check, size: 12, color: Colors.white, strokeWidth: 2.3) : null,
            ))),
          ),
          Expanded(
            child: Column(crossAxisAlignment: CrossAxisAlignment.start, children: <Widget>[
              Wrap(spacing: 5, crossAxisAlignment: WrapCrossAlignment.center, children: <Widget>[
                Text(it.title, style: TextStyle(fontSize: 12.5, fontWeight: FontWeight.w600, color: fg)),
                if (it.badge.isNotEmpty) BfStatusPill(label: it.badge, color: _badgeColor(it.badge)),
                if (it.required) const BfStatusPill(label: '必填', color: BfPalette.rose),
              ]),
              if (it.detail.isNotEmpty)
                Text(it.detail, maxLines: 1, overflow: TextOverflow.ellipsis, style: TextStyle(fontSize: 11, color: subFg)),
            ]),
          ),
          if (it.allowNote)
            Tooltip(
              message: '批注',
              child: GestureDetector(key: Key('checklist_note_toggle_${id}_${it.id}'), behavior: HitTestBehavior.opaque, onTap: () => setState(() => noteOpen ? _openNotes.remove(it.id) : _openNotes.add(it.id)), child: SizedBox(width: 36, height: 36, child: Center(child: BfLinearIcon(BfIconKind.pencil, size: 14, color: noteOpen ? BfPalette.sky : subFg)))),
            ),
        ]),
        if (noteOpen)
          Padding(
            padding: const EdgeInsets.only(left: 36, top: 2),
            child: TextField(key: Key('checklist_note_input_${id}_${it.id}'), controller: _notes[it.id], style: TextStyle(fontSize: 12, color: fg), decoration: InputDecoration(isDense: true, hintText: it.notePlaceholder, contentPadding: const EdgeInsets.symmetric(horizontal: 8, vertical: 6))),
          ),
      ]),
    );
  }

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final Color fg = BfPalette.textPrimary(isDark);
    final Color subFg = BfPalette.textSecondary(isDark);
    final String id = widget.request.id;
    if (_submitted) {
      return BfSurfaceCard(
        key: Key('checklist_submitted_$id'),
        darkMode: isDark,
        borderRadius: 16,
        padding: const EdgeInsets.all(12),
        child: Row(children: <Widget>[const BfLinearIcon(BfIconKind.check, size: 16, color: BfPalette.emerald), const SizedBox(width: 8), Expanded(child: Text('已提交评审结论 · 已选 $_checkedCount/${_spec.items.length}', style: TextStyle(fontSize: 12.5, fontWeight: FontWeight.w600, color: fg)))]),
      );
    }

    final bool allOn = _spec.items.isNotEmpty && _checkedCount == _spec.items.length;
    final Set<String> secIds = _spec.sections.map((({String id, String title}) s) => s.id).toSet();
    return BfSurfaceCard(
      key: Key('interaction_card_review_checklist_$id'),
      darkMode: isDark,
      borderRadius: 16,
      padding: const EdgeInsets.all(12),
      child: Column(crossAxisAlignment: CrossAxisAlignment.stretch, mainAxisSize: MainAxisSize.min, children: <Widget>[
        Row(children: <Widget>[
          const BfLinearIcon(BfIconKind.list, size: 16, color: BfPalette.sky),
          const SizedBox(width: 7),
          Expanded(child: Text(widget.request.title.isNotEmpty ? widget.request.title : '评审清单', maxLines: 1, overflow: TextOverflow.ellipsis, style: TextStyle(fontSize: 13, fontWeight: FontWeight.w700, color: fg))),
          BfStatusPill(label: '已选 $_checkedCount/${_spec.items.length}', color: BfPalette.sky),
          if (_spec.items.isNotEmpty)
            TextButton(
              key: Key('checklist_toggle_all_$id'),
              style: TextButton.styleFrom(padding: const EdgeInsets.symmetric(horizontal: 6), minimumSize: const Size(36, 32)),
              onPressed: () => setState(() { for (final ReviewChecklistItemSpec it in _spec.items) { _checked[it.id] = !allOn; } }),
              child: Text(allOn ? '清空' : '全选', style: const TextStyle(fontSize: 11.5)),
            ),
        ]),
        if (_spec.summary.isNotEmpty) Padding(padding: const EdgeInsets.only(top: 4), child: Text(_spec.summary, maxLines: 2, overflow: TextOverflow.ellipsis, style: TextStyle(fontSize: 11.5, color: subFg))),
        const SizedBox(height: 6),
        if (_spec.items.isEmpty)
          Text('评审清单载荷不完整或无有效条目', key: Key('checklist_fallback_$id'), style: TextStyle(fontSize: 12, color: subFg))
        else
          ConstrainedBox(
            constraints: const BoxConstraints(maxHeight: 240),
            child: SingleChildScrollView(
              child: Column(crossAxisAlignment: CrossAxisAlignment.stretch, children: <Widget>[
                for (final ({String id, String title}) sec in _spec.sections) ...<Widget>[
                  Padding(padding: const EdgeInsets.only(top: 4, bottom: 2), child: Text(sec.title, style: TextStyle(fontSize: 11, fontWeight: FontWeight.w700, color: subFg))),
                  for (final ReviewChecklistItemSpec it in _spec.items.where((ReviewChecklistItemSpec x) => x.sectionId == sec.id)) _buildItemRow(it, isDark, fg, subFg),
                ],
                for (final ReviewChecklistItemSpec it in _spec.items.where((ReviewChecklistItemSpec x) => !secIds.contains(x.sectionId))) _buildItemRow(it, isDark, fg, subFg),
              ]),
            ),
          ),
        if (_spec.items.isNotEmpty) ...<Widget>[
          const SizedBox(height: 6),
          TextField(key: Key('checklist_global_note_$id'), controller: _globalNote, style: TextStyle(fontSize: 12, color: fg), decoration: InputDecoration(isDense: true, hintText: _spec.globalNotePlaceholder, contentPadding: const EdgeInsets.symmetric(horizontal: 10, vertical: 7))),
          if (!_canSubmit) Padding(padding: const EdgeInsets.only(top: 4), child: Text(_hasMissingReq ? '存在未勾选的必填评审项' : '请勾选全部条目后再提交', key: Key('checklist_required_hint_$id'), style: const TextStyle(fontSize: 11, color: BfPalette.rose))),
        ],
        const SizedBox(height: 8),
        Row(children: <Widget>[
          OutlinedButton(key: Key('checklist_deny_$id'), onPressed: _submitting ? null : () => _submit('deny'), child: const Text('暂不处理')),
          const SizedBox(width: 8),
          Expanded(child: FilledButton(key: Key('checklist_submit_$id'), onPressed: (_submitting || !_canSubmit) ? null : () => _submit('allow_once'), child: Text(_submitting ? '提交中…' : _spec.submitLabel))),
        ]),
      ]),
    );
  }
}
