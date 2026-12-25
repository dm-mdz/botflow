import 'dart:async';
import 'dart:convert';

import 'package:flutter/services.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../../plat/secure_storage_channel.dart';
import '../diag/client_diag_ring.dart';

/// Persisted iOS-only OS noise-suppression preference (`BF-718` / `BF-728`) backed
/// by [SecureStorageChannel] (`botflow.native/secure_storage`) under whitelisted
/// key `bf.prefs.voice_os_ns` (`'1'` / `'0'`, default `true` -> VPIO OS-NS ON,
/// aligned with iPad; explicit `'0'` selects raw RemoteIO + 64-phase Sinc).
class VoiceOsNsNotifier extends StateNotifier<bool> {
  VoiceOsNsNotifier({
    required SecureStorageChannel storage,
    bool? preloadedEnabled,
    bool autoLoad = true,
  })  : _storage = storage,
        _hasResolvedInitial = preloadedEnabled != null || !autoLoad,
        super(preloadedEnabled ?? defaultEnabled) {
    if (preloadedEnabled == null && autoLoad) {
      final Future<bool?> loadFuture = loadFromStorage();
      _initialLoadFuture = loadFuture;
      unawaited(loadFuture);
    }
  }

  /// Whitelisted pure local-device preference key (`BF-ARCH-08` `bf.prefs.*`).
  static const String storageKey = 'bf.prefs.voice_os_ns';

  /// Default enabled on iOS (`BF-728`), matching iPad VPIO OS-NS.
  static const bool defaultEnabled = true;

  final SecureStorageChannel _storage;
  int _mutationGen = 0;
  Future<bool?>? _initialLoadFuture;
  bool _hasResolvedInitial;

  static String encode(bool enabled) => enabled ? '1' : '0';

  static bool? decode(String? raw) {
    if (raw == null) {
      return null;
    }
    return switch (raw.trim().toLowerCase()) {
      '1' || 'true' => true,
      '0' || 'false' => false,
      _ => null,
    };
  }

  static Future<bool?> loadSaved(
    SecureStorageChannel storage, {
    Duration? timeout,
  }) async {
    Future<bool?> readOp() async {
      final Uint8List? raw = await storage.get(storageKey);
      if (raw == null || raw.isEmpty) {
        return null;
      }
      try {
        return decode(utf8.decode(raw, allowMalformed: true));
      } on Object {
        return null;
      } finally {
        zeroizeBytes(raw);
      }
    }

    try {
      final Future<bool?> op = readOp();
      if (timeout != null) {
        return await op.timeout(timeout, onTimeout: () => null);
      }
      return await op;
    } on Object catch (e) {
      clientDiagRing.record(
        DiagMod.cliAsr,
        4,
        'VOICE_OS_NS_LOAD_ERR',
        fields: <String, Object?>{
          'err_name': e is PlatformException ? e.code : e.runtimeType.toString(),
        },
        coalesceKey: 'voice_os_ns_load_err',
        windowMs: 10000,
      );
      return null;
    }
  }

  Future<bool?> loadFromStorage({Duration? timeout}) async {
    final int gen = _mutationGen;
    try {
      final bool? loaded = await loadSaved(_storage, timeout: timeout);
      if (!mounted || _mutationGen != gen) {
        return loaded;
      }
      if (loaded != null && state != loaded) {
        state = loaded;
      }
      return loaded;
    } finally {
      _hasResolvedInitial = true;
    }
  }

  /// Awaits initial storage hydration once on cold launch (bounded by
  /// [timeout]) so the first iOS recording tap honors any saved `'0'`/`'1'`
  /// override (defaulting to [defaultEnabled] when unset). Returns immediately
  /// (0ms fast path) once initial load has resolved or the user has toggled.
  Future<bool> ensureLoaded({
    Duration timeout = const Duration(milliseconds: 500),
  }) async {
    if (!mounted) {
      return defaultEnabled;
    }
    if (_hasResolvedInitial || _mutationGen > 0) {
      return state;
    }
    final Future<bool?> pending =
        _initialLoadFuture ??= loadFromStorage(timeout: timeout);
    await pending.timeout(timeout, onTimeout: () => null);
    if (!mounted) {
      return defaultEnabled;
    }
    return state;
  }

  Future<bool> setEnabled(bool next) async {
    _mutationGen += 1;
    _hasResolvedInitial = true;
    state = next;
    final Uint8List raw = Uint8List.fromList(utf8.encode(encode(next)));
    try {
      for (int attempt = 0; attempt < 2; attempt += 1) {
        try {
          await _storage.put(storageKey, Uint8List.fromList(raw));
          return true;
        } on MissingPluginException {
          return false;
        } on PlatformException catch (e) {
          clientDiagRing.record(
            DiagMod.cliAsr,
            4,
            'VOICE_OS_NS_SAVE_ERR',
            fields: <String, Object?>{
              'err_name': e.code,
              'attempt': attempt + 1,
            },
            coalesceKey: 'voice_os_ns_save_pe_${e.code}',
            windowMs: 10000,
          );
          if (attempt == 1) {
            return false;
          }
          await Future<void>.delayed(const Duration(milliseconds: 120));
        } on Object catch (e) {
          clientDiagRing.record(
            DiagMod.cliAsr,
            4,
            'VOICE_OS_NS_SAVE_ERR',
            fields: <String, Object?>{'err_name': e.runtimeType.toString()},
            coalesceKey: 'voice_os_ns_save_err',
            windowMs: 10000,
          );
          return false;
        }
      }
      return false;
    } finally {
      zeroizeBytes(raw);
    }
  }
}
