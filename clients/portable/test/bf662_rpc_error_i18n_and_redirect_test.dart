import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/shared/diag/client_diag_ring.dart';
import 'package:botflow_portable/shared/proto/gen/rpc.gen.dart';
import 'package:botflow_portable/shared/proto/gen/wire.gen.dart';
import 'package:botflow_portable/shared/proto/http_ws_transport.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/chat_state.dart';
import 'package:botflow_portable/shared/state/cluster_state.dart';
import 'package:botflow_portable/shared/state/portable_primary_redirector.dart';
import 'package:botflow_portable/shared/state/portable_rpc_error_format.dart';
import 'package:botflow_portable/shared/state/primary_session_sync.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';

class _FailSendRpc implements PortableRpcClient {
  _FailSendRpc({this.response, this.throwError});

  final Map<String, Object?>? response;
  final Object? throwError;

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
    int flags = 0,
  }) async {
    if (throwError != null) {
      throw throwError!;
    }
    return response ?? const <String, Object?>{'ok': true};
  }

  @override
  Future<Map<String, Object?>> callSensitive(
    int linkId,
    String method,
    Map<String, Object?> params,
  ) =>
      call(method, params, linkId: linkId);
}

class _CrossHostSyncRpc implements PortableRpcClient {
  _CrossHostSyncRpc({required this.emitConvUid});

  final bool emitConvUid;

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
    int flags = 0,
  }) async {
    return switch (method) {
      'dev.cluster.status' => <String, Object?>{
          'ok': true,
          'role': 'PRIMARY',
          'cluster_epoch': 4,
          'primary_device_id': 'dev_mac',
          'local_device_id': 'dev_mac',
        },
      'dev.node.list' => <String, Object?>{
          'ok': true,
          'nodes': <Object?>[
            <String, Object?>{
              'device_id': 'dev_mac',
              'name': 'primary-mac-01',
              'os': 'macOS',
              'role_tier': 20,
              'device_form_factor': 'desktop',
              'online': true,
              'addr_lan': '192.0.2.10:19000',
            },
          ],
        },
      'chat.proj.list' => <String, Object?>{
          'ok': true,
          'items': <Object?>[
            <String, Object?>{
              'id': 9,
              'proj_uid': 'p_dao',
              'name': 'dao',
              'manager_bot_id': 86889,
            },
          ],
        },
      'chat.bot.list' => <String, Object?>{
          'ok': true,
          'items': <Object?>[
            <String, Object?>{
              'id': 86889,
              'proj_id': 9,
              'bot_uid': 'b_dir',
              'name': '主控Bot',
              'dm_conv_id': 98349,
              'vendor': 'gemini',
              'model': 'gemini-pro',
            },
          ],
        },
      'chat.conv.list' => <String, Object?>{
          'ok': true,
          'items': <Object?>[
            <String, Object?>{
              'id': 98349,
              'proj_id': 9,
              if (emitConvUid) 'conv_uid': 'c_dao',
              'title': '主控Bot',
              'kind': 'dm_human',
              'member_bot_ids': <int>[86889],
            },
          ],
        },
      _ => <String, Object?>{'ok': true, 'items': <Object?>[]},
    };
  }

  @override
  Future<Map<String, Object?>> callSensitive(
    int linkId,
    String method,
    Map<String, Object?> params,
  ) =>
      call(method, params, linkId: linkId);
}

