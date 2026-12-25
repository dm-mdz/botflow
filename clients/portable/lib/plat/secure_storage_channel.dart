import 'package:flutter/services.dart';

import '../shared/diag/client_diag_ring.dart';

/// Overwrites every byte in [buffer] with zero to prevent secret residency.
/// Safely tolerates read-only typed-data views (e.g. `_UnmodifiableUint8ArrayView`
/// decoded by Flutter's `StandardMessageCodec` on Android/iOS) instead of throwing
/// inside `finally` blocks (`BF-373`).
void zeroizeBytes(Uint8List buffer) {
  if (buffer.isEmpty) {
    return;
  }
  try {
    buffer.fillRange(0, buffer.length, 0);
  } on UnsupportedError {
    // Unmodifiable platform-codec view cannot be mutated in Dart; caller copy
    // is zeroed separately.
  }
}

/// Unified native channel wrapper for `botflow.native/secure_storage`
/// (AndroidKeyStore / iOS Keychain / HarmonyOS HUKS AES-256-GCM).
class SecureStorageChannel {
  SecureStorageChannel({MethodChannel? channel})
      : _channel = channel ?? const MethodChannel(channelName);

  static const String channelName = 'botflow.native/secure_storage';

  final MethodChannel _channel;

  Future<void> put(String key, Uint8List bytes) async {
    final Uint8List copy = Uint8List.fromList(bytes);
    try {
      await _channel.invokeMethod<void>(
        'put',
        <String, Object?>{'key': key, 'value': copy},
      );
    } finally {
      zeroizeBytes(copy);
    }
  }

  /// Reads raw secret bytes into a mutable [Uint8List] so callers (and
  /// [useSecret]) can deterministically wipe the buffer via [zeroizeBytes]
  /// even when Flutter's platform codec returns an unmodifiable view (`BF-373`).
  Future<Uint8List?> get(String key) async {
    try {
      final Uint8List? raw = await _channel.invokeMethod<Uint8List>(
        'get',
        <String, Object?>{'key': key},
      );
      if (raw == null) {
        return null;
      }
      final Uint8List mutableCopy = Uint8List.fromList(raw);
      zeroizeBytes(raw);
      return mutableCopy;
    } on PlatformException catch (e) {
      clientDiagRing.record(
        DiagMod.cliIpc,
        4,
        'SEC_STORE_GET_ERR',
        fields: <String, Object?>{
          'err_name': e.code,
          'reason': 'platform_exception',
        },
        coalesceKey: 'sec_get_${e.code}',
        windowMs: 10000,
      );
      return null;
    } on MissingPluginException {
      return null;
    }
  }

  /// Reads a secret, passes it to [consumer], and unconditionally zeroes the buffer in `finally`.
  Future<T?> useSecret<T>(
    String key,
    Future<T> Function(Uint8List secretBytes) consumer,
  ) async {
    final Uint8List? bytes = await get(key);
    if (bytes == null) {
      return null;
    }
    try {
      return await consumer(bytes);
    } finally {
      zeroizeBytes(bytes);
    }
  }

  Future<void> delete(String key) async {
    try {
      await _channel.invokeMethod<void>(
        'delete',
        <String, Object?>{'key': key},
      );
    } on PlatformException {
      // Ignore deletion errors.
    } on MissingPluginException {
      // Ignore in unit tests.
    }
  }

  Future<bool> contains(String key) async {
    try {
      final bool? res = await _channel.invokeMethod<bool>(
        'contains',
        <String, Object?>{'key': key},
      );
      return res ?? false;
    } on PlatformException {
      return false;
    } on MissingPluginException {
      return false;
    }
  }
}
