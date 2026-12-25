import 'dart:async';
import 'dart:convert';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../../plat/secure_storage_channel.dart';
import '../diag/client_diag_ring.dart';

/// Persisted mobile UI theme preference (`light` / `dark` / `system`) backed by
/// the unified native [SecureStorageChannel] (`botflow.native/secure_storage`)
/// under whitelisted key `bf.prefs.theme` (`DEFECT-V3-THEME-PERSIST-1`).
///
/// Works identically across Android (`BfSecureStorageBridge`), iOS (Keychain),
/// and HarmonyOS (HUKS) with zero extra pubspec plugins and zero business-state
/// caching (`BF-ARCH-08`).
class ThemeModeNotifier extends StateNotifier<ThemeMode> {
  ThemeModeNotifier({
    required SecureStorageChannel storage,
    ThemeMode? preloadedMode,
    bool autoLoad = true,
  })  : _storage = storage,
        super(preloadedMode ?? ThemeMode.system) {
    if (preloadedMode == null && autoLoad) {
      unawaited(loadFromStorage());
    }
  }

  /// Whitelisted pure-UI preference key (`BF-ARCH-08` `bf.prefs.*` prefix).
  static const String storageKey = 'bf.prefs.theme';

  /// Bounded cold-start read timeout used in `main()` before `runApp`.
  static const Duration coldStartLoadTimeout = Duration(seconds: 2);

  final SecureStorageChannel _storage;
  int _mutationGen = 0;

  /// Encodes a [ThemeMode] to its stable persisted wire token.
  static String encodeThemeMode(ThemeMode mode) => switch (mode) {
        ThemeMode.light => 'light',
        ThemeMode.dark => 'dark',
        ThemeMode.system => 'system',
      };

  /// Decodes a persisted wire token into a [ThemeMode], returning `null` if unknown.
  static ThemeMode? decodeThemeMode(String? raw) {
    if (raw == null) {
      return null;
    }
    return switch (raw.trim().toLowerCase()) {
      'light' => ThemeMode.light,
      'dark' => ThemeMode.dark,
      'system' => ThemeMode.system,
      _ => null,
    };
  }

  /// Reads the persisted [ThemeMode] directly from [storage] (used in `main()`
  /// before `runApp` so Dark Solid theme is active from Frame 1 after cold start).
  static Future<ThemeMode?> loadSavedThemeMode(
    SecureStorageChannel storage, {
    Duration? timeout,
  }) async {
    Future<ThemeMode?> readOp() async {
      final Uint8List? raw = await storage.get(storageKey);
      if (raw == null || raw.isEmpty) {
        return null;
      }
      try {
        return decodeThemeMode(utf8.decode(raw, allowMalformed: true));
      } on Object {
        return null;
      } finally {
        zeroizeBytes(raw);
      }
    }

    try {
      final Future<ThemeMode?> op = readOp();
      if (timeout != null) {
        return await op.timeout(timeout, onTimeout: () => null);
      }
      return await op;
    } on Object catch (e) {
      clientDiagRing.record(
        DiagMod.cliIpc,
        4,
        'THEME_LOAD_ERR',
        fields: <String, Object?>{
          'err_name': e is PlatformException ? e.code : e.runtimeType.toString(),
          'reason': 'load_error',
        },
        coalesceKey: 'theme_load_err',
        windowMs: 10000,
      );
      return null;
    }
  }

  /// Hydrates [state] from [SecureStorageChannel] unless a newer user mutation
  /// occurred while the read was in flight.
  Future<ThemeMode?> loadFromStorage({Duration? timeout}) async {
    final int gen = _mutationGen;
    final ThemeMode? loaded = await loadSavedThemeMode(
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

  /// Updates [state] synchronously for instant UI response and persists [next]
  /// atomically to local native storage (retries once on transient KeyStore error).
  Future<bool> setThemeMode(ThemeMode next) async {
    _mutationGen += 1;
    state = next;
    final Uint8List raw = Uint8List.fromList(utf8.encode(encodeThemeMode(next)));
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
            'THEME_SAVE_ERR',
            fields: <String, Object?>{
              'err_name': e.code,
              'reason': 'platform_exception',
              'attempt': attempt + 1,
            },
            coalesceKey: 'theme_save_pe_${e.code}',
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
            'THEME_SAVE_ERR',
            fields: <String, Object?>{
              'err_name': e.runtimeType.toString(),
              'reason': 'save_error',
              'attempt': attempt + 1,
            },
            coalesceKey: 'theme_save_err',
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
