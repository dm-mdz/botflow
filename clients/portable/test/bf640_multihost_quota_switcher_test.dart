import 'dart:async';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/shared/proto/gen/rpc.gen.dart';
import 'package:botflow_portable/shared/proto/gen/wire.gen.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/account_state.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/cluster_state.dart';
import 'package:botflow_portable/shared/theme/bf_theme_tokens.dart';
import 'package:botflow_portable/shared/widgets/drawer_subpages.dart';
import 'package:botflow_portable/shared/widgets/quota_usage_popover.dart';

import 'support/test_fixtures.dart';

typedef _RpcHandler = Future<Map<String, Object?>> Function(
  String method,
  Map<String, Object?> params,
  int? linkId,
);

class _QuotaSpyRpc implements PortableRpcClient {
  _QuotaSpyRpc({this.handler});

  final _RpcHandler? handler;
  final List<Map<String, Object?>> calls = <Map<String, Object?>>[];

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
  }) async {
    calls.add(<String, Object?>{
      'method': method,
      'params': Map<String, Object?>.from(params),
      'linkId': linkId,
    });
    if (handler != null) {
      return handler!(method, params, linkId);
    }
    return const <String, Object?>{'ok': true};
  }

  @override
  Future<Map<String, Object?>> callSensitive(
    int linkId,
    String method,
    Map<String, Object?> params,
  ) async =>
      const <String, Object?>{'ok': true};
}

ClusterState _buildMixedCluster({bool winOnline = true}) {
  return ClusterState(
    clusterEpoch: 7,
    primaryDeviceId: 'dev-mac-primary',
    nodes: <ClusterNode>[
      const ClusterNode(
        deviceId: 'dev-mac-primary',
        displayName: 'macpc',
        osLabel: 'macOS arm64',
        nodeTier: 20,
        formFactor: DeviceFormFactor.desktop,
        online: true,
        rttMs: 1,
        isPrimary: true,
        harnessCaps: <String, HarnessCapEntry>{
          'agy': HarnessCapEntry(enabled: true, version: '2.1.0'),
          'claude': HarnessCapEntry(enabled: true, version: '1.2.0'),
        },
      ),
      ClusterNode(
        deviceId: 'dev-win-online',
        displayName: 'desktop-win-01',
        osLabel: 'Windows x64',
        nodeTier: 20,
        formFactor: DeviceFormFactor.desktop,
        online: winOnline,
        rttMs: 4,
        harnessCaps: const <String, HarnessCapEntry>{
          'codex': HarnessCapEntry(enabled: true, version: '0.8.1'),
        },
      ),
      const ClusterNode(
        deviceId: 'dev-offline-host',
        displayName: 'OldLinuxOffline',
        osLabel: 'Linux x64',
        nodeTier: 20,
        formFactor: DeviceFormFactor.desktop,
        online: false,
        rttMs: 0,
        harnessCaps: <String, HarnessCapEntry>{
          'claude': HarnessCapEntry(enabled: true, version: '1.0.0'),
        },
      ),
      const ClusterNode(
        deviceId: 'dev-historical-host',
        displayName: 'PastLaptop',
        osLabel: 'macOS x64',
        nodeTier: 20,
        formFactor: DeviceFormFactor.desktop,
        online: false,
        rttMs: 0,
        harnessCaps: <String, HarnessCapEntry>{},
      ),
      const ClusterNode(
        deviceId: 'dev-no-harness',
        displayName: 'OfficeNoHarness',
        osLabel: 'Windows x64',
        nodeTier: 10,
        formFactor: DeviceFormFactor.desktop,
        online: true,
        rttMs: 6,
        harnessCaps: <String, HarnessCapEntry>{},
      ),
      const ClusterNode(
        deviceId: 'dev-disabled-harness',
        displayName: 'DisabledHarnessPC',
        osLabel: 'Linux x64',
        nodeTier: 20,
        formFactor: DeviceFormFactor.desktop,
        online: true,
        rttMs: 9,
        harnessCaps: <String, HarnessCapEntry>{
          'claude': HarnessCapEntry(enabled: false, version: '1.0.0'),
        },
      ),
      const ClusterNode(
        deviceId: 'dev-iphone-ctrl',
        displayName: 'iPhone 13',
        osLabel: 'iOS',
        nodeTier: RoleTier.portableCtrl,
        formFactor: DeviceFormFactor.phone,
        online: true,
        rttMs: 8,
      ),
      const ClusterNode(
        deviceId: 'dev-ipad-ctrl',
        displayName: 'iPad Air',
        osLabel: 'iPadOS',
        nodeTier: RoleTier.portableCtrl,
        formFactor: DeviceFormFactor.tablet,
        online: true,
        rttMs: 5,
      ),
    ],
    managedByBot: const <int, Set<String>>{},
    auditEntries: const <CrossDeviceAuditEntry>[],
  );
}

Map<String, Object?> _quotaResp({
  required String deviceId,
  required String vendor,
  required double remainingRatio,
  String window = '5h',
}) {
  return <String, Object?>{
    'ok': true,
    'valid': true,
    'status': 'ok',
    'device_id': deviceId,
    'offline': false,
    'vendor': vendor,
    'buckets': <Object?>[
      <String, Object?>{
        'window': window,
        'remaining_ratio': remainingRatio,
        'reset_ms': DateTime.now().millisecondsSinceEpoch + 3600000,
      },
    ],
  };
}

