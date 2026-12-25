import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../diag/client_diag_ring.dart';
import '../theme/ui_text_sanitizer.dart';
import 'chat_models.dart';
import 'presence_models.dart';
import 'server_clock.dart';
import 'todos_tasks_state.dart';
import 'workspace_models.dart';

export 'presence_models.dart';

/// Normalizes raw `TOPIC_BOT` state / `state_name` tokens (including numeric
/// `bf_bot_state_t` codes 0..10 and canonical enum names) into [BotPresenceCode].
BotPresenceCode? tryParseBotPresenceCode(Object? raw) {
  if (raw == null) {
    return null;
  }
  final String token = raw.toString().trim().toLowerCase();
  if (token.isEmpty) {
    return null;
  }
  return switch (token) {
    '0' || 'idle' => BotPresenceCode.idle,
    '1' || 'queued' => BotPresenceCode.queued,
    '2' ||
    'starting' ||
    'connecting' ||
    'session' ||
    'configuring' =>
      BotPresenceCode.starting,
    '3' || 'streaming' || 'running' || 'busy' => BotPresenceCode.streaming,
    '4' || 'cancelling' => BotPresenceCode.cancelling,
    '5' || 'thinking' => BotPresenceCode.thinking,
    '6' || 'tool_calling' => BotPresenceCode.toolCalling,
    '7' ||
    'waiting_user' ||
    'waiting_approval' ||
    'waiting' =>
      BotPresenceCode.waitingUser,
    '8' || 'paused' => BotPresenceCode.paused,
    '9' || 'error' || 'failed' => BotPresenceCode.error,
    '10' || 'offline' => BotPresenceCode.offline,
    _ => null,
  };
}

/// Parses `state_name` first (matching Desktop `normalizePresenceState`),
/// falling back to `state` / `status`, then `idle`.
BotPresenceCode parseBotPresenceCode(
  Object? rawState, [
  Object? rawStateName,
]) {
  return tryParseBotPresenceCode(rawStateName) ??
      tryParseBotPresenceCode(rawState) ??
      BotPresenceCode.idle;
}

/// Normalizes raw `TOPIC_BOT` state / `state_name` tokens into [BotPresenceStatus].
BotPresenceStatus? tryParseBotPresenceToken(Object? raw) =>
    tryParseBotPresenceCode(raw)?.toLegacyStatus();

/// Parses `state_name` first (matching Desktop `normalizePresenceState`),
/// falling back to `state` / `status`, then `idle`.
BotPresenceStatus parseBotPresenceStatus(
  Object? rawState, [
  Object? rawStateName,
]) =>
    parseBotPresenceCode(rawState, rawStateName).toLegacyStatus();

class PresenceNotifier extends StateNotifier<PresenceState> {
  PresenceNotifier(super.initial);

  /// Applies a pushed `TOPIC_BOT` presence update.
  /// Strictly discards stale updates where `incoming.presenceSeq <= current.presenceSeq`.
  bool applyPush(BotPresenceEntry incoming) {
    final BotPresenceEntry? current = state.entries[incoming.botId];
    if (current != null && incoming.presenceSeq <= current.presenceSeq) {
      return false;
    }
    final Map<int, BotPresenceEntry> next =
        Map<int, BotPresenceEntry>.from(state.entries);
    next[incoming.botId] = incoming;
    state = PresenceState(entries: next);
    return true;
  }

  /// Resets monotonic `presenceSeq` watermarks on WS reconnect / core restart so
  /// restarted server pushes (seq=1..) are never silently discarded.
  void resetSeqs() {
    if (state.entries.isEmpty) {
      return;
    }
    final Map<int, BotPresenceEntry> next = <int, BotPresenceEntry>{};
    state.entries.forEach((int botId, BotPresenceEntry e) {
      next[botId] = BotPresenceEntry(
        botId: e.botId,
        status: e.status,
        presenceSeq: 0,
        execDeviceId: e.execDeviceId,
        bootEpoch: 0,
        presenceCode: e.presenceCode,
        activeTurnId: e.activeTurnId,
        activeTurnUid: e.activeTurnUid,
        activeConvId: e.activeConvId,
        canStop: e.canStop,
        leaseExpireMs: e.leaseExpireMs,
        waitKind: e.waitKind,
        errorSummary: e.errorSummary,
      );
    });
    state = PresenceState(entries: next);
    diagRecordPresenceWatermarkReset(count: next.length);
  }

