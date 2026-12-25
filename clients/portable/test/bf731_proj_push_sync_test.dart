import 'dart:async';
import 'dart:typed_data';

import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/shared/proto/gen/rpc.gen.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/chat_state.dart';
import 'package:botflow_portable/shared/state/presence_state.dart';
import 'package:botflow_portable/shared/state/workspace_push_helpers.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';

class _ControlledSnapshotTransport implements PrimaryTransport {
  _ControlledSnapshotTransport({
    required this.connectionId,
    required this.endpoint,
  });

  @override
  final int connectionId;

  @override
  final PrimaryEndpoint endpoint;

  @override
  String get peerSpkiFingerprint => endpoint.spkiFingerprint;

  bool _closed = false;
  int snapshotCalls = 0;
  final List<String> snapshotReasons = <String>[];
  final List<Future<Map<String, Object?>> Function()> snapshotQueue =
      <Future<Map<String, Object?>> Function()>[];
  String defaultProjectName = '默认项目名';

  @override
  bool get isClosed => _closed;

  @override
  Future<void> sendRegister(Map<String, Object?> payload) async {}

  Map<String, Object?> _makeSnap(String projName) => <String, Object?>{
        'projects': <Object?>[
          <String, Object?>{
            'id': 1,
            'name': projName,
            'manager_bot_id': 2,
          },
        ],
        'bots': <Object?>[
          <String, Object?>{
            'id': 2,
            'proj_id': 1,
            'name': '架构·青岚',
            'vendor': 'claude',
          },
        ],
      };

  @override
  Future<Map<String, Object?>> sendRpc({
    required int linkId,
    required String method,
    required Map<String, Object?> params,
    required int frameFlags,
  }) async {
    if (method == 'chat.snapshot') {
      snapshotCalls += 1;
      snapshotReasons.add((params['reason'] ?? '').toString());
      if (snapshotQueue.isNotEmpty) {
        return snapshotQueue.removeAt(0)();
      }
      return _makeSnap(defaultProjectName);
    }
    if (method == 'chat.conv.list') {
      return const <String, Object?>{'items': <Object?>[]};
    }
    return const <String, Object?>{'ok': true};
  }

  @override
  Future<void> closeGracefully() async {
    _closed = true;
  }
}

ProjectItem _baseProject({String name = '初始项目'}) => ProjectItem(
      id: 1,
      name: name,
      managerBotId: 2,
      stages: const <ProjectStage>[],
    );

Future<
    ({
      PrimaryConnector connector,
      _ControlledSnapshotTransport transport,
      WorkspaceNotifier workspace,
      void Function() unbind,
    })> _createConnectedRig({String initialName = '初始项目'}) async {
  late _ControlledSnapshotTransport transport;
  const PrimaryEndpoint ep = PrimaryEndpoint(
    deviceId: 'dev-mac-primary',
    host: '192.0.2.10',
    spkiFingerprint: 'aa:bb:cc:dd',
  );
  final PrimaryConnector connector = PrimaryConnector(
    transportFactory: (PrimaryEndpoint target, int connId) async {
      transport =
          _ControlledSnapshotTransport(connectionId: connId, endpoint: target);
      return transport;
    },
    ed25519Verifier: ({
      required Uint8List publicKey,
      required Uint8List message,
      required String signatureHex,
    }) =>
        true,
    trustedGroupPublicKey: Uint8List(32),
  );
  expect(await connector.connect(ep, isTablet: false, epoch: 1), isTrue);

  final WorkspaceNotifier workspace = WorkspaceNotifier(
    const WorkspaceState.empty().copyWith(
      projects: <ProjectItem>[_baseProject(name: initialName)],
      selectedProjectId: 1,
    ),
    rpc: connector,
  );
  final ChatNotifier chat = ChatNotifier(
    const ChatState.empty(),
    rpc: connector,
  );
  final PresenceNotifier presence =
      PresenceNotifier(const PresenceState.empty());

  final void Function() unbind = bindPrimaryConnectorPushBridge(
    connector: connector,
    chatNotifier: chat,
    workspaceNotifier: workspace,
    presenceNotifier: presence,
  );
  return (
    connector: connector,
    transport: transport,
    workspace: workspace,
    unbind: unbind,
  );
}

