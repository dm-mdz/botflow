import 'dart:typed_data';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/layouts/phone/phone_me_devices_tab.dart';
import 'package:botflow_portable/shared/diag/client_diag_ring.dart';
import 'package:botflow_portable/shared/proto/gen/rpc.gen.dart';
import 'package:botflow_portable/shared/proto/gen/wire.gen.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/chat_state.dart';
import 'package:botflow_portable/shared/state/cluster_state.dart';
import 'package:botflow_portable/shared/state/portable_rpc_error_format.dart';
import 'package:botflow_portable/shared/state/presence_state.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/widgets/desktop_modal_frame.dart';

class _PrimarySwitchSpyRpc implements PortableRpcClient {
  final List<({String method, Map<String, Object?> params, int? linkId})> calls =
      <({String method, Map<String, Object?> params, int? linkId})>[];
  Map<String, Object?> Function(String method, Map<String, Object?> params)?
      handler;

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
    int flags = 0,
  }) async {
    calls.add((
      method: method,
      params: Map<String, Object?>.from(params),
      linkId: linkId,
    ));
    if (handler != null) {
      return handler!(method, params);
    }
    return <String, Object?>{'ok': true};
  }

  @override
  Future<Map<String, Object?>> callSensitive(
    int linkId,
    String method,
    Map<String, Object?> params,
  ) =>
      call(method, params, linkId: linkId);
}

class _FakeBridgeTransport implements PrimaryTransport {
  _FakeBridgeTransport(this.connectionId, this.endpoint);

  @override
  final int connectionId;
  @override
  final PrimaryEndpoint endpoint;
  bool _closed = false;

  @override
  bool get isClosed => _closed;

  @override
  String get peerSpkiFingerprint => endpoint.spkiFingerprint;

  @override
  Future<void> closeGracefully() async {
    _closed = true;
  }

  @override
  Future<void> sendRegister(Map<String, Object?> payload) async {}

  @override
  Future<Map<String, Object?>> sendRpc({
    required int linkId,
    required String method,
    required Map<String, Object?> params,
    required int frameFlags,
  }) async {
    if (method == 'dev.cluster.status') {
      return <String, Object?>{
        'ok': true,
        'role': 'FOLLOWER_SYNCED',
        'cluster_epoch': 5,
        'primary_device_id': 'dev_mac_b',
        'local_device_id': 'dev_win_a',
      };
    }
    if (method == 'dev.node.list') {
      return <String, Object?>{
        'ok': true,
        'nodes': <Object?>[
          <String, Object?>{
            'device_id': 'dev_win_a',
            'name': 'desktop-win-01',
            'os': 'Windows',
            'role_tier': 20,
            'device_form_factor': 'desktop',
            'online': true,
            'rtt_ms': 4,
          },
          <String, Object?>{
            'device_id': 'dev_mac_b',
            'name': 'Mac-Mini',
            'os': 'macOS',
            'role_tier': 20,
            'device_form_factor': 'desktop',
            'online': true,
            'rtt_ms': 6,
          },
        ],
      };
    }
    return <String, Object?>{'ok': true, 'items': <Object?>[]};
  }
}

ClusterState _buildSampleCluster({bool primaryOnline = true}) {
  return ClusterState(
    clusterEpoch: 4,
    primaryDeviceId: 'dev_win_a',
    localDeviceId: 'dev_win_a',
    role: 'PRIMARY',
    nodes: <ClusterNode>[
      ClusterNode(
        deviceId: 'dev_win_a',
        displayName: 'desktop-win-01',
        osLabel: 'Windows',
        nodeTier: 20,
        formFactor: DeviceFormFactor.desktop,
        online: primaryOnline,
        rttMs: 2,
        isPrimary: true,
      ),
      const ClusterNode(
        deviceId: 'dev_mac_b',
        displayName: 'Mac-Mini',
        osLabel: 'macOS',
        nodeTier: 20,
        formFactor: DeviceFormFactor.desktop,
        online: true,
        rttMs: 8,
        isPrimary: false,
      ),
      const ClusterNode(
        deviceId: 'dev_linux_off',
        displayName: 'Linux-Off',
        osLabel: 'Linux',
        nodeTier: 20,
        formFactor: DeviceFormFactor.desktop,
        online: false,
        rttMs: 0,
        isPrimary: false,
      ),
      const ClusterNode(
        deviceId: 'dev_ipad_ctrl',
        displayName: 'iPad Air 4',
        osLabel: 'iPadOS',
        nodeTier: 1,
        formFactor: DeviceFormFactor.tablet,
        online: true,
        rttMs: 5,
        isPrimary: false,
        botCap: 'control_only',
      ),
      const ClusterNode(
        deviceId: 'dev_android_misreported',
        displayName: 'Android-Misreported',
        osLabel: 'Android',
        nodeTier: 20,
        formFactor: DeviceFormFactor.desktop,
        online: true,
        rttMs: 7,
        isPrimary: false,
      ),
    ],
    managedByBot: const <int, Set<String>>{},
    auditEntries: const <CrossDeviceAuditEntry>[],
  );
}