  /// Idempotently synchronizes bot presence from high-frequency `TOPIC_TURN_STREAM`
  /// events without per-token Riverpod churn or synthetic `presenceSeq` inflation.
  bool syncFromTurnStream({required int botId, required BotPresenceCode code, int? convId, int? turnId}) {
    if (botId <= 0) return false;
    final BotPresenceEntry? current = state.entries[botId];
    final int? nextConvId = code.isBusy && convId != null && convId > 0 ? convId : current?.activeConvId;
    final String? nextTurnId =
        code.isBusy ? ((turnId != null && turnId > 0) ? turnId.toString() : current?.activeTurnId) : null;
    if (current != null) {
      final BotPresenceCode curCode = current.effectivePresenceCode;
      final bool sameTurn =
          nextTurnId == null || current.activeTurnId == null || current.activeTurnId == nextTurnId;
      final bool isLow = code == BotPresenceCode.starting || code == BotPresenceCode.thinking;
      if (isLow &&
          (curCode == BotPresenceCode.waitingUser ||
              (sameTurn && (curCode == BotPresenceCode.streaming || curCode == BotPresenceCode.toolCalling)))) {
        return false;
      }
      if (curCode == code &&
          current.activeConvId == nextConvId &&
          current.activeTurnId == nextTurnId &&
          current.canStop == code.isBusy) {
        return false;
      }
    }
    final Map<int, BotPresenceEntry> next = Map<int, BotPresenceEntry>.from(state.entries)
      ..[botId] = BotPresenceEntry(
        botId: botId, status: code.toLegacyStatus(), presenceSeq: current?.presenceSeq ?? 0,
        execDeviceId: current?.execDeviceId ?? '', bootEpoch: current?.bootEpoch ?? 0,
        presenceCode: code, activeTurnId: nextTurnId,
        activeTurnUid: code.isBusy ? (current?.activeTurnUid ?? '') : '',
        activeConvId: code.isBusy ? nextConvId : null, canStop: code.isBusy,
        leaseExpireMs: code.isBusy ? (current?.leaseExpireMs ?? 0) : 0,
      );
    state = PresenceState(entries: next);
    return true;
  }

  /// Clears a bot back to `idle` immediately when a terminal `TOPIC_TURN_STREAM`
  /// event (`done`/`error`/`cancelled`) arrives.
  void markBotIdle(int botId) {
    final BotPresenceEntry? current = state.entries[botId];
    if (current == null || !current.isBusy) {
      return;
    }
    final Map<int, BotPresenceEntry> next =
        Map<int, BotPresenceEntry>.from(state.entries);
    next[botId] = BotPresenceEntry(
      botId: botId,
      status: BotPresenceStatus.idle,
      presenceSeq: current.presenceSeq,
      execDeviceId: current.execDeviceId,
      activeTurnId: null,
      activeConvId: null,
      canStop: false,
      leaseExpireMs: 0,
    );
    state = PresenceState(entries: next);
  }

