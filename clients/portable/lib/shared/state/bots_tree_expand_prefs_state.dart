import 'dart:async';
import 'dart:convert';

import 'package:flutter/services.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../../plat/secure_storage_channel.dart';
import '../diag/client_diag_ring.dart';

/// Persisted expand/collapse snapshot for Mobile Bots tree (`BF-708`),
/// mirroring Desktop `SidebarTreeExpandSnapshot` (`v: 1`) under whitelisted
/// `SecureStorageChannel` key `bf.prefs.bots_tree_expand`.
class BotsTreeExpandState {
  const BotsTreeExpandState({
    this.projExpanded = const <int, bool>{},
    this.foremanExpanded = const <int, bool>{},
    this.groupExpanded = const <int, bool>{},
  });

  const BotsTreeExpandState.empty() : this();

  static const int maxEntriesPerMap = 256;

  final Map<int, bool> projExpanded;
  final Map<int, bool> foremanExpanded;
  final Map<int, bool> groupExpanded;

  bool isProjectExpanded(int projId) => projExpanded[projId] ?? true;

  bool isForemanExpanded(int botId) => foremanExpanded[botId] ?? true;

  bool isGroupExpanded(int groupId) => groupExpanded[groupId] ?? true;

  BotsTreeExpandState copyWith({
    Map<int, bool>? projExpanded,
    Map<int, bool>? foremanExpanded,
    Map<int, bool>? groupExpanded,
  }) =>
      BotsTreeExpandState(
        projExpanded: projExpanded ?? this.projExpanded,
        foremanExpanded: foremanExpanded ?? this.foremanExpanded,
        groupExpanded: groupExpanded ?? this.groupExpanded,
      );

  Map<String, Object?> toJson() => <String, Object?>{
        'v': 1,
        'proj': <String, bool>{
          for (final MapEntry<int, bool> e in projExpanded.entries)
            '${e.key}': e.value,
        },
        'foreman': <String, bool>{
          for (final MapEntry<int, bool> e in foremanExpanded.entries)
            '${e.key}': e.value,
        },
        'group': <String, bool>{
          for (final MapEntry<int, bool> e in groupExpanded.entries)
            '${e.key}': e.value,
        },
      };

  static Map<int, bool> _parseMap(Object? raw) {
    if (raw is! Map<Object?, Object?>) {
      return const <int, bool>{};
    }
    final Map<int, bool> out = <int, bool>{};
    for (final MapEntry<Object?, Object?> e in raw.entries) {
      if (out.length >= maxEntriesPerMap) {
        break;
      }
      final int? id = int.tryParse((e.key ?? '').toString().trim());
      if (id == null || id <= 0 || e.value is! bool) {
        continue;
      }
      out[id] = e.value! as bool;
    }
    return Map<int, bool>.unmodifiable(out);
  }

  static BotsTreeExpandState? tryDecode(String? raw) {
    if (raw == null || raw.trim().isEmpty) {
      return null;
    }
    try {
      final Object? decoded = jsonDecode(raw);
      if (decoded is! Map<Object?, Object?>) {
        return null;
      }
      return BotsTreeExpandState(
        projExpanded: _parseMap(decoded['proj']),
        foremanExpanded: _parseMap(decoded['foreman']),
        groupExpanded: _parseMap(decoded['group']),
      );
    } on Object {
      return null;
    }
  }
}

/// Persisted Mobile Bots-tree expand/collapse notifier (`BF-708`).
class BotsTreeExpandNotifier extends StateNotifier<BotsTreeExpandState> {
  BotsTreeExpandNotifier({
    required SecureStorageChannel storage,
    BotsTreeExpandState? preloadedState,
    bool autoLoad = true,
  })  : _storage = storage,
        super(preloadedState ?? const BotsTreeExpandState.empty()) {
    if (preloadedState == null && autoLoad) {
      unawaited(loadFromStorage());
    }
  }

  static const String storageKey = 'bf.prefs.bots_tree_expand';
  static const Duration coldStartLoadTimeout = Duration(seconds: 2);

  final SecureStorageChannel _storage;
  int _mutationGen = 0;

  bool isProjectExpanded(int projId) => state.isProjectExpanded(projId);
  bool isForemanExpanded(int botId) => state.isForemanExpanded(botId);
  bool isGroupExpanded(int groupId) => state.isGroupExpanded(groupId);

