import 'dart:convert';
import 'dart:typed_data';

import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../../plat/secure_storage_channel.dart';
import '../proto/gen/rpc.gen.dart';
import '../proto/primary_connector.dart';
import 'todos_decision_parser.dart';
import 'todos_tasks_models.dart';

/// DM v2.1 `DM_NOT_FOUND` (`-100003`) & legacy `-5` fallback for stale entity eviction (`BF-651`).
const int kDmNotFoundErrorCode = -100003;

const Set<int> kStaleTodoErrorCodes = <int>{
  BfErrors.bfSecETodoGone,
  BfErrors.bfSecETicketUsed,
  kDmNotFoundErrorCode,
  -5,
};

const Set<String> kStaleTodoErrorNames = <String>{
  'BF_SEC_E_TODO_GONE',
  'BF_SEC_E_TICKET_USED',
  'DM_NOT_FOUND',
};

const Set<int> kStaleDecisionErrorCodes = <int>{
  BfErrors.bfTaskEDecisionClosed,
  BfErrors.bfTaskENotFound,
  BfErrors.bfTaskEBadState,
  kDmNotFoundErrorCode,
  -5,
};

const Set<String> kStaleDecisionErrorNames = <String>{
  'BF_TASK_E_DECISION_CLOSED',
  'BF_TASK_E_NOT_FOUND',
  'BF_TASK_E_BAD_STATE',
  'DM_NOT_FOUND',
};

/// Returns true iff an RPC error payload represents a terminal stale/gone entity (`BF-651`).
bool isStaleRpcFailure(
  Map<String, Object?> resp,
  Set<int> staleCodes,
  Set<String> staleNames,
) {
  final int? code = readWireInt(resp['error_code'] ?? resp['code']);
  if (code != null && staleCodes.contains(code)) {
    return true;
  }
  final String name = (resp['error_name'] ?? resp['error'] ?? resp['name'] ?? '')
      .toString()
      .trim()
      .toUpperCase();
  return name.isNotEmpty && staleNames.contains(name);
}

bool _isApprovalsRpcSuccess(Map<String, Object?> resp) {
  if (resp['ok'] == false) return false;
  final Object? errCode = resp['error_code'];
  if (errCode is int && errCode != 0) return false;
  return resp['ok'] == true ||
      resp.containsKey('id') ||
      resp.containsKey('ref_id') ||
      resp.containsKey('items') ||
      resp.containsKey('vault_id');
}

/// Authoritative domain state for approvals (`sec.todo`), decisions (`task.decision`),
/// and vault metadata (`sec.vault`) (`BF-717`).
class ApprovalsState {
  const ApprovalsState({
    this.todos = const <ApprovalTodoItem>[],
    this.decisions = const <PendingDecisionItem>[],
    this.vaultItems = const <VaultMetadataItem>[],
    this.selectedTodoIds = const <String>{},
  });

  const ApprovalsState.empty()
      : todos = const <ApprovalTodoItem>[],
        decisions = const <PendingDecisionItem>[],
        vaultItems = const <VaultMetadataItem>[],
        selectedTodoIds = const <String>{};

  final List<ApprovalTodoItem> todos;
  final List<PendingDecisionItem> decisions;
  final List<VaultMetadataItem> vaultItems;
  final Set<String> selectedTodoIds;

  int get pendingDecisionCount =>
      decisions.where((PendingDecisionItem d) => !d.isAnswered).length;

  int get pendingApprovalCount => todos.length + pendingDecisionCount;

  ApprovalTodoItem? todoById(String todoId) {
    for (final ApprovalTodoItem t in todos) {
      if (t.todoId == todoId) return t;
    }
    return null;
  }

  List<ApprovalTodoItem> todosForScope({
    required int projId,
    required int convId,
  }) {
    return todos
        .where((ApprovalTodoItem t) => t.projId == projId && t.convId == convId)
        .toList();
  }

  ApprovalsState copyWith({
    List<ApprovalTodoItem>? todos,
    List<PendingDecisionItem>? decisions,
    List<VaultMetadataItem>? vaultItems,
    Set<String>? selectedTodoIds,
  }) {
    return ApprovalsState(
      todos: todos ?? this.todos,
      decisions: decisions ?? this.decisions,
      vaultItems: vaultItems ?? this.vaultItems,
      selectedTodoIds: selectedTodoIds ?? this.selectedTodoIds,
    );
  }
}