  /// Parses and applies a raw presence push JSON envelope from C11 core.
  bool applyPushJson(Map<String, Object?> payload) {
    final int botId = (payload['bot_id'] as num?)?.toInt() ?? 0;
    if (botId <= 0 || isNoisePresencePayload(payload)) {
      return false;
    }
    ServerClock.instance.observeHostServerClock(payload['server_now_ms'] ?? payload['serverNowMs']);
    final Object? rawStateName = payload['state_name'] ?? payload['stateName'];
    final BotPresenceCode code = parseBotPresenceCode(
      payload['state'] ?? payload['status'],
      rawStateName,
    );
    final BotPresenceStatus mapped = code.toLegacyStatus();
    final int seq = (payload['presence_seq'] as num?)?.toInt() ??
        (payload['seq'] as num?)?.toInt() ??
        ((state.entries[botId]?.presenceSeq ?? 0) + 1);
    final int bootEpoch =
        (payload['boot_epoch'] as num?)?.toInt() ??
            (payload['bootEpoch'] as num?)?.toInt() ??
            0;
    final String rawExecDev = (payload['exec_device_id'] ?? '').toString().trim();
    final String execDev = rawExecDev.isNotEmpty
        ? rawExecDev
        : (code.isBusy ? (state.entries[botId]?.execDeviceId ?? '') : '');
    final Object? rawTurn = payload['active_turn_id'] ?? payload['turn_id'];
    final String activeTurnUid =
        (payload['active_turn_uid'] ?? payload['turn_uid'] ?? '')
            .toString()
            .trim();
    final int? activeConv = (payload['active_conv_id'] as num?)?.toInt() ??
        (payload['activeConvId'] as num?)?.toInt() ??
        (payload['conv_id'] as num?)?.toInt();
    String waitKind =
        (payload['wait_kind'] ?? payload['waitKind'] ?? '').toString().trim();
    if (waitKind.isEmpty &&
        rawStateName?.toString().trim().toLowerCase() == 'waiting_approval') {
      waitKind = 'approval';
    }
    final String errorSummary =
        (payload['error_summary'] ?? payload['errorSummary'] ?? '')
            .toString()
            .trim();
    return applyPush(
      BotPresenceEntry(
        botId: botId,
        status: mapped,
        presenceSeq: seq,
        execDeviceId: execDev,
        bootEpoch: bootEpoch,
        presenceCode: code,
        activeTurnId: !code.isBusy || rawTurn == null || rawTurn == 0
            ? null
            : rawTurn.toString(),
        activeTurnUid: code.isBusy ? activeTurnUid : '',
        activeConvId: code.isBusy && activeConv != null && activeConv > 0
            ? activeConv
            : null,
        canStop: code.isBusy,
        leaseExpireMs: code.isBusy
            ? ((payload['lease_expire_ms'] as num?)?.toInt() ?? 0)
            : 0,
        waitKind: code == BotPresenceCode.waitingUser ? waitKind : '',
        errorSummary: code == BotPresenceCode.error ? errorSummary : '',
      ),
    );
  }

  /// Replaces snapshot atomically when reconciling after reconnect.
  void applySnapshot(List<BotPresenceEntry> snapshot) {
    final Map<int, BotPresenceEntry> next =
        Map<int, BotPresenceEntry>.from(state.entries);
    for (final BotPresenceEntry entry in snapshot) {
      final BotPresenceEntry? existing = next[entry.botId];
      if (existing == null || entry.presenceSeq >= existing.presenceSeq) {
        next[entry.botId] = entry;
      }
    }
    state = PresenceState(entries: next);
  }
}

// ---------------------------------------------------------------------------
// BF-496: Single-source-of-truth Bot display status resolver (Desktop parity)
// ---------------------------------------------------------------------------

/// Resolves active streaming/thinking state directly from [streamsByConv] (`BF-496`).
ActiveStreamBotStatus? resolveBotActiveStreamState(
  int botId,
  Map<int, TurnStreamSnapshot> streamsByConv,
) {
  if (botId <= 0 || streamsByConv.isEmpty) {
    return null;
  }
  bool sawThinking = false;
  for (final TurnStreamSnapshot st in streamsByConv.values) {
    if (!st.active || st.botId != botId) {
      continue;
    }
    if (st.phase == 'streaming' || st.content.isNotEmpty) {
      return ActiveStreamBotStatus.busy;
    }
    sawThinking = true;
  }
  return sawThinking ? ActiveStreamBotStatus.thinking : null;
}

/// Resolves 1:1 Desktop waiting title from `wait_kind` (`bot-status.ts:15-33`).
String resolveWaitingStatusTitle(
  String waitKind, {
  bool legacyWaitingApproval = false,
}) {
  final String key = waitKind.trim().toLowerCase();
  if (key.isEmpty && legacyWaitingApproval) {
    return '待审批';
  }
  return switch (key) {
    'approval' => '待审批',
    'decision' => '待拍板',
    'question' || 'elicitation' || 'ask_question' => '待回答',
    'credential' || 'secure_input' || 'secure_store' => '待录凭据',
    'takeover' => '待接管',
    _ => '待确认',
  };
}