void main() {
  group('BF-661 Portable manual set primary device (6407/6406, Topic 13 & DFX)', () {
    test('canSetNodeAsPrimary mirrors desktop/BE eligibility and rejects mobile osLabel / control_only / offline / primary', () {
      final ClusterState cluster = _buildSampleCluster();
      expect(canSetNodeAsPrimary(cluster.nodeById('dev_mac_b')!, cluster), isTrue);
      expect(canSetNodeAsPrimary(cluster.nodeById('dev_win_a')!, cluster), isFalse);
      expect(canSetNodeAsPrimary(cluster.nodeById('dev_linux_off')!, cluster), isFalse);
      expect(canSetNodeAsPrimary(cluster.nodeById('dev_ipad_ctrl')!, cluster), isFalse);
      // P2-2: osLabel matching ios|ipados|android is rejected even if nodeTier/formFactor misreported.
      expect(
        canSetNodeAsPrimary(cluster.nodeById('dev_android_misreported')!, cluster),
        isFalse,
      );
    });

    testWidgets(
      'Tab 4 PhoneMeDevicesTab shows Set Primary ONLY for online non-primary desktop compute nodes & uses BfDesktopModalFrame (0 AlertDialog)',
      (WidgetTester tester) async {
        final _PrimarySwitchSpyRpc rpc = _PrimarySwitchSpyRpc()
          ..handler = (String method, Map<String, Object?> params) {
            if (method == 'dev.primary.handover') {
              return <String, Object?>{
                'ok': true,
                'state': 'freezing',
                'cluster_epoch': 4,
              };
            }
            return <String, Object?>{'ok': true};
          };
        final ClusterNotifier clusterNotifier =
            ClusterNotifier(_buildSampleCluster(), rpc: rpc);

        final ProviderContainer container = ProviderContainer(
          overrides: <Override>[
            primaryConnectorProvider.overrideWithValue(rpc),
            clusterProvider.overrideWith((Ref ref) => clusterNotifier),
          ],
        );
        addTearDown(container.dispose);

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              home: Scaffold(
                body: PhoneMeDevicesTab(onOpenSubpage: (_, __) {}),
              ),
            ),
          ),
        );
        await tester.pumpAndSettle();

        // Eligible online non-primary desktop node renders set-primary button.
        expect(find.byKey(const Key('phone_device_set_primary_btn_dev_mac_b')), findsOneWidget);
        // Primary, offline, portable controller, and Android osLabel nodes render 0 buttons.
        expect(find.byKey(const Key('phone_device_set_primary_btn_dev_win_a')), findsNothing);
        expect(find.byKey(const Key('phone_device_set_primary_btn_dev_linux_off')), findsNothing);
        expect(find.byKey(const Key('phone_device_set_primary_btn_dev_ipad_ctrl')), findsNothing);
        expect(
          find.byKey(const Key('phone_device_set_primary_btn_dev_android_misreported')),
          findsNothing,
        );

        // Tap Set Primary -> opens BfDesktopModalFrame (zero AlertDialog).
        await tester.tap(find.byKey(const Key('phone_device_set_primary_btn_dev_mac_b')));
        await tester.pumpAndSettle();

        expect(find.byType(BfDesktopModalFrame), findsOneWidget);
        expect(find.byType(AlertDialog), findsNothing);

        // Confirm graceful handover (6407) returning freezing -> non-optimistic primaryDeviceId.
        await tester.tap(find.byKey(const Key('primary_switch_confirm_btn')));
        await tester.pumpAndSettle();

        final handoverCall = rpc.calls.firstWhere((c) => c.method == 'dev.primary.handover');
        expect(handoverCall.linkId, equals(BfRpcIds.devPrimaryHandover));
        expect(handoverCall.params['target_device_id'], equals('dev_mac_b'));
        expect(handoverCall.params['wait_idle'], isTrue);
        // Must NOT optimistically flip primaryDeviceId while freezing.
        expect(container.read(clusterProvider).primaryDeviceId, equals('dev_win_a'));
        expect(container.read(clusterProvider).pendingHandoverTargetId, equals('dev_mac_b'));

        // Verify BF-658 ring anchor CLI_WS/6/PRIMARY_SWITCH recorded with allowlisted seq.
        final List<ClientDiagEntry> entries = clientDiagRing.entriesSnapshot();
        expect(
          entries.any(
            (ClientDiagEntry e) =>
                e.mod == DiagMod.cliWs &&
                e.lvl == 6 &&
                e.ev == 'PRIMARY_SWITCH' &&
                e.fields['to_dev'] == 'dev_mac_b' &&
                e.fields['mode'] == 'handover_6407' &&
                e.fields['seq'].toString() == '4',
          ),
          isTrue,
        );
      },
    );

    test(
      'Topic 13 event-less structural {role, cluster_epoch, primary} refreshes cluster (6404+6401) with 0 fake failover alert, and {target_device_id, reason} triggers rollback alert',
      () async {
        final PrimaryConnector connector = PrimaryConnector(
          transportFactory: (PrimaryEndpoint ep, int id) async =>
              _FakeBridgeTransport(id, ep),
          ed25519Verifier: ({
            required Uint8List publicKey,
            required Uint8List message,
            required String signatureHex,
          }) =>
              true,
          trustedGroupPublicKey: Uint8List(32),
        );
        await connector.connect(
          const PrimaryEndpoint(
            host: '127.0.0.1',
            port: 19000,
            spkiFingerprint: 'fp',
            deviceId: 'dev_win_a',
          ),
          isTablet: false,
        );
        final ClusterNotifier clusterNotifier =
            ClusterNotifier(_buildSampleCluster(), rpc: connector);
        final WorkspaceNotifier wsNotifier = WorkspaceNotifier(const WorkspaceState.empty());
        final ChatNotifier chatNotifier = ChatNotifier(const ChatState.empty());
        final PresenceNotifier presenceNotifier =
            PresenceNotifier(const PresenceState.empty());
        final List<CrossDeviceAlertEvent> alerts = <CrossDeviceAlertEvent>[];

        final void Function() teardown = bindPrimaryConnectorPushBridge(
          connector: connector,
          chatNotifier: chatNotifier,
          workspaceNotifier: wsNotifier,
          presenceNotifier: presenceNotifier,
          clusterNotifier: clusterNotifier,
          onCrossDeviceAlert: alerts.add,
        );
        addTearDown(() async {
          teardown();
          clusterNotifier.dispose();
          await connector.dispose();
        });

        // 1. Event-less C11 cluster_role_changed frame -> triggers 6404+6401 refresh, 0 spoofed alert.
        await connector.dispatchPushEnvelope(
          topic: BfTopics.topicDev,
          seq: 10,
          payload: const <String, Object?>{
            'role': 'FOLLOWER_SYNCED',
            'cluster_epoch': 5,
            'primary': 'dev_mac_b',
          },
        );
        await Future<void>.delayed(const Duration(milliseconds: 50));
        expect(clusterNotifier.state.primaryDeviceId, equals('dev_mac_b'));
        expect(clusterNotifier.state.clusterEpoch, equals(5));
        expect(alerts.where((a) => a.title.contains('伪造')), isEmpty);

        // 2. Event-less C11 handover_rollback frame -> clears pending & emits Chinese rollback alert.
        await connector.dispatchPushEnvelope(
          topic: BfTopics.topicDev,
          seq: 11,
          payload: const <String, Object?>{
            'target_device_id': 'dev_mac_b',
            'reason': 'flush_timeout',
          },
        );
        await Future<void>.delayed(const Duration(milliseconds: 50));
        expect(
          alerts.any((a) => a.title.contains('平滑切主超时已自动回滚')),
          isTrue,
        );
      },
    );

    test(
      'Error mapping covers -209008/-209022/-209004 & DM -100003/-100008 (0 raw codes), and -209007 disambiguates old-primary-offline vs target-offline',
      () async {
        // Pure Chinese error codes (0 raw numbers).
        for (final (int code, String name) in const <(int, String)>[
          (BfErrors.bfClusterECapUnsupported, 'BF_CLUSTER_E_CAP_UNSUPPORTED'),
          (BfErrors.bfClusterEBotBusy, 'BF_CLUSTER_E_BOT_BUSY'),
          (BfErrors.bfClusterEStaleEpoch, 'BF_CLUSTER_E_STALE_EPOCH'),
          (-100003, 'DM_NOT_FOUND'),
          (-100001, 'DM_INVALID'),
          (-100008, 'DM_PERM'),
        ]) {
          final String msg = mapPrimarySwitchErrorMessage(code, name);
          expect(msg.contains('-209'), isFalse);
          expect(msg.contains('-100'), isFalse);
          expect(RegExp(r'[\u4e00-\u9fff]').hasMatch(msg), isTrue);
        }

        // Case A: -209007 where post-refresh reveals old primary offline & target online -> canEscalateForce=true.
        final _PrimarySwitchSpyRpc rpc = _PrimarySwitchSpyRpc()
          ..handler = (String method, Map<String, Object?> params) {
            if (method == 'dev.primary.handover') {
              return <String, Object?>{
                'ok': false,
                'error_code': BfErrors.bfClusterEDeviceOffline,
                'error_name': 'BF_CLUSTER_E_DEVICE_OFFLINE',
                'error_message': 'primary offline',
              };
            }
            if (method == 'dev.cluster.status') {
              return <String, Object?>{
                'ok': true,
                'role': 'FOLLOWER_SYNCED',
                'cluster_epoch': 4,
                'primary_device_id': 'dev_win_a',
                'local_device_id': 'dev_mac_b',
              };
            }
            if (method == 'dev.node.list') {
              return <String, Object?>{
                'ok': true,
                'nodes': <Object?>[
                  <String, Object?>{
                    'device_id': 'dev_win_a',
                    'name': 'desktop-win-01',
                    'os': 'Windows',
                    'role_tier': 20,
                    'device_form_factor': 'desktop',
                    'online': false,
                  },
                  <String, Object?>{
                    'device_id': 'dev_mac_b',
                    'name': 'Mac-Mini',
                    'os': 'macOS',
                    'role_tier': 20,
                    'device_form_factor': 'desktop',
                    'online': true,
                  },
                ],
              };
            }
            if (method == 'dev.primary.promote') {
              return <String, Object?>{'ok': true, 'cluster_epoch': 5};
            }
            return <String, Object?>{'ok': true};
          };
        final ClusterNotifier notifier =
            ClusterNotifier(_buildSampleCluster(primaryOnline: true), rpc: rpc);
        addTearDown(notifier.dispose);

        final PrimarySwitchResult disamb = await notifier.switchPrimaryDevice(
          targetDeviceId: 'dev_mac_b',
          force: false,
        );
        expect(disamb.ok, isFalse);
        expect(disamb.canEscalateForce, isTrue);
        expect(disamb.message, contains('强制接管'));

        // Escalate to 6406 force=true.
        final PrimarySwitchResult forced = await notifier.switchPrimaryDevice(
          targetDeviceId: 'dev_mac_b',
          force: true,
        );
        expect(forced.ok, isTrue);
        final promoteCall = rpc.calls.firstWhere((c) => c.method == 'dev.primary.promote');
        expect(promoteCall.linkId, equals(BfRpcIds.devPrimaryPromote));
        expect(promoteCall.params['force'], isTrue);

        // Case B: -209007 with target_peer_offline -> canEscalateForce=false!
        rpc.handler = (String method, Map<String, Object?> params) {
          if (method == 'dev.primary.handover') {
            return <String, Object?>{
              'ok': false,
              'error_code': BfErrors.bfClusterEDeviceOffline,
              'error_name': 'BF_CLUSTER_E_DEVICE_OFFLINE',
              'error_message': 'target_peer_offline',
            };
          }
          if (method == 'dev.cluster.status') {
            return <String, Object?>{
              'ok': true,
              'role': 'PRIMARY',
              'cluster_epoch': 5,
              'primary_device_id': 'dev_win_a',
              'local_device_id': 'dev_win_a',
            };
          }
          if (method == 'dev.node.list') {
            return <String, Object?>{
              'ok': true,
              'nodes': <Object?>[
                <String, Object?>{
                  'device_id': 'dev_win_a',
                  'name': 'desktop-win-01',
                  'os': 'Windows',
                  'role_tier': 20,
                  'device_form_factor': 'desktop',
                  'online': true,
                },
                <String, Object?>{
                  'device_id': 'dev_mac_b',
                  'name': 'Mac-Mini',
                  'os': 'macOS',
                  'role_tier': 20,
                  'device_form_factor': 'desktop',
                  'online': false,
                },
              ],
            };
          }
          return <String, Object?>{'ok': true};
        };
        final PrimarySwitchResult targetOff = await notifier.switchPrimaryDevice(
          targetDeviceId: 'dev_mac_b',
          force: false,
        );
        expect(targetOff.ok, isFalse);
        expect(targetOff.canEscalateForce, isFalse);
        expect(targetOff.message, equals('目标电脑已离线，无法设为主设备'));
      },
    );
  });
}
