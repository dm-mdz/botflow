import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../proto/gen/rpc.gen.dart';
import '../proto/primary_connector.dart';
import 'todos_tasks_models.dart';
import 'todos_tasks_state_model.dart';

bool _isBotPlanRpcSuccess(Map<String, Object?> resp) {
  if (resp['ok'] == false) return false;
  final Object? errCode = resp['error_code'];
  if (errCode is int && errCode != 0) return false;
  return resp['ok'] == true || resp.containsKey('items');
}

/// Authoritative domain state for isolated per-bot formal task plans (`BF-717`).
class BotPlanState {
  const BotPlanState({
    this.botTaskPlanByKey = const <String, BotFormalTaskPlan>{},
  });

  const BotPlanState.empty()
      : botTaskPlanByKey = const <String, BotFormalTaskPlan>{};

  static String botPlanKey(int projId, int botId) => '${projId}_$botId';

  final Map<String, BotFormalTaskPlan> botTaskPlanByKey;

  BotFormalTaskPlan? botTaskPlanFor(int projId, int botId) =>
      botTaskPlanByKey[botPlanKey(projId, botId)];

  BotPlanState copyWith({
    Map<String, BotFormalTaskPlan>? botTaskPlanByKey,
  }) {
    return BotPlanState(
      botTaskPlanByKey: botTaskPlanByKey ?? this.botTaskPlanByKey,
    );
  }
}

class BotPlanNotifier extends StateNotifier<BotPlanState> {
  BotPlanNotifier(
    super.initial, {
    required PortableRpcClient rpc,
    required int Function() readTaskMutationEpoch,
  })  : _rpc = rpc,
        _readTaskMutationEpoch = readTaskMutationEpoch;

  final PortableRpcClient _rpc;
  final int Function() _readTaskMutationEpoch;
  int _botPlanTokenSeq = 0;
  final Map<String, ({int token, int epoch, Future<BotFormalTaskPlan?> future})>
      _botPlanInFlight =
      <String, ({int token, int epoch, Future<BotFormalTaskPlan?> future})>{};
  final Map<String, int> _botPlanLatestToken = <String, int>{};
  bool _disposed = false;

  void replaceState(BotPlanState next) {
    if (!mounted) return;
    state = next;
  }

  @override
  void dispose() {
    if (_disposed) return;
    _disposed = true;
    super.dispose();
  }

  /// Single-flight fetch of a single bot's formal task plan via
  /// `task.list({ proj_id, assignee_bot_id, compact: true, done_limit: 20 })`.
  /// Monotone per-key request token + epoch guard guarantees `force: true`
  /// bypasses stale in-flight Futures and older responses never clobber newer ones.
  Future<BotFormalTaskPlan?> loadBotTaskPlan({
    required int projId,
    required int botId,
    int doneLimit = 20,
    bool force = false,
    Map<int, String> botNamesById = const <int, String>{},
  }) {
    if (projId <= 0 || botId <= 0) {
      return Future<BotFormalTaskPlan?>.value(null);
    }
    final int curEpoch = _readTaskMutationEpoch();
    final String key = BotPlanState.botPlanKey(projId, botId);
    final BotFormalTaskPlan? cached = state.botTaskPlanByKey[key];
    if (!force && cached != null && cached.mutationEpoch == curEpoch) {
      return Future<BotFormalTaskPlan?>.value(cached);
    }
    final ({int token, int epoch, Future<BotFormalTaskPlan?> future})? existing =
        _botPlanInFlight[key];
    if (!force && existing != null && existing.epoch == curEpoch) {
      return existing.future;
    }
    final int reqEpoch = curEpoch;
    final int token = ++_botPlanTokenSeq;
    _botPlanLatestToken[key] = token;
    final Future<BotFormalTaskPlan?> flight = () async {
      try {
        final Map<String, Object?> resp = await _rpc.call(
          'task.list',
          <String, Object?>{
            'proj_id': projId,
            'assignee_bot_id': botId,
            'compact': true,
            'done_limit': doneLimit,
          },
          linkId: BfRpcIds.taskList,
        );
        if (!mounted ||
            _botPlanLatestToken[key] != token ||
            !_isBotPlanRpcSuccess(resp)) {
          return mounted ? state.botTaskPlanByKey[key] : null;
        }
        final Object? rawItems = resp['items'];
        final List<PortableTaskItem> parsed = rawItems is List<Object?>
            ? parseTaskListWireItems(
                rawItems,
                projId: projId,
                botNamesById: botNamesById,
              )
            : const <PortableTaskItem>[];
        final TaskScopeSummary summary = parseTaskScopeSummary(resp, parsed);
        final BotFormalTaskPlan plan = BotFormalTaskPlan(
          projId: projId,
          botId: botId,
          items: List<PortableTaskItem>.unmodifiable(parsed),
          summary: summary,
          mutationEpoch: reqEpoch,
        );
        if (mounted && _botPlanLatestToken[key] == token) {
          state = state.copyWith(
            botTaskPlanByKey: Map<String, BotFormalTaskPlan>.unmodifiable(
              Map<String, BotFormalTaskPlan>.from(state.botTaskPlanByKey)
                ..[key] = plan,
            ),
          );
        }
        return plan;
      } finally {
        if (_botPlanInFlight[key]?.token == token) {
          _botPlanInFlight.remove(key);
        }
      }
    }();
    _botPlanInFlight[key] = (token: token, epoch: reqEpoch, future: flight);
    return flight;
  }
}