class ApprovalsNotifier extends StateNotifier<ApprovalsState> {
  ApprovalsNotifier(super.initial, {required PortableRpcClient rpc}) : _rpc = rpc;

  final PortableRpcClient _rpc;
  bool _disposed = false;

  void replaceState(ApprovalsState next) {
    if (!mounted) return;
    state = next;
  }

  @override
  void dispose() {
    if (_disposed) return;
    _disposed = true;
    super.dispose();
  }

  Future<bool> answerTodo({
    required String todoId,
    required String action,
    String? reason,
    String? answerJson,
  }) async {
    final ApprovalTodoItem? todo = state.todoById(todoId);
    if (todo == null) return false;
    if (todo.isSecureStore && action != 'deny') return false;
    if (todo.isRiskLocked && action == 'allow_always') return false;

    final Map<String, Object?> resp = await _rpc.call(
      'sec.todo.answer',
      <String, Object?>{
        'todo_id': todoId,
        'action': action,
        'is_human': true,
        if (reason != null && reason.trim().isNotEmpty) 'note': reason.trim(),
        if (answerJson != null && answerJson.trim().isNotEmpty)
          'answer_json': answerJson.trim(),
      },
      linkId: BfRpcIds.secTodoAnswer,
    );
    if (!_isApprovalsRpcSuccess(resp)) {
      if (isStaleRpcFailure(resp, kStaleTodoErrorCodes, kStaleTodoErrorNames)) {
        _evictTodoById(todoId);
      }
      return false;
    }
    _evictTodoById(todoId);
    return true;
  }

  void _evictTodoById(String todoId) {
    if (!mounted) return;
    final Set<String> nextSel = Set<String>.from(state.selectedTodoIds)
      ..remove(todoId);
    state = state.copyWith(
      todos: state.todos.where((ApprovalTodoItem t) => t.todoId != todoId).toList(),
      selectedTodoIds: nextSel,
    );
  }

  void toggleSelectTodo(String todoId) {
    final ApprovalTodoItem? todo = state.todoById(todoId);
    if (todo == null || todo.isRiskLocked || todo.isSecureStore) return;
    final Set<String> next = Set<String>.from(state.selectedTodoIds);
    if (!next.add(todoId)) {
      next.remove(todoId);
    }
    state = state.copyWith(selectedTodoIds: next);
  }

  void selectAllBatchableTodos() {
    final Set<String> next = <String>{
      for (final ApprovalTodoItem t in state.todos)
        if (!t.isRiskLocked && !t.isSecureStore) t.todoId,
    };
    state = state.copyWith(selectedTodoIds: next);
  }

  void clearSelectedTodos() {
    if (state.selectedTodoIds.isEmpty) return;
    state = state.copyWith(selectedTodoIds: const <String>{});
  }

  Future<int> batchApproveSelected() async {
    final List<String> targets = <String>[
      for (final ApprovalTodoItem t in state.todos)
        if (state.selectedTodoIds.contains(t.todoId) &&
            !t.isRiskLocked &&
            !t.isSecureStore)
          t.todoId,
    ];
    int approvedCount = 0;
    for (final String id in targets) {
      if (await answerTodo(todoId: id, action: 'allow_once')) {
        approvedCount += 1;
      }
    }
    return approvedCount;
  }

  Future<void> refreshDecisions({required int projId}) async {
    final Map<String, Object?> resp = await _rpc.call(
      'task.decision.list',
      <String, Object?>{'proj_id': projId},
      linkId: BfRpcIds.taskDecisionList,
    );
    if (!mounted || !_isApprovalsRpcSuccess(resp)) return;
    final List<PendingDecisionItem> items = parsePendingDecisionsList(
      resp,
      fallbackProjId: projId,
    );
    final List<PendingDecisionItem> nextDecisions = projId > 0
        ? <PendingDecisionItem>[
            ...state.decisions.where((PendingDecisionItem d) => d.projId != projId),
            ...items,
          ]
        : items;
    state = state.copyWith(decisions: nextDecisions);
  }

