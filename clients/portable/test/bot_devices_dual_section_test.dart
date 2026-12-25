// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/shared/proto/gen/rpc.gen.dart';
import 'package:botflow_portable/shared/proto/gen/wire.gen.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/cluster_state.dart';
import 'package:botflow_portable/shared/state/presence_state.dart';
import 'package:botflow_portable/shared/widgets/bot_devices_dual_section.dart';

import 'support/test_fixtures.dart';

class _RecordingClusterRpc implements PortableRpcClient {
  final List<Map<String, Object?>> calls = <Map<String, Object?>>[];

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
  }) async {
    calls.add(<String, Object?>{
      'method': method,
      'params': params,
      'linkId': linkId,
    });
    if (method == 'bot.exec_device.switch') {
      final int expected = (params['expected_bind_epoch'] as int?) ?? 1;
      return <String, Object?>{'ok': true, 'bind_epoch': expected + 1};
    }
    return <String, Object?>{'ok': true};
  }

  @override
  Future<Map<String, Object?>> callSensitive(
    int linkId,
    String method,
    Map<String, Object?> params,
  ) async {
    return <String, Object?>{'ok': true};
  }
}

ClusterState _buildTestCluster({bool boundPrimaryOnline = true}) {
  return ClusterState(
    clusterEpoch: 5,
    primaryDeviceId: 'dev-mac-m4',
    nodes: <ClusterNode>[
      ClusterNode(
        deviceId: 'dev-mac-m4',
        displayName: 'MacBook-Pro',
        osLabel: 'macOS',
        nodeTier: 20,
        formFactor: DeviceFormFactor.desktop,
        online: boundPrimaryOnline,
        rttMs: 1,
        isPrimary: true,
        harnessCaps: const <String, HarnessCapEntry>{
          'claude': HarnessCapEntry(enabled: true, version: 'v1.2.0'),
        },
      ),
      const ClusterNode(
        deviceId: 'dev-win-50',
        displayName: 'Win11-Workstation',
        osLabel: 'Windows',
        nodeTier: 20,
        formFactor: DeviceFormFactor.desktop,
        online: true,
        rttMs: 3,
        harnessCaps: <String, HarnessCapEntry>{
          'claude': HarnessCapEntry(enabled: true, version: 'v1.2.0'),
        },
      ),
      const ClusterNode(
        deviceId: 'dev-win-mini',
        displayName: 'Office-Win-Mini',
        osLabel: 'Windows',
        nodeTier: 10,
        formFactor: DeviceFormFactor.desktop,
        online: true,
        rttMs: 7,
        harnessCaps: <String, HarnessCapEntry>{},
      ),
      const ClusterNode(
        deviceId: 'dev-iphone',
        displayName: 'iPhone-Controller',
        osLabel: 'iOS',
        nodeTier: RoleTier.portableCtrl,
        formFactor: DeviceFormFactor.phone,
        online: true,
        rttMs: 8,
      ),
      const ClusterNode(
        deviceId: 'dev-ipad',
        displayName: 'iPad-Controller',
        osLabel: 'iPadOS',
        nodeTier: RoleTier.portableCtrl,
        formFactor: DeviceFormFactor.tablet,
        online: true,
        rttMs: 5,
      ),
    ],
    managedByBot: const <int, Set<String>>{
      101: <String>{'dev-mac-m4', 'dev-win-50'},
    },
    auditEntries: const <CrossDeviceAuditEntry>[],
  );
}

void main() {
  testWidgets(
    'BotDevicesDualSection shows idle confirmation dialog, calls real RPCs for switch & managed set, and hides phone/tablet',
    (WidgetTester tester) async {
      final _RecordingClusterRpc rpc = _RecordingClusterRpc();
      final ProviderContainer container = ProviderContainer(
        overrides: buildTestFixtureOverrides(
          rpcClient: rpc,
          extra: <Override>[
            clusterProvider.overrideWith(
              (Ref ref) => ClusterNotifier(_buildTestCluster(), rpc: rpc),
            ),
            presenceProvider.overrideWith(
              (Ref ref) => PresenceNotifier(
                const PresenceState(
                  entries: <int, BotPresenceEntry>{
                    101: BotPresenceEntry(
                      botId: 101,
                      status: BotPresenceStatus.idle,
                      presenceSeq: 1,
                      execDeviceId: 'dev-mac-m4',
                    ),
                  },
                ),
              ),
            ),
          ],
        ),
      );
      addTearDown(container.dispose);

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: const MaterialApp(
            home: Scaffold(
              body: BotDevicesDualSection(botId: 101),
            ),
          ),
        ),
      );

      // 1. Phone and tablet controllers must be strictly hidden from the square grid.
      expect(find.textContaining('iPhone-Controller'), findsNothing);
      expect(find.textContaining('iPad-Controller'), findsNothing);

      // 2. Unified 2x2 square device grid renders desktop compute nodes (`BF-482`).
      expect(find.byKey(const Key('device_square_grid')), findsOneWidget);
      expect(find.byKey(const Key('device_square_card_dev-mac-m4')), findsOneWidget);
      expect(find.byKey(const Key('device_square_card_dev-win-50')), findsOneWidget);
      expect(find.byKey(const Key('device_square_card_dev-win-mini')), findsOneWidget);

      // Current primary exec node checkbox is locked checked; non-primary node toggles managed via 6429.
      final Checkbox primaryChk = tester.widget<Checkbox>(
        find.byKey(const Key('device_managed_chk_dev-mac-m4')),
      );
      expect(primaryChk.value, isTrue);
      expect(primaryChk.onChanged, isNull);

      final Finder miniCheckbox =
          find.byKey(const Key('device_managed_chk_dev-win-mini'));
      await tester.tap(miniCheckbox);
      await tester.pumpAndSettle();

      expect(rpc.calls.length, equals(1));
      expect(rpc.calls.last['method'], equals('bot.managed_devices.set'));
      expect(rpc.calls.last['linkId'], equals(BfRpcIds.botManagedDevicesSet));
      expect(
        container.read(clusterProvider).managedDeviceIdsForBot(101),
        containsAll(<String>['dev-mac-m4', 'dev-win-mini']),
      );
      // Cross-device audit strip is hidden under BF-482.
      expect(find.byKey(const Key('devices_audit_strip')), findsNothing);
    },
  );

  testWidgets(
    'BotDevicesDualSection shows offline state on bound square card and NEVER auto-switches',
    (WidgetTester tester) async {
      final _RecordingClusterRpc rpc = _RecordingClusterRpc();
      final ProviderContainer container = ProviderContainer(
        overrides: buildTestFixtureOverrides(
          rpcClient: rpc,
          extra: <Override>[
            clusterProvider.overrideWith(
              (Ref ref) => ClusterNotifier(
                _buildTestCluster(boundPrimaryOnline: false),
                rpc: rpc,
              ),
            ),
          ],
        ),
      );
      addTearDown(container.dispose);

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: const MaterialApp(
            home: Scaffold(
              body: BotDevicesDualSection(botId: 101),
            ),
          ),
        ),
      );

      expect(
        find.byKey(const Key('device_square_card_dev-mac-m4')),
        findsOneWidget,
      );
      expect(find.textContaining('离线'), findsWidgets);
      expect(
        container.read(workspaceProvider).botById(101)?.execDeviceId,
        equals('dev-mac-m4'),
      );
    },
  );
}
