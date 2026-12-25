import 'dart:async';
import 'dart:convert';

import 'package:flutter/services.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../../plat/secure_storage_channel.dart';
import '../diag/client_diag_ring.dart';

/// Display mode for ordinary system notices in the chat timeline (`BF-721`).
/// Critical errors, boot-resume breaker cards, and human approvals are NEVER hidden.
enum SystemNoticeDisplayMode {
  expand,
  collapse,
  hide,
}

/// Persisted system notice display mode preference (`BF-721`) backed by
/// [SecureStorageChannel] (`botflow.native/secure_storage`) under whitelisted
/// key `bf.prefs.system_notice_mode` (`'expand'` / `'collapse'` / `'hide'`,
/// default [SystemNoticeDisplayMode.expand]).
class SystemNoticeModeNotifier extends StateNotifier<SystemNoticeDisplayMode> {
  SystemNoticeModeNotifier({
    required SecureStorageChannel storage,
    SystemNoticeDisplayMode? preloadedMode,
    bool autoLoad = true,
  })  : _storage = storage,
        super(preloadedMode ?? SystemNoticeDisplayMode.expand) {
    if (preloadedMode == null && autoLoad) {
      unawaited(loadFromStorage());
    }
  }

  /// Whitelisted pure-UI preference key (`BF-ARCH-08` `bf.prefs.*` prefix).
  static const String storageKey = 'bf.prefs.system_notice_mode';

  /// Bounded cold-start read timeout used in `main()` before `runApp`.
  static const Duration coldStartLoadTimeout = Duration(seconds: 2);

  final SecureStorageChannel _storage;
  int _mutationGen = 0;

  static String encodeMode(SystemNoticeDisplayMode mode) => switch (mode) {
        SystemNoticeDisplayMode.expand => 'expand',
        SystemNoticeDisplayMode.collapse => 'collapse',
        SystemNoticeDisplayMode.hide => 'hide',
      };

  static SystemNoticeDisplayMode? decodeMode(String? raw) {
    if (raw == null) {
      return null;
    }
    return switch (raw.trim().toLowerCase()) {
      'expand' => SystemNoticeDisplayMode.expand,
      'collapse' => SystemNoticeDisplayMode.collapse,
      'hide' => SystemNoticeDisplayMode.hide,
      _ => null,
    };
  }

  static Future<SystemNoticeDisplayMode?> loadSavedMode(
    SecureStorageChannel storage, {
    Duration? timeout,
  }) async {
    Future<SystemNoticeDisplayMode?> readOp() async {
      final Uint8List? raw = await storage.get(storageKey);
      if (raw == null || raw.isEmpty) {
        return null;
      }
      try {
        return decodeMode(utf8.decode(raw, allowMalformed: true));
      } on Object {
        return null;
      } finally {
        zeroizeBytes(raw);
      }
    }

    try {
      final Future<SystemNoticeDisplayMode?> op = readOp();
      if (timeout != null) {
        return await op.timeout(timeout, onTimeout: () => null);
      }
      return await op;
    } on Object catch (e) {
      clientDiagRing.record(
        DiagMod.cliIpc,
        4,
        'SYS_NOTICE_MODE_LOAD_ERR',
        fields: <String, Object?>{
          'err_name': e is PlatformException ? e.code : e.runtimeType.toString(),
        },
        coalesceKey: 'sys_notice_mode_load_err',
        windowMs: 10000,
      );
      return null;
    }
  }

  Future<SystemNoticeDisplayMode?> loadFromStorage({Duration? timeout}) async {
    final int gen = _mutationGen;
    final SystemNoticeDisplayMode? loaded = await loadSavedMode(
      _storage,
      timeout: timeout,
    );
    if (!mounted || _mutationGen != gen) {
      return loaded;
    }
    if (loaded != null && state != loaded) {
      state = loaded;
    }
    return loaded;
  }

  Future<bool> setMode(SystemNoticeDisplayMode next) async {
    _mutationGen += 1;
    state = next;
    final Uint8List raw = Uint8List.fromList(utf8.encode(encodeMode(next)));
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
            'SYS_NOTICE_MODE_SAVE_ERR',
            fields: <String, Object?>{
              'err_name': e.code,
              'attempt': attempt + 1,
            },
            coalesceKey: 'sys_notice_mode_save_pe_${e.code}',
            windowMs: 10000,
          );
          if (attempt == 1) {
            return false;
          }
          await Future<void>.delayed(const Duration(milliseconds: 120));
        } on Object catch (e) {
          clientDiagRing.record(
            DiagMod.cliIpc,
            4,
            'SYS_NOTICE_MODE_SAVE_ERR',
            fields: <String, Object?>{'err_name': e.runtimeType.toString()},
            coalesceKey: 'sys_notice_mode_save_err',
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