  Future<bool> answerDecision({
    required String decisionId,
    required String option,
    String note = '',
    String? decisionUid,
    String? todoId,
  }) async {
    final String trimmedId = decisionId.trim();
    final int? parsedNumericId = int.tryParse(trimmedId);
    final String explicitUid = (decisionUid ?? '').trim();
    final String resolvedUid = explicitUid.isNotEmpty
        ? explicitUid
        : (parsedNumericId == null &&
                trimmedId.isNotEmpty &&
                !trimmedId.startsWith('todo_')
            ? trimmedId
            : '');
    final Map<String, Object?> params = <String, Object?>{
      if (parsedNumericId != null && parsedNumericId > 0) 'id': parsedNumericId,
      if (resolvedUid.isNotEmpty) 'decision_uid': resolvedUid,
      'opt': option,
      if (note.trim().isNotEmpty) 'note': note.trim(),
    };
    final Map<String, Object?> resp = await _rpc.call(
      'task.decision.answer',
      params,
      linkId: BfRpcIds.taskDecisionAnswer,
    );
    if (!_isApprovalsRpcSuccess(resp)) {
      if (isStaleRpcFailure(resp, kStaleDecisionErrorCodes, kStaleDecisionErrorNames)) {
        _evictDecisionById(decisionId, decisionUid: resolvedUid, todoId: todoId);
      }
      return false;
    }
    _evictDecisionById(decisionId, decisionUid: resolvedUid, todoId: todoId);
    return true;
  }

  void _evictDecisionById(
    String decisionId, {
    String? decisionUid,
    String? todoId,
  }) {
    if (!mounted) return;
    final Set<String> matchIds = <String>{
      decisionId.trim(),
      (decisionUid ?? '').trim(),
      (todoId ?? '').trim(),
    }..remove('');
    final Set<String> nextSel = Set<String>.from(state.selectedTodoIds)
      ..removeAll(matchIds);
    state = state.copyWith(
      decisions: state.decisions
          .where((PendingDecisionItem d) => !matchIds.contains(d.id.trim()))
          .toList(),
      todos: state.todos
          .where((ApprovalTodoItem t) {
            final String tId = t.todoId.trim();
            final String pDecId =
                (t.payload['decision_id'] ?? '').toString().trim();
            final String pDecUid =
                (t.payload['decision_uid'] ?? '').toString().trim();
            return !matchIds.contains(tId) &&
                !matchIds.contains(pDecId) &&
                !matchIds.contains(pDecUid);
          })
          .toList(),
      selectedTodoIds: nextSel,
    );
  }

  Future<bool> submitVaultSecret({
    required String label,
    required String scope,
    required Uint8List secretBytes,
    String? resolveTodoId,
  }) async {
    try {
      final Map<String, Object?> params = <String, Object?>{
        'secret': utf8.decode(secretBytes),
        'note': label,
        'scope': scope,
        if (resolveTodoId != null) 'todo_id': resolveTodoId,
      };
      final Map<String, Object?> resp = await _rpc.callSensitive(
        resolveTodoId != null
            ? BfRpcIds.secVaultSubmit
            : BfRpcIds.secVaultUpsert,
        resolveTodoId != null ? 'sec.vault.submit' : 'sec.vault.upsert',
        params,
      );
      if (!_isApprovalsRpcSuccess(resp)) return false;

      final String refId =
          (resp['ref_id'] ?? resp['vault_id'] ?? resp['id'])?.toString().trim() ?? '';
      if (refId.isEmpty) return false;
      final VaultMetadataItem item = VaultMetadataItem(
        id: refId,
        label: label,
        scope: scope,
        updatedAtLabel: '刚刚',
      );
      final List<ApprovalTodoItem> nextTodos = resolveTodoId == null
          ? state.todos
          : state.todos
              .where((ApprovalTodoItem t) => t.todoId != resolveTodoId)
              .toList();
      if (mounted) {
        state = state.copyWith(
          vaultItems: <VaultMetadataItem>[item, ...state.vaultItems],
          todos: nextTodos,
        );
      }
      return true;
    } finally {
      zeroizeBytes(secretBytes);
    }
  }

  Future<bool> deleteVaultMetadata(String id) async {
    final Map<String, Object?> resp = await _rpc.call(
      'sec.vault.delete',
      <String, Object?>{'ref_id': id},
      linkId: BfRpcIds.secVaultDelete,
    );
    if (!_isApprovalsRpcSuccess(resp)) return false;
    if (mounted) {
      state = state.copyWith(
        vaultItems:
            state.vaultItems.where((VaultMetadataItem v) => v.id != id).toList(),
      );
    }
    return true;
  }
}