void main() {
  group('BF-662 Portable RPC error i18n, 6404 redirector & cross-host UID/draft migration', () {
    test('Phrase priority outranks -209007/DM_FAILD, covers -100000..-100017 & wide ASCII guard, and produces single (草稿已保留)', () async {
      // Top-priority cross-device phrase beats generic -209007 code/name.
      final String s1 = formatPortableRpcSendError(const <String, Object?>{
        'ok': false,
        'error_code': BfErrors.bfClusterEDeviceOffline,
        'error_name': 'BF_CLUSTER_E_DEVICE_OFFLINE',
        'error_message': 'primary unreachable',
      });
      expect(s1, equals('无法连通集群主设备（当前连接在从机）（草稿已保留）'));
      expect('草稿已保留'.allMatches(s1).length, equals(1));

      // Wide printable ASCII guard catches quoted/punctuated C11 diagnostics.
      final String sAscii = formatPortableRpcSendError(const <String, Object?>{
        'ok': false,
        'error_message': "forward 'chat.msg.send' failed, rc=-100006",
      });
      expect(sAscii, equals('发送失败，请稍后重试（草稿已保留）'));

      // Real DM_ERRNO_BASE negative codes (-100000..-100017).
      expect(
        formatPortableRpcError(const <String, Object?>{'error_code': -100003}),
        equals('目标记录不存在或已更新'),
      );
      expect(
        formatPortableRpcError(const <String, Object?>{'error_code': -100017}),
        equals('当前设备暂不支持此操作'),
      );
      expect(
        formatPortableRpcError(const <String, Object?>{'error_code': -100006}),
        equals('与主设备通信中断，正在尝试恢复连接'),
      );

      // ChatNotifier.submitDraft triggers onPrimaryUnreachable & preserves single suffix.
      bool redirectTriggered = false;
      final ChatNotifier chat = ChatNotifier(
        const ChatState.empty().copyWith(
          draftsByConv: const <int, String>{34: '我的未发草稿'},
          activeConvId: 34,
        ),
        rpc: _FailSendRpc(
          response: const <String, Object?>{
            'ok': false,
            'error_code': BfErrors.bfClusterEDeviceOffline,
            'error_name': 'BF_CLUSTER_E_DEVICE_OFFLINE',
            'error_message': 'primary unreachable',
          },
        ),
        onPrimaryUnreachable: () => redirectTriggered = true,
      );
      addTearDown(chat.dispose);

      final String? msgId = await chat.submitDraft(convId: 34);
      expect(msgId, isNull);
      expect(redirectTriggered, isTrue);
      expect(chat.state.draftFor(34), equals('我的未发草稿'));
      expect(chat.state.lastSendError, equals('无法连通集群主设备（当前连接在从机）（草稿已保留）'));
      expect('草稿已保留'.allMatches(chat.state.lastSendError!).length, equals(1));

      // Thrown exception path also produces single suffix & zero raw English.
      final ChatNotifier chatThrow = ChatNotifier(
        const ChatState.empty().copyWith(
          draftsByConv: const <int, String>{34: '异常草稿'},
          activeConvId: 34,
        ),
        rpc: _FailSendRpc(throwError: StateError('SocketException: primary unreachable')),
      );
      addTearDown(chatThrow.dispose);
      await chatThrow.submitDraft(convId: 34);
      expect(chatThrow.state.lastSendError, equals('无法连通集群主设备（当前连接在从机）（草稿已保留）'));
      expect('草稿已保留'.allMatches(chatThrow.state.lastSendError!).length, equals(1));
    });

    test(
      'PortablePrimaryRedirector ignores stale follower primaryNode.online=false, probes 6404, switches cleanly & coalesces 60s DFX skips/401s',
      () async {
        final ClientDiagRing ring = ClientDiagRing();
        DateTime fakeNow = DateTime.utc(2026, 12, 20, 5, 0, 0);
        const PrimaryConnectionConfig followerCfg = PrimaryConnectionConfig(
          host: '192.0.2.20',
          port: 19000,
          scheme: 'http',
          authToken: 'secret-token-never-logged',
          spkiFingerprint: 'old-spki',
          deviceId: 'dev_win',
        );
        const ClusterState followerCluster = ClusterState(
          clusterEpoch: 3,
          primaryDeviceId: 'dev_mac',
          localDeviceId: 'dev_win',
          role: 'FOLLOWER_SYNCED',
          nodes: <ClusterNode>[
            ClusterNode(
              deviceId: 'dev_win',
              displayName: 'desktop-win-01',
              osLabel: 'Windows',
              nodeTier: 20,
              formFactor: DeviceFormFactor.desktop,
              online: true,
              rttMs: 2,
              addrLan: '192.0.2.20:19000',
            ),
            ClusterNode(
              deviceId: 'dev_mac',
              displayName: 'primary-mac-01',
              osLabel: 'macOS',
              nodeTier: 20,
              formFactor: DeviceFormFactor.desktop,
              online: false, // Stale follower mistakenly marks online primary offline!
              rttMs: 0,
              isPrimary: true,
              addrLan: '192.0.2.10:19000',
            ),
          ],
          managedByBot: <int, Set<String>>{},
          auditEntries: <CrossDeviceAuditEntry>[],
        );

        // 1. 5 consecutive probe failures coalesce into 1 CLI_WS/4/PRIMARY_REDIRECT_SKIP (suppressed=4, 0 token/IP).
        final PortablePrimaryRedirector skipRedirector = PortablePrimaryRedirector(
          readClusterState: () => followerCluster,
          readCurrentConfig: () => followerCfg,
          switchToPrimary: (_) async => true,
          diagRing: ring,
          clock: () => fakeNow,
          cooldown: Duration.zero,
          probe: ({
            required String host,
            required int port,
            required String scheme,
            required String authToken,
            required Duration timeout,
          }) async =>
              const ClusterStatusProbeResult(
                httpStatus: 200,
                ok: true,
                role: 'FOLLOWER_SYNCED', // Anti-ping-pong gate rejects non-PRIMARY!
                clusterEpoch: 4,
              ),
        );
        for (int i = 0; i < 5; i += 1) {
          expect(
            await skipRedirector.maybeRedirectFromFollower(reason: 'sync', urgent: true),
            isFalse,
          );
          fakeNow = fakeNow.add(const Duration(seconds: 5));
        }
        final List<ClientDiagEntry> skipEntries = ring.entriesSnapshot();
        final List<ClientDiagEntry> skips =
            skipEntries.where((e) => e.ev == 'PRIMARY_REDIRECT_SKIP').toList();
        expect(skips.length, equals(2)); // initial + flushed coalesced summary
        expect(skips.last.fields['suppressed'].toString(), equals('4'));
        final String textReport = ring.formatTextReport(const ClientDiagMeta());
        expect(textReport.contains('secret-token'), isFalse);
        expect(textReport.contains('192.0.2.10'), isFalse);

        // 2. HTTP 401 does NOT disconnect and triggers onAuthRequired.
        bool authPrompted = false;
        final PortablePrimaryRedirector authRedirector = PortablePrimaryRedirector(
          readClusterState: () => followerCluster,
          readCurrentConfig: () => followerCfg,
          switchToPrimary: (_) async => true,
          onAuthRequired: (String host, int port, String name) {
            authPrompted = host == '192.0.2.10' && port == 19000 && name == 'primary-mac-01';
          },
          diagRing: ring,
          clock: () => fakeNow,
          probe: ({
            required String host,
            required int port,
            required String scheme,
            required String authToken,
            required Duration timeout,
          }) async =>
              const ClusterStatusProbeResult(httpStatus: 401, ok: false, rc: 401),
        );
        expect(
          await authRedirector.maybeRedirectFromFollower(reason: 'sync', urgent: true),
          isFalse,
        );
        expect(authPrompted, isTrue);

        // 3. Valid PRIMARY + epoch >= 3 switches endpoint, clears stale spkiFingerprint on http, & logs PROXY_FAILOVER.
        PrimaryConnectionConfig? switchedCfg;
        final PortablePrimaryRedirector okRedirector = PortablePrimaryRedirector(
          readClusterState: () => followerCluster,
          readCurrentConfig: () => followerCfg,
          switchToPrimary: (PrimaryConnectionConfig nextCfg) async {
            switchedCfg = nextCfg;
            return true;
          },
          diagRing: ring,
          clock: () => fakeNow,
          probe: ({
            required String host,
            required int port,
            required String scheme,
            required String authToken,
            required Duration timeout,
          }) async {
            expect(host, equals('192.0.2.10'));
            expect(port, equals(19000));
            expect(authToken, equals('secret-token-never-logged'));
            return const ClusterStatusProbeResult(
              httpStatus: 200,
              ok: true,
              role: 'PRIMARY',
              clusterEpoch: 4,
              primaryDeviceId: 'dev_mac',
              localDeviceId: 'dev_mac',
            );
          },
        );
        expect(
          await okRedirector.maybeRedirectFromFollower(reason: 'topic_dev', urgent: true),
          isTrue,
        );
        expect(switchedCfg, isNotNull);
        expect(switchedCfg!.host, equals('192.0.2.10'));
        expect(switchedCfg!.spkiFingerprint, isEmpty);
        expect(
          ring.entriesSnapshot().any(
            (e) =>
                e.mod == DiagMod.cliWs &&
                e.lvl == 6 &&
                e.ev == 'PROXY_FAILOVER' &&
                e.fields['from_dev'] == 'dev_win' &&
                e.fields['to_dev'] == 'dev_mac' &&
                e.fields['failover'].toString() == '1',
          ),
          isTrue,
        );
      },
    );

    for (final bool emitConvUid in const <bool>[true, false]) {
      test(
        'Cross-host syncAllStoresFromCore remaps projUid->botUid->convId & migrates draftsByConv losslessly (conv_uid ${emitConvUid ? "present" : "omitted fallback"})',
        () async {
          final _CrossHostSyncRpc macRpc =
              _CrossHostSyncRpc(emitConvUid: emitConvUid);
          const WorkspaceState winWs = WorkspaceState(
            projects: <ProjectItem>[
              ProjectItem(
                id: 1,
                projUid: 'p_dao',
                name: 'dao',
                managerBotId: 13,
                stages: <ProjectStage>[],
              ),
            ],
            groups: <BotGroupItem>[],
            bots: <BotItem>[
              BotItem(
                id: 13,
                projId: 1,
                groupId: 0,
                botUid: 'b_dir',
                name: '主控Bot',
                roleTitle: '主控',
                vendorId: 'gemini',
                modelId: 'gemini-pro',
                permMode: 'workspace-write',
                execDeviceId: 'dev_win',
                bindEpoch: 1,
                isManager: true,
                accentColorValue: 0xFF3B82F6,
              ),
            ],
            conversations: <ConversationItem>[
              ConversationItem(
                id: 34,
                projId: 1,
                convUid: 'c_dao',
                title: '主控Bot',
                isGroup: false,
                kind: 'dm_human',
                memberBotIds: <int>[13],
              ),
            ],
            selectedProjectId: 1,
            selectedBotId: 13,
            selectedConvId: 34,
          );
          const ClusterState winCluster = ClusterState(
            clusterEpoch: 3,
            primaryDeviceId: 'dev_mac',
            localDeviceId: 'dev_win',
            role: 'FOLLOWER_SYNCED',
            nodes: <ClusterNode>[],
            managedByBot: <int, Set<String>>{},
            auditEntries: <CrossDeviceAuditEntry>[],
          );

          final ProviderContainer container = ProviderContainer(
            overrides: <Override>[
              primaryConnectorProvider.overrideWithValue(macRpc),
              workspaceProvider.overrideWith(
                (Ref ref) => WorkspaceNotifier(winWs, rpc: macRpc),
              ),
              clusterProvider.overrideWith(
                (Ref ref) => ClusterNotifier(winCluster, rpc: macRpc),
              ),
              chatProvider.overrideWith(
                (Ref ref) => ChatNotifier(
                  const ChatState.empty().copyWith(
                    draftsByConv: const <int, String>{34: '跨机未发草稿'},
                    activeConvId: 34,
                  ),
                  rpc: macRpc,
                ),
              ),
            ],
          );
          addTearDown(container.dispose);
          container.read(phoneFullScreenConvIdProvider.notifier).state = 34;

          final Provider<Future<void>> runner = Provider<Future<void>>(
            (Ref ref) => syncAllStoresFromCore(ref),
          );
          await container.read(runner);

          final WorkspaceState afterWs = container.read(workspaceProvider);
          expect(afterWs.selectedProjectId, equals(9));
          expect(afterWs.selectedBotId, equals(86889));
          expect(afterWs.selectedConvId, equals(98349));
          expect(container.read(phoneFullScreenConvIdProvider), equals(98349));
          expect(container.read(chatProvider).draftFor(98349), equals('跨机未发草稿'));
          expect(container.read(chatProvider).draftFor(34), isEmpty);
        },
      );
    }
  });
}
