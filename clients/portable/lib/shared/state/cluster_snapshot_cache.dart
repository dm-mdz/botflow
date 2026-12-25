import 'dart:convert';
import 'dart:typed_data';

import '../../plat/secure_storage_channel.dart';
import '../proto/gen/wire.gen.dart';
import 'cluster_state.dart';

/// Zero-plugin (`BF-692` `E2`) persistent snapshot of `can_run_bot` desktop
/// compute nodes stored in existing [SecureStorageChannel] (`botflow.native/secure_storage`)
/// under whitelisted key `bf.prefs.compute_nodes_snapshot`.
///
/// Hydrated entries always start with `online: false` until live `6401 dev.node.list`
/// confirms liveness so offline / cold-start renders never flash empty or hide
/// compute devices on network flicker.
class ClusterSnapshotCache {
  ClusterSnapshotCache({required SecureStorageChannel storage})
      : _storage = storage;

  static const String storageKey = 'bf.prefs.compute_nodes_snapshot';
  static const int maxCachedNodes = 32;

  final SecureStorageChannel _storage;

  Future<List<ClusterNode>> loadSnapshot() async {
    try {
      final Uint8List? rawBytes = await _storage.get(storageKey);
      if (rawBytes == null || rawBytes.isEmpty) {
        return const <ClusterNode>[];
      }
      final Object? decoded = jsonDecode(utf8.decode(rawBytes));
      if (decoded is! List<Object?>) {
        return const <ClusterNode>[];
      }
      final List<ClusterNode> out = <ClusterNode>[];
      for (final Object? entry in decoded) {
        if (entry is! Map<Object?, Object?>) {
          continue;
        }
        final String devId = (entry['device_id'] ?? '').toString().trim();
        if (devId.isEmpty) {
          continue;
        }
        final String rawForm =
            (entry['device_form_factor'] ?? 'desktop').toString().toLowerCase();
        final DeviceFormFactor form = switch (rawForm) {
          'phone' => DeviceFormFactor.phone,
          'tablet' => DeviceFormFactor.tablet,
          _ => DeviceFormFactor.desktop,
        };
        final Map<String, HarnessCapEntry> caps = <String, HarnessCapEntry>{};
        final Object? rawCaps = entry['harness_caps'];
        if (rawCaps is Map<Object?, Object?>) {
          rawCaps.forEach((Object? k, Object? v) {
            if (k == null) return;
            if (v is bool) {
              caps[k.toString()] = HarnessCapEntry(enabled: v);
            } else if (v is Map<Object?, Object?>) {
              caps[k.toString()] = HarnessCapEntry(
                enabled: v['enabled'] != false,
                version: (v['version'] ?? '').toString(),
              );
            }
          });
        }
        final int tier = (entry['role_tier'] as num?)?.toInt() ?? 20;
        final bool canRun = entry['can_run_bot'] is bool
            ? entry['can_run_bot']! as bool
            : (tier >= 10 && form == DeviceFormFactor.desktop);
        if (!canRun) {
          continue;
        }
        out.add(
          ClusterNode(
            deviceId: devId,
            displayName: (entry['name'] ?? devId).toString(),
            osLabel: (entry['os'] ?? 'Desktop').toString(),
            nodeTier: tier,
            formFactor: form,
            online: false, // Cold snapshot is always offline until live 6401 confirms.
            rttMs: 0,
            isPrimary: entry['is_primary'] == true,
            headless: entry['headless'] == true,
            allowDesktopTakeover: entry['allow_desktop_takeover'] != false,
            botCap: (entry['bot_cap'] ?? '').toString(),
            canRunBot: true,
            vendorReady: entry['vendor_ready'] is bool
                ? entry['vendor_ready']! as bool
                : null,
            harnessCaps: Map<String, HarnessCapEntry>.unmodifiable(caps),
          ),
        );
        if (out.length >= maxCachedNodes) {
          break;
        }
      }
      return List<ClusterNode>.unmodifiable(out);
    } on Object {
      return const <ClusterNode>[];
    }
  }

  Future<void> saveSnapshot(List<ClusterNode> nodes) async {
    final List<ClusterNode> compute =
        nodes.where((ClusterNode n) => n.canRunBot).take(maxCachedNodes).toList();
    if (compute.isEmpty) {
      return;
    }
    try {
      final List<Map<String, Object?>> serialized = <Map<String, Object?>>[
        for (final ClusterNode n in compute)
          <String, Object?>{
            'device_id': n.deviceId,
            'name': n.displayName,
            'os': n.osLabel,
            'role_tier': n.nodeTier,
            'device_form_factor': n.formFactor.wireValue,
            'is_primary': n.isPrimary,
            'headless': n.headless,
            'allow_desktop_takeover': n.allowDesktopTakeover,
            'bot_cap': n.botCap,
            'can_run_bot': true,
            if (n.vendorReady != null) 'vendor_ready': n.vendorReady,
            'harness_caps': <String, Object?>{
              for (final MapEntry<String, HarnessCapEntry> e in n.harnessCaps.entries)
                e.key: <String, Object?>{
                  'enabled': e.value.enabled,
                  if (e.value.version.isNotEmpty) 'version': e.value.version,
                },
            },
          },
      ];
      final Uint8List bytes =
          Uint8List.fromList(utf8.encode(jsonEncode(serialized)));
      await _storage.put(storageKey, bytes);
    } on Object {
      // Non-fatal: snapshot persistence must never break live cluster sync.
    }
  }

  Future<void> clearSnapshot() async {
    try {
      await _storage.delete(storageKey);
    } on Object {
      // Non-fatal cleanup.
    }
  }
}