void _expectNoEmojiOrRawErrorCodes(WidgetTester tester) {
  final RegExp emojiRe = RegExp(r'[\u{1F300}-\u{1FAFF}\u{2600}-\u{27BF}]',
      unicode: true);
  final RegExp rawErrRe =
      RegExp(r'DEVICE_OFFLINE|TIMEOUT|BF_CLUSTER_|DM_ERR|-\d{6}');
  for (final Widget w in tester.allWidgets) {
    if (w is Text && w.data != null) {
      expect(emojiRe.hasMatch(w.data!), isFalse,
          reason: 'Unexpected emoji in "${w.data}"');
      expect(rawErrRe.hasMatch(w.data!), isFalse,
          reason: 'Unexpected raw error code in "${w.data}"');
    }
  }
}

void main() {
  group('BF-640 Multi-Host Quota Switcher (Mobile Flutter)', () {
    test('1. PrimaryConnector resolves acct.quota.probe -> 4880 and acct.quota.get -> 4869', () {
      expect(
        PrimaryConnector.resolveLinkId('acct.quota.probe'),
        equals(BfRpcIds.acctQuotaProbe),
      );
      expect(BfRpcIds.acctQuotaProbe, equals(4880));
      expect(
        PrimaryConnector.resolveLinkId('acct.quota.get'),
        equals(BfRpcIds.acctQuotaGet),
      );
      expect(BfRpcIds.acctQuotaGet, equals(4869));
    });

    testWidgets(
      '2. Online+Harness strict filter hides offline, historical, harness-less, disabled-harness & portable nodes',
      (WidgetTester tester) async {
        final _QuotaSpyRpc rpc = _QuotaSpyRpc();
        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(
            rpcClient: rpc,
            extra: <Override>[
              clusterProvider.overrideWith(
                (Ref ref) => ClusterNotifier(
                  _buildMixedCluster(),
                  rpc: ref.read(primaryConnectorProvider),
                ),
              ),
              accountProvider.overrideWith(
                (Ref ref) => AccountNotifier(
                  const AccountState(
                    accountName: 'demo_user',
                    avatarJson: '',
                    enrolled: true,
                    primaryHost: '127.0.0.1',
                    primaryPort: 41689,
                    lanPeers: <LanDiscoveredPeer>[],
                    quotaBuckets: <QuotaBucketItem>[
                      QuotaBucketItem(
                        vendorId: 'agy',
                        vendorLabel: 'Antigravity',
                        windowLabel: '5h',
                        usedRatio: 0.2,
                        remainingLabel: '剩余 80%',
                        resetLabel: '2:00 后重置',
                      ),
                    ],
                  ),
                  rpc: ref.read(primaryConnectorProvider),
                ),
              ),
            ],
          ),
        );
        addTearDown(container.dispose);

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              theme: buildBotFlowTheme(Brightness.light),
              home: const Scaffold(body: QuotaAccordionCard()),
            ),
          ),
        );
        await tester.pumpAndSettle();

        await tester.tap(find.byKey(const Key('quota_accordion_toggle')));
        await tester.pumpAndSettle();

        expect(find.byKey(const Key('mobile_quota_host_switcher')),
            findsOneWidget);
        await tester.tap(find.byKey(const Key('mobile_quota_host_switcher')));
        await tester.pumpAndSettle();

        expect(find.byKey(const Key('mobile_quota_host_list')), findsOneWidget);
        expect(find.byKey(const Key('mobile_quota_host_opt_dev-mac-primary')),
            findsOneWidget);
        expect(find.byKey(const Key('mobile_quota_host_opt_dev-win-online')),
            findsOneWidget);

        // Offline, historical, harness-less, disabled-harness, and portable nodes MUST be hidden.
        expect(find.byKey(const Key('mobile_quota_host_opt_dev-offline-host')),
            findsNothing);
        expect(
            find.byKey(const Key('mobile_quota_host_opt_dev-historical-host')),
            findsNothing);
        expect(find.byKey(const Key('mobile_quota_host_opt_dev-no-harness')),
            findsNothing);
        expect(
            find.byKey(const Key('mobile_quota_host_opt_dev-disabled-harness')),
            findsNothing);
        expect(find.byKey(const Key('mobile_quota_host_opt_dev-iphone-ctrl')),
            findsNothing);
        expect(find.byKey(const Key('mobile_quota_host_opt_dev-ipad-ctrl')),
            findsNothing);
        expect(find.textContaining('OldLinuxOffline'), findsNothing);
        expect(find.textContaining('PastLaptop'), findsNothing);
        expect(find.textContaining('OfficeNoHarness'), findsNothing);
        expect(find.textContaining('DisabledHarnessPC'), findsNothing);
        expect(find.textContaining('iPhone 13'), findsNothing);
        expect(find.textContaining('离线'), findsNothing);
        _expectNoEmojiOrRawErrorCodes(tester);
      },
    );

    testWidgets(
      '3. Host switch isolates target_device_id buckets, uses cached instant switch back, and manual refresh calls 4880 probe',
      (WidgetTester tester) async {
        final _QuotaSpyRpc rpc = _QuotaSpyRpc(
          handler: (String method, Map<String, Object?> params, int? linkId) async {
            final String dev = (params['target_device_id'] ?? '').toString();
            final String vendor = (params['vendor'] ?? '').toString();
            if (dev == 'dev-win-online') {
              return _quotaResp(
                deviceId: 'dev-win-online',
                vendor: vendor.isEmpty ? 'codex' : vendor,
                remainingRatio: method == 'acct.quota.probe' ? 0.42 : 0.55,
                window: '7d',
              );
            }
            return _quotaResp(
              deviceId: 'dev-mac-primary',
              vendor: vendor.isEmpty ? 'agy' : vendor,
              remainingRatio: 0.85,
              window: '5h',
            );
          },
        );
        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(
            rpcClient: rpc,
            extra: <Override>[
              clusterProvider.overrideWith(
                (Ref ref) => ClusterNotifier(
                  _buildMixedCluster(),
                  rpc: ref.read(primaryConnectorProvider),
                ),
              ),
              accountProvider.overrideWith(
                (Ref ref) => AccountNotifier(
                  const AccountState(
                    accountName: 'demo_user',
                    avatarJson: '',
                    enrolled: true,
                    primaryHost: '127.0.0.1',
                    primaryPort: 41689,
                    lanPeers: <LanDiscoveredPeer>[],
                    quotaBuckets: <QuotaBucketItem>[
                      QuotaBucketItem(
                        vendorId: 'agy',
                        vendorLabel: 'Antigravity',
                        windowLabel: '5h',
                        usedRatio: 0.15,
                        remainingLabel: '剩余 85%',
                        resetLabel: '3:10 后重置',
                      ),
                    ],
                  ),
                  rpc: ref.read(primaryConnectorProvider),
                ),
              ),
            ],
          ),
        );
        addTearDown(container.dispose);

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              theme: buildBotFlowTheme(Brightness.light),
              home: const Scaffold(body: QuotaAccordionCard()),
            ),
          ),
        );
        await tester.pumpAndSettle();

        await tester.tap(find.byKey(const Key('quota_accordion_toggle')));
        await tester.pumpAndSettle();
        expect(find.textContaining('Antigravity'), findsOneWidget);

        // Switch macpc -> desktop-win-01
        await tester.tap(find.byKey(const Key('mobile_quota_host_switcher')));
        await tester.pumpAndSettle();
        await tester.tap(
            find.byKey(const Key('mobile_quota_host_opt_dev-win-online')));
        await tester.pumpAndSettle();

        expect(container.read(accountProvider).selectedQuotaDeviceId,
            equals('dev-win-online'));
        expect(
          rpc.calls.any(
            (Map<String, Object?> c) =>
                c['method'] == 'acct.quota.get' &&
                c['linkId'] == BfRpcIds.acctQuotaGet &&
                (c['params']! as Map<String, Object?>)['target_device_id'] ==
                    'dev-win-online',
          ),
          isTrue,
        );
        expect(find.textContaining('OpenAI Codex'), findsOneWidget);
        expect(find.textContaining('剩余 55%'), findsOneWidget);
        expect(find.textContaining('Antigravity'), findsNothing);

        // Manual refresh calls acct.quota.probe (4880) with force:true ONLY for desktop-win-01
        rpc.calls.clear();
        await tester.tap(find.byKey(const Key('quota_refresh_btn')));
        await tester.pumpAndSettle();
        expect(
          rpc.calls.any(
            (Map<String, Object?> c) =>
                c['method'] == 'acct.quota.probe' &&
                c['linkId'] == BfRpcIds.acctQuotaProbe &&
                (c['params']! as Map<String, Object?>)['target_device_id'] ==
                    'dev-win-online' &&
                (c['params']! as Map<String, Object?>)['force'] == true,
          ),
          isTrue,
        );
        expect(find.textContaining('剩余 42%'), findsOneWidget);

        // Switch back desktop-win-01 -> macpc uses cached snapshot immediately (0 extra RPC)
        rpc.calls.clear();
        await tester.tap(find.byKey(const Key('mobile_quota_host_switcher')));
        await tester.pumpAndSettle();
        await tester.tap(
            find.byKey(const Key('mobile_quota_host_opt_dev-mac-primary')));
        await tester.pumpAndSettle();

        expect(rpc.calls, isEmpty);
        expect(find.textContaining('Antigravity'), findsOneWidget);
        expect(find.textContaining('剩余 85%'), findsOneWidget);
        expect(find.textContaining('OpenAI Codex'), findsNothing);
      },
    );

    testWidgets(
      '4. Mid-session disconnect auto-falls back to Primary online harness host and refreshes',
      (WidgetTester tester) async {
        final _QuotaSpyRpc rpc = _QuotaSpyRpc(
          handler: (String method, Map<String, Object?> params, int? linkId) async {
            final String dev = (params['target_device_id'] ?? '').toString();
            final String vendor = (params['vendor'] ?? '').toString();
            if (dev == 'dev-win-online') {
              return _quotaResp(
                deviceId: 'dev-win-online',
                vendor: 'codex',
                remainingRatio: 0.60,
              );
            }
            return _quotaResp(
              deviceId: 'dev-mac-primary',
              vendor: vendor == 'claude' ? 'claude' : 'agy',
              remainingRatio: vendor == 'claude' ? 0.83 : 0.91,
            );
          },
        );
        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(
            rpcClient: rpc,
            extra: <Override>[
              clusterProvider.overrideWith(
                (Ref ref) => ClusterNotifier(
                  _buildMixedCluster(winOnline: true),
                  rpc: ref.read(primaryConnectorProvider),
                ),
              ),
              accountProvider.overrideWith(
                (Ref ref) => AccountNotifier(
                  const AccountState(
                    accountName: 'demo_user',
                    avatarJson: '',
                    enrolled: true,
                    primaryHost: '127.0.0.1',
                    primaryPort: 41689,
                    lanPeers: <LanDiscoveredPeer>[],
                    quotaBuckets: <QuotaBucketItem>[
                      QuotaBucketItem(
                        vendorId: 'agy',
                        vendorLabel: 'Antigravity',
                        windowLabel: '5h',
                        usedRatio: 0.25,
                        remainingLabel: '剩余 75%',
                        resetLabel: '1:30 后重置',
                      ),
                    ],
                  ),
                  rpc: ref.read(primaryConnectorProvider),
                ),
              ),
            ],
          ),
        );
        addTearDown(container.dispose);

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              theme: buildBotFlowTheme(Brightness.light),
              home: const Scaffold(body: QuotaAccordionCard()),
            ),
          ),
        );
        await tester.pumpAndSettle();

        await tester.tap(find.byKey(const Key('quota_accordion_toggle')));
        await tester.pumpAndSettle();

        // Select desktop-win-01 while online.
        await tester.tap(find.byKey(const Key('mobile_quota_host_switcher')));
        await tester.pumpAndSettle();
        await tester.tap(
            find.byKey(const Key('mobile_quota_host_opt_dev-win-online')));
        await tester.pumpAndSettle();
        expect(container.read(accountProvider).selectedQuotaDeviceId,
            equals('dev-win-online'));
        expect(find.textContaining('OpenAI Codex'), findsOneWidget);

        // desktop-win-01 drops offline mid-session -> only macpc remains online with harness.
        rpc.calls.clear();
        container
            .read(clusterProvider.notifier)
            .replaceState(_buildMixedCluster(winOnline: false));
        await tester.pumpAndSettle();

        // Auto-fell back to dev-mac-primary and refreshed its quota!
        expect(container.read(accountProvider).selectedQuotaDeviceId,
            equals('dev-mac-primary'));
        expect(
          rpc.calls.any(
            (Map<String, Object?> c) =>
                c['method'] == 'acct.quota.get' &&
                (c['params']! as Map<String, Object?>)['target_device_id'] ==
                    'dev-mac-primary',
          ),
          isTrue,
        );
        // Single-host compact mode now active (0 dropdown, 0 desktop-win-01, 0 offline label).
        expect(find.byKey(const Key('mobile_quota_host_single')),
            findsOneWidget);
        expect(find.byKey(const Key('mobile_quota_host_switcher')),
            findsNothing);
        expect(find.byKey(const Key('mobile_quota_host_list')), findsNothing);
        expect(find.textContaining('desktop-win-01'), findsNothing);
        expect(find.textContaining('离线'), findsNothing);
        expect(find.textContaining('剩余 91%'), findsOneWidget);
        expect(find.textContaining('剩余 83%'), findsOneWidget);
        _expectNoEmojiOrRawErrorCodes(tester);
      },
    );

    test(
      '5. Race-free switching drops slow out-of-order response from active view and rejects device_id mismatch',
      () async {
        final Completer<Map<String, Object?>> slowWinCompleter =
            Completer<Map<String, Object?>>();
        final _QuotaSpyRpc rpc = _QuotaSpyRpc(
          handler: (String method, Map<String, Object?> params, int? linkId) {
            final String dev = (params['target_device_id'] ?? '').toString();
            if (dev == 'dev-win-online') {
              return slowWinCompleter.future;
            }
            return Future<Map<String, Object?>>.value(
              _quotaResp(
                deviceId: 'dev-mac-primary',
                vendor: 'agy',
                remainingRatio: 0.88,
              ),
            );
          },
        );
        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(
            rpcClient: rpc,
            extra: <Override>[
              accountProvider.overrideWith(
                (Ref ref) => AccountNotifier(
                  const AccountState(
                    accountName: 'demo_user',
                    avatarJson: '',
                    enrolled: true,
                    primaryHost: '127.0.0.1',
                    primaryPort: 41689,
                    lanPeers: <LanDiscoveredPeer>[],
                    selectedQuotaDeviceId: 'dev-mac-primary',
                    quotaBuckets: <QuotaBucketItem>[
                      QuotaBucketItem(
                        vendorId: 'agy',
                        vendorLabel: 'Antigravity',
                        windowLabel: '5h',
                        usedRatio: 0.12,
                        remainingLabel: '剩余 88%',
                        resetLabel: '2:00 后重置',
                      ),
                    ],
                    quotaBucketsByDevice: <String, List<QuotaBucketItem>>{
                      'dev-mac-primary': <QuotaBucketItem>[
                        QuotaBucketItem(
                          vendorId: 'agy',
                          vendorLabel: 'Antigravity',
                          windowLabel: '5h',
                          usedRatio: 0.12,
                          remainingLabel: '剩余 88%',
                          resetLabel: '2:00 后重置',
                        ),
                      ],
                    },
                  ),
                  rpc: ref.read(primaryConnectorProvider),
                ),
              ),
            ],
          ),
        );
        addTearDown(container.dispose);

        final AccountNotifier notifier =
            container.read(accountProvider.notifier);

        // Start slow switch to desktop-win-01, then immediately switch back to macpc.
        final Future<void> slowSwitch = notifier.selectQuotaDevice(
          'dev-win-online',
          vendors: const <String>['codex'],
          isOnline: true,
        );
        await notifier.selectQuotaDevice(
          'dev-mac-primary',
          vendors: const <String>['agy'],
          isOnline: true,
        );

        // Resolve slow desktop-win-01 response AFTER macpc is active again.
        slowWinCompleter.complete(
          _quotaResp(
            deviceId: 'dev-win-online',
            vendor: 'codex',
            remainingRatio: 0.33,
          ),
        );
        await slowSwitch;

        final AccountState after = container.read(accountProvider);
        expect(after.selectedQuotaDeviceId, equals('dev-mac-primary'));
        // Active buckets remain macpc's Antigravity (zero cross-talk!).
        expect(after.activeQuotaBuckets.length, equals(1));
        expect(after.activeQuotaBuckets.first.vendorId, equals('agy'));
        // Isolated cache cleanly received desktop-win-01's late snapshot.
        expect(after.quotaBucketsByDevice['dev-win-online']?.first.vendorId,
            equals('codex'));
      },
    );

    test(
      '6. Mid-flight offline RPC response triggers automatic fallback to Primary online host',
      () async {
        final _QuotaSpyRpc rpc = _QuotaSpyRpc(
          handler: (String method, Map<String, Object?> params, int? linkId) async {
            final String dev = (params['target_device_id'] ?? '').toString();
            if (dev == 'dev-win-online') {
              return <String, Object?>{
                'ok': true,
                'device_id': 'dev-win-online',
                'offline': true,
                'data_source': 'offline',
                'error_code': 'DEVICE_OFFLINE',
                'buckets': const <Object?>[],
              };
            }
            return _quotaResp(
              deviceId: 'dev-mac-primary',
              vendor: 'agy',
              remainingRatio: 0.77,
            );
          },
        );
        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(
            rpcClient: rpc,
            extra: <Override>[
              accountProvider.overrideWith(
                (Ref ref) => AccountNotifier(
                  const AccountState(
                    accountName: 'demo_user',
                    avatarJson: '',
                    enrolled: true,
                    primaryHost: '127.0.0.1',
                    primaryPort: 41689,
                    lanPeers: <LanDiscoveredPeer>[],
                    selectedQuotaDeviceId: 'dev-win-online',
                    quotaBuckets: <QuotaBucketItem>[],
                  ),
                  rpc: ref.read(primaryConnectorProvider),
                ),
              ),
            ],
          ),
        );
        addTearDown(container.dispose);

        await container.read(accountProvider.notifier).refreshQuota(
              targetDeviceId: 'dev-win-online',
              force: true,
              vendors: const <String>['codex'],
              fallbackDeviceId: 'dev-mac-primary',
              fallbackVendors: const <String>['agy'],
            );

        final AccountState state = container.read(accountProvider);
        expect(state.selectedQuotaDeviceId, equals('dev-mac-primary'));
        expect(state.activeQuotaBuckets.length, equals(1));
        expect(state.activeQuotaBuckets.first.vendorId, equals('agy'));
        expect(state.activeQuotaBuckets.first.remainingLabel, equals('剩余 77%'));
      },
    );

    testWidgets(
      '7. QuotaUsagePopover stays locked at 268px, filters online+harness hosts, and switches cleanly',
      (WidgetTester tester) async {
        tester.view.physicalSize = const Size(1180, 820);
        tester.view.devicePixelRatio = 1.0;
        addTearDown(tester.view.reset);

        final _QuotaSpyRpc rpc = _QuotaSpyRpc(
          handler: (String method, Map<String, Object?> params, int? linkId) async {
            final String dev = (params['target_device_id'] ?? '').toString();
            if (dev == 'dev-win-online') {
              return _quotaResp(
                deviceId: 'dev-win-online',
                vendor: 'codex',
                remainingRatio: 0.64,
              );
            }
            return _quotaResp(
              deviceId: 'dev-mac-primary',
              vendor: 'agy',
              remainingRatio: 0.80,
            );
          },
        );
        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(
            rpcClient: rpc,
            extra: <Override>[
              clusterProvider.overrideWith(
                (Ref ref) => ClusterNotifier(
                  _buildMixedCluster(winOnline: true),
                  rpc: ref.read(primaryConnectorProvider),
                ),
              ),
              accountProvider.overrideWith(
                (Ref ref) => AccountNotifier(
                  const AccountState(
                    accountName: 'demo_user',
                    avatarJson: '',
                    enrolled: true,
                    primaryHost: '127.0.0.1',
                    primaryPort: 41689,
                    lanPeers: <LanDiscoveredPeer>[],
                    quotaBuckets: <QuotaBucketItem>[
                      QuotaBucketItem(
                        vendorId: 'agy',
                        vendorLabel: 'Antigravity',
                        windowLabel: '5h',
                        usedRatio: 0.20,
                        remainingLabel: '剩余 80%',
                        resetLabel: '2:00 后重置',
                      ),
                    ],
                  ),
                  rpc: ref.read(primaryConnectorProvider),
                ),
              ),
            ],
          ),
        );
        addTearDown(container.dispose);

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              theme: buildBotFlowTheme(Brightness.dark),
              home: Scaffold(
                body: Builder(
                  builder: (BuildContext ctx) => Align(
                    alignment: Alignment.bottomLeft,
                    child: TextButton(
                      key: const Key('open_quota_popover_test_btn'),
                      onPressed: () => QuotaUsagePopover.show(ctx),
                      child: const Text('额度'),
                    ),
                  ),
                ),
              ),
            ),
          ),
        );
        await tester.pumpAndSettle();

        await tester.tap(find.byKey(const Key('open_quota_popover_test_btn')));
        await tester.pumpAndSettle();

        final Size popSize =
            tester.getSize(find.byKey(const Key('quota_usage_popover')));
        expect(popSize.width, equals(QuotaUsagePopover.popoverWidth));

        await tester.tap(find.byKey(const Key('mobile_quota_host_switcher')));
        await tester.pumpAndSettle();
        expect(find.byKey(const Key('mobile_quota_host_opt_dev-mac-primary')),
            findsOneWidget);
        expect(find.byKey(const Key('mobile_quota_host_opt_dev-win-online')),
            findsOneWidget);
        expect(find.byKey(const Key('mobile_quota_host_opt_dev-offline-host')),
            findsNothing);
        expect(find.byKey(const Key('mobile_quota_host_opt_dev-no-harness')),
            findsNothing);

        await tester.tap(
            find.byKey(const Key('mobile_quota_host_opt_dev-win-online')));
        await tester.pumpAndSettle();
        expect(find.textContaining('OpenAI Codex'), findsOneWidget);
        expect(find.textContaining('剩余 64%'), findsOneWidget);
        expect(find.textContaining('OfficeNoHarness'), findsNothing);
        expect(find.textContaining('离线'), findsNothing);

        // Mid-session disconnect inside QuotaUsagePopover auto-falls back to Primary
        // online harness host, switches to single-host compact mode, and closes menu.
        container
            .read(clusterProvider.notifier)
            .replaceState(_buildMixedCluster(winOnline: false));
        await tester.pumpAndSettle();
        expect(container.read(accountProvider).selectedQuotaDeviceId,
            equals('dev-mac-primary'));
        expect(find.byKey(const Key('mobile_quota_host_single')),
            findsOneWidget);
        expect(find.byKey(const Key('mobile_quota_host_switcher')),
            findsNothing);
        expect(find.byKey(const Key('mobile_quota_host_list')), findsNothing);
        expect(find.textContaining('desktop-win-01'), findsNothing);
        expect(find.textContaining('Antigravity'), findsOneWidget);
        _expectNoEmojiOrRawErrorCodes(tester);
      },
    );

    test(
      '8. resolveEligibleQuotaNodes strictly excludes managed_only/offline/portable and sorts Primary then alphabetical',
      () {
        const ClusterState cluster = ClusterState(
          clusterEpoch: 9,
          primaryDeviceId: 'dev-mac-primary',
          nodes: <ClusterNode>[
            ClusterNode(
              deviceId: 'dev-z-win',
              displayName: 'ZetaPC',
              osLabel: 'Windows x64',
              nodeTier: 20,
              formFactor: DeviceFormFactor.desktop,
              online: true,
              rttMs: 5,
              harnessCaps: <String, HarnessCapEntry>{
                'codex': HarnessCapEntry(enabled: true),
              },
            ),
            ClusterNode(
              deviceId: 'dev-managed-only',
              displayName: 'ManagedOnlyWin',
              osLabel: 'Windows x64',
              nodeTier: RoleTier.laptop,
              formFactor: DeviceFormFactor.desktop,
              online: true,
              rttMs: 3,
              harnessCaps: <String, HarnessCapEntry>{},
            ),
            ClusterNode(
              deviceId: 'dev-a-linux',
              displayName: 'AlphaSrv',
              osLabel: 'Linux x64',
              nodeTier: RoleTier.alwaysOnServer,
              formFactor: DeviceFormFactor.desktop,
              online: true,
              rttMs: 7,
              harnessCaps: <String, HarnessCapEntry>{
                'claude': HarnessCapEntry(enabled: true),
              },
            ),
            ClusterNode(
              deviceId: 'dev-mac-primary',
              displayName: 'macpc',
              osLabel: 'macOS arm64',
              nodeTier: RoleTier.workstation,
              formFactor: DeviceFormFactor.desktop,
              online: true,
              rttMs: 1,
              isPrimary: true,
              harnessCaps: <String, HarnessCapEntry>{
                'agy': HarnessCapEntry(enabled: true),
              },
            ),
            ClusterNode(
              deviceId: 'dev-offline-srv',
              displayName: 'OfflineSrv',
              osLabel: 'Linux x64',
              nodeTier: RoleTier.alwaysOnServer,
              formFactor: DeviceFormFactor.desktop,
              online: false,
              rttMs: 0,
              harnessCaps: <String, HarnessCapEntry>{
                'claude': HarnessCapEntry(enabled: true),
              },
            ),
          ],
          managedByBot: <int, Set<String>>{},
          auditEntries: <CrossDeviceAuditEntry>[],
        );

        final List<ClusterNode> eligible = resolveEligibleQuotaNodes(cluster);
        expect(
          eligible.map((ClusterNode n) => n.deviceId).toList(),
          equals(<String>['dev-mac-primary', 'dev-a-linux', 'dev-z-win']),
        );
      },
    );

    test(
      '9. [P1-1 STALE-OVERWRITE] Same-device out-of-order refreshQuota ignores late slow response in cache & active view',
      () async {
        final Completer<Map<String, Object?>> slowReq1 =
            Completer<Map<String, Object?>>();
        final Completer<Map<String, Object?>> fastReq2 =
            Completer<Map<String, Object?>>();
        int callCount = 0;

        final _QuotaSpyRpc rpc = _QuotaSpyRpc(
          handler: (String method, Map<String, Object?> params, int? linkId) {
            callCount += 1;
            return callCount == 1 ? slowReq1.future : fastReq2.future;
          },
        );
        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(
            rpcClient: rpc,
            extra: <Override>[
              accountProvider.overrideWith(
                (Ref ref) => AccountNotifier(
                  const AccountState(
                    accountName: 'demo_user',
                    avatarJson: '',
                    enrolled: true,
                    primaryHost: '127.0.0.1',
                    primaryPort: 41689,
                    lanPeers: <LanDiscoveredPeer>[],
                    selectedQuotaDeviceId: 'dev-win-online',
                    quotaBuckets: <QuotaBucketItem>[],
                  ),
                  rpc: ref.read(primaryConnectorProvider),
                ),
              ),
            ],
          ),
        );
        addTearDown(container.dispose);

        final AccountNotifier notifier =
            container.read(accountProvider.notifier);

        // Fire two overlapping refreshes for the SAME device.
        final Future<void> r1 = notifier.refreshQuota(
          targetDeviceId: 'dev-win-online',
          force: false,
          vendors: const <String>['codex'],
        );
        final Future<void> r2 = notifier.refreshQuota(
          targetDeviceId: 'dev-win-online',
          force: true,
          vendors: const <String>['codex'],
        );

        // Newer request #2 completes first with fresh 78% remaining.
        fastReq2.complete(
          _quotaResp(
            deviceId: 'dev-win-online',
            vendor: 'codex',
            remainingRatio: 0.78,
            window: '7d',
          ),
        );
        await r2;

        final AccountState afterFresh = container.read(accountProvider);
        expect(afterFresh.activeQuotaBuckets.length, equals(1));
        expect(afterFresh.activeQuotaBuckets.first.remainingLabel,
            equals('剩余 78%'));
        expect(afterFresh.isQuotaDeviceOffline('dev-win-online'), isFalse);

        // Older slow request #1 completes late with stale 12% remaining -> MUST be ignored!
        slowReq1.complete(
          _quotaResp(
            deviceId: 'dev-win-online',
            vendor: 'codex',
            remainingRatio: 0.12,
            window: '5h',
          ),
        );
        await r1;

        final AccountState afterStale = container.read(accountProvider);
        expect(afterStale.activeQuotaBuckets.length, equals(1));
        expect(afterStale.activeQuotaBuckets.first.remainingLabel,
            equals('剩余 78%'));
        expect(
          afterStale.quotaBucketsByDevice['dev-win-online']?.first
              .remainingLabel,
          equals('剩余 78%'),
        );
        expect(afterStale.isQuotaDeviceOffline('dev-win-online'), isFalse);
        expect(afterStale.quotaRefreshing, isFalse);
      },
    );

    test(
      '10. [P1-2 RESYNC-CLOBBER] applySyncedAccount without quotaDeviceId preserves selected remote host cache & live view',
      () {
        final _QuotaSpyRpc rpc = _QuotaSpyRpc();
        const QuotaBucketItem remoteBucket = QuotaBucketItem(
          vendorId: 'codex',
          vendorLabel: 'OpenAI Codex',
          windowLabel: '7d',
          usedRatio: 0.45,
          remainingLabel: '剩余 55%',
          resetLabel: '4:00 后重置',
        );
        const QuotaBucketItem primaryBucket = QuotaBucketItem(
          vendorId: 'agy',
          vendorLabel: 'Antigravity',
          windowLabel: '5h',
          usedRatio: 0.10,
          remainingLabel: '剩余 90%',
          resetLabel: '1:00 后重置',
        );

        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(
            rpcClient: rpc,
            extra: <Override>[
              accountProvider.overrideWith(
                (Ref ref) => AccountNotifier(
                  const AccountState(
                    accountName: 'demo_user',
                    avatarJson: '',
                    enrolled: true,
                    primaryHost: '127.0.0.1',
                    primaryPort: 41689,
                    lanPeers: <LanDiscoveredPeer>[],
                    selectedQuotaDeviceId: 'dev-win-online',
                    quotaBuckets: <QuotaBucketItem>[remoteBucket],
                    quotaBucketsByDevice: <String, List<QuotaBucketItem>>{
                      'dev-win-online': <QuotaBucketItem>[remoteBucket],
                    },
                  ),
                  rpc: ref.read(primaryConnectorProvider),
                ),
              ),
            ],
          ),
        );
        addTearDown(container.dispose);

        // Background Primary resync omits quotaDeviceId while desktop-win-01 is selected.
        container.read(accountProvider.notifier).applySyncedAccount(
              quotaBuckets: const <QuotaBucketItem>[primaryBucket],
            );

        final AccountState after = container.read(accountProvider);
        expect(after.selectedQuotaDeviceId, equals('dev-win-online'));
        // Active view and desktop-win-01 cache remain strictly untouched.
        expect(after.activeQuotaBuckets.length, equals(1));
        expect(after.activeQuotaBuckets.first.vendorId, equals('codex'));
        expect(after.activeQuotaBuckets.first.remainingLabel, equals('剩余 55%'));
        expect(
          after.quotaBucketsByDevice['dev-win-online']?.first.vendorId,
          equals('codex'),
        );
        // Primary fallback slot '' receives the unkeyed sync cleanly.
        expect(after.quotaBucketsByDevice['']?.first.vendorId, equals('agy'));
      },
    );

    test(
      '11. [P1-3 ALL-OFFLINE-LEAK] reconcileQuotaDeviceWithOnlineHosts clears quotaBuckets & "" cache when all hosts drop',
      () async {
        final _QuotaSpyRpc rpc = _QuotaSpyRpc();
        const QuotaBucketItem staleRemote = QuotaBucketItem(
          vendorId: 'codex',
          vendorLabel: 'OpenAI Codex',
          windowLabel: '7d',
          usedRatio: 0.40,
          remainingLabel: '剩余 60%',
          resetLabel: '2:00 后重置',
        );
        const QuotaBucketItem staleDefault = QuotaBucketItem(
          vendorId: 'agy',
          vendorLabel: 'Antigravity',
          windowLabel: '5h',
          usedRatio: 0.20,
          remainingLabel: '剩余 80%',
          resetLabel: '1:00 后重置',
        );

        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(
            rpcClient: rpc,
            extra: <Override>[
              accountProvider.overrideWith(
                (Ref ref) => AccountNotifier(
                  const AccountState(
                    accountName: 'demo_user',
                    avatarJson: '',
                    enrolled: true,
                    primaryHost: '127.0.0.1',
                    primaryPort: 41689,
                    lanPeers: <LanDiscoveredPeer>[],
                    selectedQuotaDeviceId: 'dev-win-online',
                    quotaBuckets: <QuotaBucketItem>[staleRemote],
                    quotaBucketsByDevice: <String, List<QuotaBucketItem>>{
                      '': <QuotaBucketItem>[staleDefault],
                      'dev-win-online': <QuotaBucketItem>[staleRemote],
                    },
                  ),
                  rpc: ref.read(primaryConnectorProvider),
                ),
              ),
            ],
          ),
        );
        addTearDown(container.dispose);

        final bool reconciled = await container
            .read(accountProvider.notifier)
            .reconcileQuotaDeviceWithOnlineHosts(
              onlineHarnessDeviceIds: const <String>[],
              fallbackDeviceId: '',
            );

        expect(reconciled, isTrue);
        final AccountState after = container.read(accountProvider);
        expect(after.selectedQuotaDeviceId, isEmpty);
        expect(after.quotaBuckets, isEmpty);
        expect(after.quotaBucketsByDevice.containsKey(''), isFalse);
        expect(after.activeQuotaBuckets, isEmpty);
        expect(after.quotaRefreshing, isFalse);
      },
    );

    test(
      '12. Sticky offline flag clears on non-offline successful empty-buckets response',
      () async {
        final _QuotaSpyRpc rpc = _QuotaSpyRpc(
          handler: (String method, Map<String, Object?> params, int? linkId) async {
            return const <String, Object?>{
              'ok': true,
              'device_id': 'dev-win-online',
              'offline': false,
              'buckets': <Object?>[],
            };
          },
        );
        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(
            rpcClient: rpc,
            extra: <Override>[
              accountProvider.overrideWith(
                (Ref ref) => AccountNotifier(
                  const AccountState(
                    accountName: 'demo_user',
                    avatarJson: '',
                    enrolled: true,
                    primaryHost: '127.0.0.1',
                    primaryPort: 41689,
                    lanPeers: <LanDiscoveredPeer>[],
                    selectedQuotaDeviceId: 'dev-win-online',
                    quotaBuckets: <QuotaBucketItem>[],
                    quotaOfflineByDevice: <String, bool>{
                      'dev-win-online': true,
                    },
                  ),
                  rpc: ref.read(primaryConnectorProvider),
                ),
              ),
            ],
          ),
        );
        addTearDown(container.dispose);

        expect(
          container.read(accountProvider).isQuotaDeviceOffline('dev-win-online'),
          isTrue,
        );

        await container.read(accountProvider.notifier).refreshQuota(
              targetDeviceId: 'dev-win-online',
              force: false,
              vendors: const <String>['codex'],
            );

        final AccountState after = container.read(accountProvider);
        expect(after.isQuotaDeviceOffline('dev-win-online'), isFalse);
        expect(after.quotaOfflineByDevice['dev-win-online'], isFalse);
        expect(after.quotaRefreshing, isFalse);
      },
    );
  });
}