/// Pure base resolver mapping 11-state presence + waitKind + errorSummary +
/// paused + CLI diagnostics 1:1 with Desktop `bot-status.ts:46-95` (`BF-642`).
BotStatusDisplay resolveBotStatusFromParts({
  BotPresenceStatus? presenceStatus,
  BotPresenceCode? presenceCode,
  String waitKind = '',
  String errorSummary = '',
  bool paused = false,
  VendorHarnessDiag? diag,
  bool hasProbedCatalog = false,
  bool enforceCliDiag = false,
}) {
  final BotPresenceCode? code = presenceCode ??
      (presenceStatus != null
          ? BotPresenceCode.fromLegacyStatus(presenceStatus)
          : null);
  if (paused || code == BotPresenceCode.paused) {
    return const BotStatusDisplay(status: BotDisplayStatus.paused, title: '已暂停');
  }
  if (code == BotPresenceCode.error) {
    final String summary = sanitizeUiTextEmoji(errorSummary);
    return BotStatusDisplay(
      status: BotDisplayStatus.error,
      title: summary.isNotEmpty ? '异常：$summary' : '异常',
    );
  }
  if (code == BotPresenceCode.offline) {
    return const BotStatusDisplay(status: BotDisplayStatus.offline, title: '离线');
  }
  if (code == BotPresenceCode.waitingUser) {
    return BotStatusDisplay(
      status: BotDisplayStatus.waiting,
      title: resolveWaitingStatusTitle(
        waitKind,
        legacyWaitingApproval:
            presenceCode == null &&
            presenceStatus == BotPresenceStatus.waitingApproval,
      ),
    );
  }
  if (code == BotPresenceCode.queued) {
    return const BotStatusDisplay(status: BotDisplayStatus.thinking, title: '已排队');
  }
  if (code == BotPresenceCode.starting) {
    return const BotStatusDisplay(status: BotDisplayStatus.thinking, title: '启动中');
  }
  if (code == BotPresenceCode.thinking) {
    return const BotStatusDisplay(status: BotDisplayStatus.thinking, title: '思考中');
  }
  if (code == BotPresenceCode.toolCalling) {
    return const BotStatusDisplay(status: BotDisplayStatus.busy, title: '调用工具中');
  }
  if (code == BotPresenceCode.cancelling) {
    return const BotStatusDisplay(status: BotDisplayStatus.busy, title: '取消中');
  }
  if (code == BotPresenceCode.streaming) {
    return const BotStatusDisplay(status: BotDisplayStatus.busy, title: '忙碌');
  }
  if (diag != null) {
    if (diag.ready) {
      return const BotStatusDisplay(status: BotDisplayStatus.idle, title: '就绪在线');
    }
    if (diag.status == 'unauthenticated' || diag.unauthenticated) {
      return const BotStatusDisplay(
        status: BotDisplayStatus.unauthenticated,
        title: '未登录（请在设置中完成认证）',
      );
    }
    return const BotStatusDisplay(status: BotDisplayStatus.uninstalled, title: '未安装 CLI');
  }
  if (enforceCliDiag) {
    return BotStatusDisplay(
      status: BotDisplayStatus.probing,
      title: hasProbedCatalog ? '未安装 CLI' : '正在检测 CLI 状态…',
    );
  }
  return const BotStatusDisplay(status: BotDisplayStatus.idle, title: '就绪在线');
}

/// Scoped single-bot task pause helper for domain-isolated `.select(...)` (`BF-717` + `BF-704`):
/// Historical `REVIEW`/`BLOCKED` tasks NEVER override an `IDLE` Bot to `waiting` (`待确认`).
({bool paused, bool waiting}) resolveBotTaskPauseWait(
  int botId,
  String botName,
  List<PortableTaskItem> tasks,
) {
  bool paused = false;
  for (final PortableTaskItem tk in tasks) {
    final bool owned =
        tk.botId == botId || (tk.botId == 0 && tk.assigneeBot == botName);
    if (!owned) continue;
    if (tk.paused) paused = true;
  }
  return (paused: paused, waiting: false);
}

/// Scoped single-bot helper for Riverpod `.select(...)` isolation (`W3-A` Jank J1).
({bool paused, bool waiting}) resolveBotTodoPauseWait(
  int botId,
  String botName,
  TodosTasksState? todosTasks,
) {
  if (todosTasks == null) {
    return (paused: false, waiting: false);
  }
  final ({bool paused, bool waiting}) taskFlags =
      resolveBotTaskPauseWait(botId, botName, todosTasks.tasks);
  bool waiting = taskFlags.waiting;
  if (!waiting) {
    for (final ApprovalTodoItem td in todosTasks.todos) {
      if (td.botName == botName) {
        waiting = true;
        break;
      }
    }
  }
  return (paused: taskFlags.paused, waiting: waiting);
}