  Future<bool> toggleProject(int projId) =>
      setProjectExpanded(projId, !state.isProjectExpanded(projId));

  Future<bool> toggleForeman(int botId) =>
      setForemanExpanded(botId, !state.isForemanExpanded(botId));

  Future<bool> toggleGroup(int groupId) =>
      setGroupExpanded(groupId, !state.isGroupExpanded(groupId));

  Future<bool> setProjectExpanded(int projId, bool expanded) =>
      _updateEntry(kind: 'proj', id: projId, expanded: expanded);

  Future<bool> setForemanExpanded(int botId, bool expanded) =>
      _updateEntry(kind: 'foreman', id: botId, expanded: expanded);

  Future<bool> setGroupExpanded(int groupId, bool expanded) =>
      _updateEntry(kind: 'group', id: groupId, expanded: expanded);

  static Map<int, bool> _boundedPut(Map<int, bool> src, int id, bool value) {
    final Map<int, bool> next = Map<int, bool>.of(src);
    next.remove(id);
    next[id] = value;
    while (next.length > BotsTreeExpandState.maxEntriesPerMap) {
      next.remove(next.keys.first);
    }
    return Map<int, bool>.unmodifiable(next);
  }

  Future<bool> _updateEntry({
    required String kind,
    required int id,
    required bool expanded,
  }) async {
    if (id <= 0) {
      return false;
    }
    _mutationGen += 1;
    state = switch (kind) {
      'proj' => state.copyWith(
          projExpanded: _boundedPut(state.projExpanded, id, expanded),
        ),
      'foreman' => state.copyWith(
          foremanExpanded: _boundedPut(state.foremanExpanded, id, expanded),
        ),
      _ => state.copyWith(
          groupExpanded: _boundedPut(state.groupExpanded, id, expanded),
        ),
    };
    return _persist(state);
  }

  static Future<BotsTreeExpandState?> loadSavedState(
    SecureStorageChannel storage, {
    Duration? timeout,
  }) async {
    Future<BotsTreeExpandState?> readOp() async {
      final Uint8List? raw = await storage.get(storageKey);
      if (raw == null || raw.isEmpty) {
        return null;
      }
      try {
        return BotsTreeExpandState.tryDecode(
          utf8.decode(raw, allowMalformed: true),
        );
      } on Object {
        return null;
      } finally {
        zeroizeBytes(raw);
      }
    }

    try {
      final Future<BotsTreeExpandState?> op = readOp();
      if (timeout != null) {
        return await op.timeout(timeout, onTimeout: () => null);
      }
      return await op;
    } on Object catch (e) {
      clientDiagRing.record(
        DiagMod.cliIpc,
        4,
        'BOTS_TREE_LOAD_ERR',
        fields: <String, Object?>{
          'err_name': e is PlatformException ? e.code : e.runtimeType.toString(),
        },
        coalesceKey: 'bots_tree_load_err',
        windowMs: 10000,
      );
      return null;
    }
  }

  Future<BotsTreeExpandState?> loadFromStorage({Duration? timeout}) async {
    final int gen = _mutationGen;
    final BotsTreeExpandState? loaded =
        await loadSavedState(_storage, timeout: timeout);
    if (!mounted || _mutationGen != gen) {
      return loaded;
    }
    if (loaded != null) {
      state = loaded;
    }
    return loaded;
  }

  Future<bool> _persist(BotsTreeExpandState snap) async {
    final Uint8List raw = Uint8List.fromList(utf8.encode(jsonEncode(snap.toJson())));
    try {
      for (int attempt = 0; attempt < 2; attempt += 1) {
        try {
          await _storage.put(storageKey, Uint8List.fromList(raw));
          return true;
        } on MissingPluginException {
          return false;
        } on PlatformException catch (e) {
          clientDiagRing.record(
            DiagMod.cliIpc,
            4,
            'BOTS_TREE_SAVE_ERR',
            fields: <String, Object?>{
              'err_name': e.code,
              'attempt': attempt + 1,
            },
            coalesceKey: 'bots_tree_save_pe_${e.code}',
            windowMs: 10000,
          );
          if (attempt == 1) {
            return false;
          }
          await Future<void>.delayed(const Duration(milliseconds: 120));
        } on Object {
          return false;
        }
      }
      return false;
    } finally {
      zeroizeBytes(raw);
    }
  }
}