void main() {
  group('[BF-731] TC-BF731-B01..B04 patchProjectFromPushPayload & WorkspaceNotifier', () {
    test('TC-BF731-B01: bare C11 {event: updated, proj_id, proj_uid} returns null -> applyProjectUpdatedPush == false', () {
      final List<ProjectItem> projects = <ProjectItem>[_baseProject()];
      const Map<String, Object?> bareUpdated = <String, Object?>{
        'event': 'updated',
        'proj_id': 1,
        'proj_uid': 'prj_001',
      };
      expect(
        patchProjectFromPushPayload(projects: projects, payload: bareUpdated),
        isNull,
      );

      final WorkspaceNotifier ws = WorkspaceNotifier(
        const WorkspaceState.empty().copyWith(
          projects: projects,
          selectedProjectId: 1,
        ),
      );
      expect(ws.applyProjectUpdatedPush(bareUpdated), isFalse);
      expect(ws.snapshotState.projects.first.name, equals('初始项目'));
    });

    test('TC-BF731-B02: all 7 structural events (incl. action/kind aliases) return null -> applyProjectUpdatedPush == false', () {
      const List<String> structuralEvents = <String>[
        'created',
        'deleted',
        'archived',
        'restored',
        'copied',
        'workspace_updated',
        'ui_pref_updated',
      ];
      final List<ProjectItem> projects = <ProjectItem>[_baseProject()];
      final WorkspaceNotifier ws = WorkspaceNotifier(
        const WorkspaceState.empty().copyWith(
          projects: projects,
          selectedProjectId: 1,
        ),
      );

      for (final String ev in structuralEvents) {
        for (final String key in <String>['event', 'action', 'kind']) {
          final Map<String, Object?> payload = <String, Object?>{
            key: ev,
            'proj_id': 1,
            'proj_uid': 'prj_001',
            'name': '不应被局部覆盖',
          };
          expect(
            patchProjectFromPushPayload(projects: projects, payload: payload),
            isNull,
            reason: '$key=$ev must force authoritative snapshot',
          );
          expect(ws.applyProjectUpdatedPush(payload), isFalse);
        }
      }
      expect(ws.snapshotState.projects.first.name, equals('初始项目'));
    });

    test('TC-BF731-B03: whitespace name, manager_bot_id:0, proj_id<=0, unknown proj_id & malformed stages_json return null', () {
      final List<ProjectItem> projects = <ProjectItem>[_baseProject()];
      final List<Map<String, Object?>> invalidPayloads = <Map<String, Object?>>[
        const <String, Object?>{'event': 'updated', 'proj_id': 1, 'name': '   '},
        const <String, Object?>{'event': 'updated', 'proj_id': 1, 'manager_bot_id': 0},
        const <String, Object?>{'event': 'updated', 'proj_id': 1, 'manager_bot_id': -5},
        const <String, Object?>{'event': 'updated', 'proj_id': 0, 'name': '新名'},
        const <String, Object?>{'event': 'updated', 'proj_id': 999, 'name': '新名'},
        const <String, Object?>{'event': 'updated', 'proj_id': 1, 'stages_json': '{not-json'},
      ];

      for (final Map<String, Object?> p in invalidPayloads) {
        expect(
          patchProjectFromPushPayload(projects: projects, payload: p),
          isNull,
          reason: 'Expected null for payload $p',
        );
      }
    });

    test('TC-BF731-B04: rich incremental payloads patch in-place (true) with 0 snapshot calls', () async {
      final rig = await _createConnectedRig(initialName: '旧项目名');
      addTearDown(() async {
        rig.unbind();
        await rig.connector.dispose();
      });

      await rig.connector.dispatchPushEnvelope(
        topic: BfTopics.topicProj,
        seq: 1,
        payload: const <String, Object?>{
          'event': 'updated',
          'proj_id': 1,
          'name': '富增量新名',
          'archived': true,
          'ext_director': true,
          'manager_bot_id': 88,
          'stages': <Object?>[
            <String, Object?>{'name': 'S4', 'status': 'active'},
          ],
        },
      );
      await Future<void>.delayed(const Duration(milliseconds: 280));

      expect(rig.transport.snapshotCalls, equals(0));
      final ProjectItem p = rig.workspace.snapshotState.projects.first;
      expect(p.name, equals('富增量新名'));
      expect(p.archived, isTrue);
      expect(p.extDirector, isTrue);
      expect(p.managerBotId, equals(88));
      expect(p.stages, hasLength(1));
    });
  });

  group('[BF-731] TC-BF731-B03/B05 E2E Push Bridge, Error Recovery & DAO-127 2-Overlap Carry-Over', () {
    test('TC-BF731-B05a & B03 recovery: bare TOPIC_PROJ updated refreshes project name; snapshot error retains cache and recovers x3', () async {
      final rig = await _createConnectedRig(initialName: '缓存原名');
      addTearDown(() async {
        rig.unbind();
        await rig.connector.dispose();
      });

      int seq = 1;
      for (int i = 1; i <= 3; i += 1) {
        // First snapshot fails -> prior project name retained!
        final String beforeName = rig.workspace.snapshotState.projects.first.name;
        rig.transport.snapshotQueue.add(() async => throw StateError('transient rpc err #$i'));
        await rig.connector.dispatchPushEnvelope(
          topic: BfTopics.topicProj,
          seq: seq++,
          payload: const <String, Object?>{'event': 'updated', 'proj_id': 1, 'proj_uid': 'p1'},
        );
        await Future<void>.delayed(const Duration(milliseconds: 260));
        expect(rig.workspace.snapshotState.projects.first.name, equals(beforeName));

        // Next bare updated recovers cleanly to latest name!
        final String targetName = '恢复后项目名_$i';
        rig.transport.snapshotQueue.add(() async => rig.transport._makeSnap(targetName));
        await rig.connector.dispatchPushEnvelope(
          topic: BfTopics.topicProj,
          seq: seq++,
          payload: const <String, Object?>{'event': 'updated', 'proj_id': 1, 'proj_uid': 'p1'},
        );
        await Future<void>.delayed(const Duration(milliseconds: 260));
        expect(rig.workspace.snapshotState.projects.first.name, equals(targetName));
      }
      expect(rig.transport.snapshotCalls, equals(6));
      expect(rig.transport.snapshotReasons.every((String r) => r == 'sync'), isTrue);
    });

    test('TC-BF731-B05b: delayed >200ms recoverFromSnapshot + mid-flight bare updated settles automatically without another push (x3 consecutive)', () async {
      final rig = await _createConnectedRig(initialName: '初始名');
      addTearDown(() async {
        rig.unbind();
        await rig.connector.dispose();
      });

      int seq = 1;
      for (int round = 1; round <= 3; round += 1) {
        final Completer<Map<String, Object?>> staleReconnectGate =
            Completer<Map<String, Object?>>();
        rig.transport.snapshotQueue.add(() => staleReconnectGate.future);
        rig.transport.snapshotQueue.add(
          () async => rig.transport._makeSnap('单重叠最新名_$round'),
        );

        final Future<Map<String, Object?>?> reconnectFut =
            rig.connector.recoverFromSnapshot(reason: 'reconnect');
        // Bare TOPIC_PROJ updated arrives while stale reconnect snapshot is STILL in flight (>200ms).
        await rig.connector.dispatchPushEnvelope(
          topic: BfTopics.topicProj,
          seq: seq++,
          payload: const <String, Object?>{'event': 'updated', 'proj_id': 1, 'proj_uid': 'p1'},
        );
        await Future<void>.delayed(const Duration(milliseconds: 260));
        expect(rig.transport.snapshotCalls, equals((round - 1) * 2 + 1));

        // Complete older reconnect with stale name -> trailing sync snapshot MUST fire automatically!
        staleReconnectGate.complete(rig.transport._makeSnap('旧重连名_$round'));
        await reconnectFut;
        await Future<void>.delayed(const Duration(milliseconds: 20));

        expect(rig.workspace.snapshotState.projects.first.name, equals('单重叠最新名_$round'));
        expect(rig.transport.snapshotCalls, equals(round * 2));
      }
    });

    test('TC-BF731-B05c (MANDATORY DAO-127 2-overlap A->B->C x3 consecutive): reconnect A -> rename B -> delayed >200ms trailing sync B while rename C arrives -> carries over automatically to latest C without another push', () async {
      final rig = await _createConnectedRig(initialName: '起点');
      addTearDown(() async {
        rig.unbind();
        await rig.connector.dispose();
      });

      int seq = 1;
      for (int round = 1; round <= 3; round += 1) {
        final Completer<Map<String, Object?>> gateA = Completer<Map<String, Object?>>();
        final Completer<Map<String, Object?>> gateB = Completer<Map<String, Object?>>();
        final Completer<void> cStarted = Completer<void>();

        rig.transport.snapshotQueue.add(() => gateA.future);
        rig.transport.snapshotQueue.add(() => gateB.future);
        rig.transport.snapshotQueue.add(() async {
          if (!cStarted.isCompleted) cStarted.complete();
          return rig.transport._makeSnap('最终名C_$round');
        });

        // 1) Start slow reconnect snapshot A.
        final Future<Map<String, Object?>?> wave1 =
            rig.connector.recoverFromSnapshot(reason: 'reconnect');

        // 2) Rename B arrives during A; wait >200ms so debounce latches _trailingSyncSnapshotPending.
        await rig.connector.dispatchPushEnvelope(
          topic: BfTopics.topicProj,
          seq: seq++,
          payload: const <String, Object?>{'event': 'updated', 'proj_id': 1, 'proj_uid': 'p1'},
        );
        await Future<void>.delayed(const Duration(milliseconds: 260));

        // 3) Complete A -> Wave 1 runs its bounded trailing rerun (reruns==1 -> gateB).
        gateA.complete(rig.transport._makeSnap('旧名A_$round'));
        await Future<void>.delayed(const Duration(milliseconds: 20));
        expect(rig.workspace.snapshotState.projects.first.name, equals('旧名A_$round'));

        // 4) Rename C arrives WHILE trailing rerun B is in flight (>200ms)!
        await rig.connector.dispatchPushEnvelope(
          topic: BfTopics.topicProj,
          seq: seq++,
          payload: const <String, Object?>{'event': 'updated', 'proj_id': 1, 'proj_uid': 'p1'},
        );
        await Future<void>.delayed(const Duration(milliseconds: 260));

        // 5) Complete B -> Wave 1 exits with carryPending==true and schedules microtask Wave 2 (C) WITHOUT another push!
        gateB.complete(rig.transport._makeSnap('中间名B_$round'));
        await wave1;
        await cStarted.future.timeout(const Duration(seconds: 2));
        await Future<void>.delayed(const Duration(milliseconds: 20));

        expect(rig.workspace.snapshotState.projects.first.name, equals('最终名C_$round'));
        expect(rig.transport.snapshotCalls, equals(round * 3));
      }
    });

    test('TC-BF731-B05d: setAppBackgrounded(true) & dispose() cancel pending trailing/carry-over sync cleanly, and replay_gap 5s cooldown stays intact', () async {
      // 1) Background cancels pending trailing sync (0 background trailing RPCs!)
      final rigBg = await _createConnectedRig(initialName: '前台名');
      addTearDown(() async {
        rigBg.unbind();
        await rigBg.connector.dispose();
      });

      final Completer<Map<String, Object?>> gateBg = Completer<Map<String, Object?>>();
      rigBg.transport.snapshotQueue.add(() => gateBg.future);
      rigBg.transport.snapshotQueue.add(() async => rigBg.transport._makeSnap('不应在后台执行'));

      final Future<Map<String, Object?>?> inFlightBg =
          rigBg.connector.recoverFromSnapshot(reason: 'reconnect');
      unawaited(rigBg.connector.recoverFromSnapshot(reason: 'sync'));
      rigBg.connector.setAppBackgrounded(true);
      gateBg.complete(rigBg.transport._makeSnap('忽略'));
      await inFlightBg;
      await Future<void>.delayed(const Duration(milliseconds: 20));
      expect(rigBg.transport.snapshotCalls, equals(1));

      // 2) Dispose cancels pending trailing sync cleanly
      final rigDisp = await _createConnectedRig(initialName: '销毁前');
      final Completer<Map<String, Object?>> gateDisp = Completer<Map<String, Object?>>();
      rigDisp.transport.snapshotQueue.add(() => gateDisp.future);
      rigDisp.transport.snapshotQueue.add(() async => rigDisp.transport._makeSnap('不应在销毁后执行'));

      final Future<Map<String, Object?>?> inFlightDisp =
          rigDisp.connector.recoverFromSnapshot(reason: 'reconnect');
      unawaited(rigDisp.connector.recoverFromSnapshot(reason: 'sync'));
      rigDisp.unbind();
      await rigDisp.connector.dispose();
      gateDisp.complete(rigDisp.transport._makeSnap('忽略'));
      await inFlightDisp;
      await Future<void>.delayed(const Duration(milliseconds: 20));
      expect(rigDisp.transport.snapshotCalls, equals(1));

      // 3) replay_gap 5s cooldown stays intact
      final rigGap = await _createConnectedRig(initialName: '间隙测试');
      addTearDown(() async {
        rigGap.unbind();
        await rigGap.connector.dispose();
      });
      final DateTime t0 = DateTime(2026, 12, 24, 1, 0, 0);
      await rigGap.connector.recoverFromSnapshot(reason: 'replay_gap', now: t0);
      await rigGap.connector.recoverFromSnapshot(
        reason: 'replay_gap',
        now: t0.add(const Duration(milliseconds: 4999)),
      );
      expect(rigGap.transport.snapshotCalls, equals(1));
      await rigGap.connector.recoverFromSnapshot(
        reason: 'replay_gap',
        now: t0.add(const Duration(milliseconds: 5000)),
      );
      expect(rigGap.transport.snapshotCalls, equals(2));
    });
  });
}