/// Pure combiner over already-selected per-bot slices (0 wholesale provider reads).
BotStatusDisplay resolveBotStatusDisplayFromScoped({
  required bool botPaused,
  required BotPresenceEntry? presenceEntry,
  required ActiveStreamBotStatus? streamState,
  required bool pausedByTask,
  required bool hasWaitingTodoOrTask,
  VendorHarnessDiag? diag,
  bool hasAnyHarnessDiag = false,
  bool hasProbedCatalog = false,
}) {
  final BotStatusDisplay base = resolveBotStatusFromParts(
    presenceStatus: presenceEntry?.status,
    presenceCode: presenceEntry?.presenceCode,
    waitKind: presenceEntry?.waitKind ?? '',
    errorSummary: presenceEntry?.errorSummary ?? '',
    paused: botPaused || pausedByTask,
    diag: diag,
    hasProbedCatalog: hasProbedCatalog,
    enforceCliDiag: hasAnyHarnessDiag,
  );
  if (base.status == BotDisplayStatus.paused ||
      base.status == BotDisplayStatus.error ||
      base.status == BotDisplayStatus.offline ||
      base.status == BotDisplayStatus.waiting) {
    return base;
  }

  if (streamState == ActiveStreamBotStatus.busy) {
    return base.status == BotDisplayStatus.busy
        ? base
        : const BotStatusDisplay(status: BotDisplayStatus.busy, title: '忙碌');
  }
  // BF-496 fix: preserve `busy` and NEVER downgrade it to `thinking`.
  if (streamState == ActiveStreamBotStatus.thinking &&
      base.status != BotDisplayStatus.busy) {
    return base.status == BotDisplayStatus.thinking
        ? base
        : const BotStatusDisplay(status: BotDisplayStatus.thinking, title: '思考中');
  }
  if (base.status == BotDisplayStatus.busy ||
      base.status == BotDisplayStatus.thinking) {
    return base;
  }
  if (hasWaitingTodoOrTask) {
    return const BotStatusDisplay(status: BotDisplayStatus.waiting, title: '待确认');
  }
  return base;
}

/// Single authority fusing `PresenceState` + `ChatState.streamsByConv` + `BotItem.paused` +
/// `TodosTasksState` (blocked/pending tasks & approval todos) + `VendorHarnessDiag` (`BF-496`/`BF-642`).
BotStatusDisplay resolveBotStatusDisplay({
  required BotItem bot,
  required PresenceState presence,
  required ChatState chat,
  TodosTasksState? todosTasks,
  Map<String, VendorHarnessDiag> harnessDiagByVendor =
      const <String, VendorHarnessDiag>{},
  bool hasProbedCatalog = false,
}) {
  final ({bool paused, bool waiting}) todoFlags =
      resolveBotTodoPauseWait(bot.id, bot.name, todosTasks);
  return resolveBotStatusDisplayFromScoped(
    botPaused: bot.paused,
    presenceEntry: presence.forBot(bot.id),
    streamState: resolveBotActiveStreamState(bot.id, chat.streamsByConv),
    pausedByTask: todoFlags.paused,
    hasWaitingTodoOrTask: todoFlags.waiting,
    diag: harnessDiagByVendor[bot.vendorId.trim().toLowerCase()],
    hasAnyHarnessDiag: harnessDiagByVendor.isNotEmpty,
    hasProbedCatalog: hasProbedCatalog,
  );
}

/// Convenience boolean check matching Desktop `isBotBusy`.
bool isBotBusyResolved({
  required BotItem bot,
  required PresenceState presence,
  required ChatState chat,
  TodosTasksState? todosTasks,
  Map<String, VendorHarnessDiag> harnessDiagByVendor =
      const <String, VendorHarnessDiag>{},
  bool hasProbedCatalog = false,
}) {
  return resolveBotStatusDisplay(
    bot: bot,
    presence: presence,
    chat: chat,
    todosTasks: todosTasks,
    harnessDiagByVendor: harnessDiagByVendor,
    hasProbedCatalog: hasProbedCatalog,
  ).isBusy;
}
