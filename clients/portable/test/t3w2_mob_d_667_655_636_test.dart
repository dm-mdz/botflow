// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/layouts/phone/phone_computer_grid_card.dart';
import 'package:botflow_portable/plat/lifecycle_privacy_channel.dart';
import 'package:botflow_portable/shared/diag/client_diag_ring.dart';
import 'package:botflow_portable/shared/proto/gen/rpc.gen.dart';
import 'package:botflow_portable/shared/proto/gen/wire.gen.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/cluster_state.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';

class _FailingWorkerRpc implements PortableRpcClient {
  _FailingWorkerRpc({this.throwError, this.response});

  final Object? throwError;
  final Map<String, Object?>? response;

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
  }) async {
    if (throwError != null) {
      throw throwError!;
    }
    return response ?? <String, Object?>{'ok': false, 'error_code': -207003, 'error_msg': ''};
  }

  @override
  Future<Map<String, Object?>> callSensitive(
    int linkId,
    String method,
    Map<String, Object?> params,
  ) async =>
      <String, Object?>{'ok': true};
}

void main() {
  TestWidgetsFlutterBinding.ensureInitialized();

  test('BF-667: LifecyclePrivacyChannel never invokes setPrivacyBlur while preserving bg grace', () async {
    final List<String> invoked = <String>[];
    const MethodChannel ch = MethodChannel('test.botflow/mob_d_bf667');
    TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger
        .setMockMethodCallHandler(ch, (MethodCall call) async {
      invoked.add(call.method);
      if (call.method == 'requestBgGrace') return 99;
      return null;
    });
    addTearDown(() {
      TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger
          .setMockMethodCallHandler(ch, null);
    });

    final LifecyclePrivacyChannel lc = LifecyclePrivacyChannel(methodChannel: ch);
    int kills = 0;
    await lc.handleLifecycleEvent(
      PortableLifecycleEvent.paused,
      onPausedEmergencyKill: () async => kills += 1,
    );
    expect(kills, equals(1));
    expect(invoked, equals(<String>['requestBgGrace', 'endBgGrace']));
  });

  test('BF-655: ClientDiagRing preserves exact allowlisted CLI_ASR startup keys', () {
    final ClientDiagRing ring = ClientDiagRing();
    ring.record(
      DiagMod.cliAsr,
      6,
      'MIC_START',
      fields: const <String, Object?>{
        'src': 'vpio',
        'mode': 'ns_aec',
        'native': 1,
        'reason': 'agc_off',
        'disallowed_extra': 'dropped',
      },
    );
    final List<ClientDiagEntry> entries = ring.entriesSnapshot();
    expect(entries.length, equals(1));
    expect(entries.first.fields.keys, equals(<String>['src', 'mode', 'native', 'reason']));
    expect(entries.first.fields['src'], equals('vpio'));
    expect(entries.first.fields['reason'], equals('agc_off'));
  });

  test('BF-636: workspace_worker_ops normalizes empty error_msg and timeout exceptions cleanly', () async {
    const BotItem parent = BotItem(
      id: 10,
      projId: 1,
      groupId: 1,
      roleId: 1,
      name: '架构师',
      roleTitle: 'Foreman',
      vendorId: 'agy',
      modelId: 'gemini',
      permMode: 'standard',
      execDeviceId: 'dev_desktop_win_01',
      bindEpoch: 1,
      accentColorValue: 0xFF007AFF,
    );
    final WorkspaceNotifier wsOffline = WorkspaceNotifier(
      const WorkspaceState(
        projects: <ProjectItem>[],
        groups: <BotGroupItem>[],
        bots: <BotItem>[parent],
        conversations: <ConversationItem>[],
        selectedProjectId: 1,
        selectedBotId: 10,
        selectedConvId: 10,
      ),
      rpc: _FailingWorkerRpc(
        response: <String, Object?>{
          'ok': false,
          'error_code': BfErrors.bfChatEExecOffline,
          'error_msg': '',
        },
      ),
    );
    final WorkerOpResult<BotItem> r1 = await wsOffline.spawnWorker(parentBot: parent);
    expect(r1.ok, isFalse);
    expect(r1.message, contains('离线'));

    final WorkspaceNotifier wsTimeout = WorkspaceNotifier(
      const WorkspaceState(
        projects: <ProjectItem>[],
        groups: <BotGroupItem>[],
        bots: <BotItem>[parent],
        conversations: <ConversationItem>[],
        selectedProjectId: 1,
        selectedBotId: 10,
        selectedConvId: 10,
      ),
      rpc: _FailingWorkerRpc(throwError: Exception('RPC timeout while waiting')),
    );
    final WorkerOpResult<BotItem> r2 = await wsTimeout.spawnWorker(parentBot: parent);
    expect(r2.ok, isFalse);
    expect(r2.errorCode, equals(-5));
    expect(r2.message, contains('超时'));
  });

  testWidgets('BF-636: PhoneComputerGridCard displays crisp disabled hints and suppresses dead taps',
      (WidgetTester tester) async {
    int connectTaps = 0;
    const ClusterNode noTakeover = ClusterNode(
      deviceId: 'dev_no_rdp',
      displayName: 'OfficeMac',
      osLabel: 'macOS',
      nodeTier: 10,
      formFactor: DeviceFormFactor.desktop,
      online: true,
      rttMs: 5,
      allowDesktopTakeover: false,
    );
    const ClusterNode offlineNode = ClusterNode(
      deviceId: 'dev_off',
      displayName: 'SleepWin',
      osLabel: 'Windows',
      nodeTier: 10,
      formFactor: DeviceFormFactor.desktop,
      online: false,
      rttMs: 0,
      allowDesktopTakeover: true,
    );

    await tester.pumpWidget(
      MaterialApp(
        home: Scaffold(
          body: Row(
            children: <Widget>[
              SizedBox(
                width: 180,
                height: 200,
                child: PhoneComputerGridCard(
                  node: noTakeover,
                  boundBotsCount: 1,
                  headless: false,
                  canSetPrimary: false,
                  isPendingPrimary: false,
                  onTapCard: () {},
                  onConnect: () => connectTaps += 1,
                ),
              ),
              SizedBox(
                width: 180,
                height: 200,
                child: PhoneComputerGridCard(
                  node: offlineNode,
                  boundBotsCount: 0,
                  headless: false,
                  canSetPrimary: false,
                  isPendingPrimary: false,
                  onTapCard: () {},
                  onConnect: () => connectTaps += 1,
                ),
              ),
            ],
          ),
        ),
      ),
    );

    expect(find.text('未开启远控'), findsOneWidget);
    expect(find.text('已离线'), findsOneWidget);
    await tester.tap(find.byKey(const Key('phone_device_connect_btn_dev_no_rdp')));
    await tester.tap(find.byKey(const Key('phone_device_connect_btn_dev_off')));
    await tester.pump();
    expect(connectTaps, equals(0));
  });
}
