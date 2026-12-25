import 'dart:async';

import 'package:flutter/foundation.dart'
    show TargetPlatform, defaultTargetPlatform, kIsWeb;
// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter/services.dart'
    show SystemChrome, SystemUiMode, SystemUiOverlayStyle;
import 'package:flutter_riverpod/flutter_riverpod.dart';

import 'layouts/adaptive_shell.dart';
import 'plat/audio_record_channel.dart';
import 'plat/lifecycle_privacy_channel.dart';
import 'plat/notification_channel.dart';
import 'plat/secure_storage_channel.dart';
import 'shared/diag/frame_jank_observer.dart';
import 'shared/media/remote_media_controller.dart';
import 'shared/proto/gen/rpc.gen.dart';
import 'shared/proto/gen/vendors.gen.dart';
import 'shared/proto/gen/wire.gen.dart';
import 'shared/proto/primary_connector.dart';
import 'shared/state/app_providers.dart';
import 'shared/state/chat_state.dart';
import 'shared/state/primary_session_controller.dart';
import 'shared/state/todos_tasks_state.dart';
import 'shared/state/workspace_state.dart';
import 'shared/theme/bf_theme_tokens.dart';
import 'shared/widgets/startup_splash_overlay.dart';

/// Contract metadata summary consumed by smoke diagnostics and unit tests.
String portableContractSummary() {
  return 'BotFlow portable v$rpcApiVersion '
      'proto=$wireCurrentProtoVer '
      'tier=${RoleTier.portableCtrl} '
      'vendors=${bfVendors.length} '
      'switchLink=${BfRpcIds.botExecDeviceSwitch} '
      'sensitiveCount=${bfSensitiveLinkIds.length}';
}

Future<void> main() async {
  WidgetsFlutterBinding.ensureInitialized();
  if (!kIsWeb && defaultTargetPlatform == TargetPlatform.android) {
    unawaited(SystemChrome.setEnabledSystemUIMode(SystemUiMode.edgeToEdge));
  }
  final SecureStorageChannel storage = SecureStorageChannel();
  final List<Object?> preloaded = await Future.wait<Object?>(<Future<Object?>>[
    ThemeModeNotifier.loadSavedThemeMode(
      storage,
      timeout: ThemeModeNotifier.coldStartLoadTimeout,
    ),
    SystemNoticeModeNotifier.loadSavedMode(
      storage,
      timeout: SystemNoticeModeNotifier.coldStartLoadTimeout,
    ),
    BotsTreeExpandNotifier.loadSavedState(
      storage,
      timeout: BotsTreeExpandNotifier.coldStartLoadTimeout,
    ),
  ]);
  final ThemeMode? savedTheme = preloaded[0] as ThemeMode?;
  final SystemNoticeDisplayMode? savedSysNotice =
      preloaded[1] as SystemNoticeDisplayMode?;
  final BotsTreeExpandState? savedTreeExpand =
      preloaded[2] as BotsTreeExpandState?;
  runApp(
    ProviderScope(
      overrides: <Override>[
        if (savedTheme != null)
          preloadedThemeModeProvider.overrideWithValue(savedTheme),
        if (savedSysNotice != null)
          preloadedSystemNoticeModeProvider.overrideWithValue(savedSysNotice),
        if (savedTreeExpand != null)
          preloadedBotsTreeExpandProvider.overrideWithValue(savedTreeExpand),
      ],
      child: const BotFlowPortableApp(),
    ),
  );
}

/// Root Flutter application supporting Light / Dark / System 3-mode neutral theme,
/// AUD-15 lifecycle emergency kill, automatic live
/// [PrimaryConnector] push-bridge binding, and `< 720dp / >= 720dp` [AdaptiveShell].
class BotFlowPortableApp extends ConsumerStatefulWidget {
  const BotFlowPortableApp({super.key});

  @override
  ConsumerState<BotFlowPortableApp> createState() => _BotFlowPortableAppState();
}

class _BotFlowPortableAppState extends ConsumerState<BotFlowPortableApp>
    with WidgetsBindingObserver {
  final ClientFrameJankObserver _jankObserver = ClientFrameJankObserver();
  VoidCallback? _pushBridgeTeardown;
  ProviderSubscription<ApprovalsState>? _approvalsSub;
  PortableNotificationService? _notifSvc;
  bool _bootSplashVisible = false;
  bool _resumeRefreshInFlight = false;
  DateTime? _lastResumeRefreshCompletedAt;

  void _handleNotificationTap(PortableNotificationRoute route) {
    if (!mounted || !ref.read(accountProvider).enrolled) {
      return;
    }
    if (route.routeKind == 'approval') {
      // P2-1: Exit any full-screen chat first before switching to Tab 1 Approvals.
      ref.read(phoneFullScreenConvIdProvider.notifier).state = null;
      ref.read(phoneTabIndexProvider.notifier).state = 1;
      return;
    }
    if (route.routeKind == 'message' && route.convId > 0) {
      unawaited(
        ref
            .read(portableNotificationServiceProvider)
            .cancelMessageNotification(route.convId),
      );
      ref.read(chatProvider.notifier).selectConversation(route.convId);
      ref.read(phoneFullScreenConvIdProvider.notifier).state = route.convId;
    }
  }

  Future<void> _refreshOnForegroundResume() async {
    if (_resumeRefreshInFlight || !mounted || !ref.read(accountProvider).enrolled) {
      return;
    }
    final DateTime now = DateTime.now();
    if (_lastResumeRefreshCompletedAt != null &&
        now.difference(_lastResumeRefreshCompletedAt!) <
            const Duration(milliseconds: 500)) {
      return;
    }
    _resumeRefreshInFlight = true;
    try {
      final PrimarySessionController sessionCtrl =
          ref.read(primarySessionControllerProvider);
      final int? fullScreenConvId = ref.read(phoneFullScreenConvIdProvider);
      final ChatNotifier chatNotifier = ref.read(chatProvider.notifier);
      final WorkspaceState wsNow = ref.read(workspaceProvider);
      final int activeConvId = (fullScreenConvId != null && fullScreenConvId > 0)
          ? fullScreenConvId
          : (chatNotifier.activeConvId > 0
              ? chatNotifier.activeConvId
              : (wsNow.selectedConvId ?? 0));
      final ChatVisibilityGate gate = ref.read(chatVisibilityGateProvider);
      if (!gate.botSpaceOpen && fullScreenConvId != null && fullScreenConvId > 0) {
        if (gate.isChatForegroundVisible) {
          gate.syncFromWorkspace(wsNow, convIdOverride: fullScreenConvId);
        } else {
          final ({int botId, Set<int> convIds}) targets =
              resolveVisibleTargetsForPerspective(
            ws: wsNow,
            activeConvId: fullScreenConvId,
            perspective: wsNow.perspective,
          );
          gate.setForegroundPerspective(
            visible: targets.convIds.isNotEmpty || targets.botId > 0,
            perspective: wsNow.perspective,
            convId: fullScreenConvId,
            botId: targets.botId,
            visibleConvIds: targets.convIds,
          );
        }
      }
      bool reconnected = false;
      final PortableRpcClient rpc = ref.read(primaryConnectorProvider);
      if (rpc is PrimaryConnector) {
        final bool hadBgResume = rpc.isForegroundResumeInFlight;
        final bool resumedFromBg = await rpc.waitForForegroundResume();
        if (!mounted) {
          return;
        }
        if (hadBgResume) {
          if (resumedFromBg) {
            reconnected = true;
          } else if (!rpc.isConnected) {
            return;
          }
        } else if (!rpc.isConnected) {
          reconnected = await sessionCtrl.resumeIfDisconnected();
          if (!mounted) {
            return;
          }
          if (!reconnected && !rpc.isConnected) {
            return;
          }
        }
      } else {
        reconnected = await sessionCtrl.resumeIfDisconnected();
        if (!mounted) {
          return;
        }
      }
      if (!reconnected) {
        final Set<int> visibleIds = gate.visibleConvIds;
        if (!gate.isChatForegroundVisible || visibleIds.isEmpty) {
          chatNotifier.clearBackgroundStreamsExcept(0);
          ref.read(streamTimelineProvider.notifier).clearLiveConvsExcept(0);
        } else {
          for (final int cid in visibleIds) {
            if (cid == activeConvId || gate.needsHydrate(cid)) {
              final String botName = wsNow.botForConversationId(cid)?.name ??
                  wsNow.botById(wsNow.selectedBotId)?.name ??
                  'Bot';
              await chatNotifier.loadHistory(
                convId: cid,
                botDisplayName: botName,
              );
              gate.clearNeedsHydrate(cid);
            }
          }
        }
        if (mounted) {
          await sessionCtrl.syncAllFromCore();
        }
      }
      if (mounted && ref.read(clusterProvider).isFollowerAttached) {
        unawaited(
          ref
              .read(portablePrimaryRedirectorProvider)
              .maybeRedirectFromFollower(reason: 'resume'),
        );
      }
    } on Object {
      // Non-fatal: transient resume refresh errors keep current UI intact.
    } finally {
      _resumeRefreshInFlight = false;
      _lastResumeRefreshCompletedAt = DateTime.now();
    }
  }

  @override
  void initState() {
    super.initState();
    WidgetsBinding.instance.addObserver(this);
    _jankObserver.start();
    final PortableNotificationService notifSvc =
        ref.read(portableNotificationServiceProvider);
    _notifSvc = notifSvc;
    notifSvc.bindTapHandler(_handleNotificationTap);
    _approvalsSub = ref.listenManual<ApprovalsState>(
      approvalsProvider,
      (ApprovalsState? prev, ApprovalsState next) {
        unawaited(
          notifSvc.syncActiveApprovals(
            todos: next.todos,
            decisions: next.decisions,
          ),
        );
        final CrossDeviceAlertEvent? curAlert =
            ref.read(crossDeviceAlertProvider);
        if (PortableNotificationService.shouldClearStaleAlert(
          curAlert,
          todos: next.todos,
          decisions: next.decisions,
        )) {
          ref.read(crossDeviceAlertProvider.notifier).state = null;
        }
      },
    );
    final PortableRpcClient rpc = ref.read(primaryConnectorProvider);
    if (rpc is PrimaryConnector) {
      _pushBridgeTeardown = bindPrimaryConnectorPushBridge(
        connector: rpc,
        chatNotifier: ref.read(chatProvider.notifier),
        workspaceNotifier: ref.read(workspaceProvider.notifier),
        presenceNotifier: ref.read(presenceProvider.notifier),
        todosTasksNotifier: ref.read(todosTasksProvider.notifier),
        modelVisibilityNotifier: ref.read(modelVisibilityProvider.notifier),
        catalogModelsNotifier: ref.read(catalogModelsProvider.notifier),
        voiceAsrNotifier: ref.read(voiceAsrProvider.notifier),
        clusterNotifier: ref.read(clusterProvider.notifier),
        onClusterPrimaryRedirectCheck: () {
          if (mounted) {
            unawaited(
              ref
                  .read(portablePrimaryRedirectorProvider)
                  .maybeRedirectFromFollower(reason: 'topic_dev', urgent: true),
            );
          }
        },
        visibilityGate: ref.read(chatVisibilityGateProvider),
        timelineNotifier: ref.read(streamTimelineProvider.notifier),
        readChatState: () => ref.read(chatProvider),
        readVisibleConvId: () => ref.read(phoneFullScreenConvIdProvider) ?? 0,
        onCrossDeviceAlert: (CrossDeviceAlertEvent alert) {
          if (mounted) {
            ref.read(crossDeviceAlertProvider.notifier).state = alert;
            final bool isSecureStore = alert.kind == 'todo' &&
                (ref.read(approvalsProvider).todoById(alert.refId)?.isSecureStore ??
                    false);
            unawaited(
              notifSvc.notifyCrossDeviceAlert(
                alert,
                isSecureStore: isSecureStore,
              ),
            );
          }
        },
        onIncomingMessagePush: (
          Map<String, Object?> payload, {
          required bool isForActiveConv,
        }) {
          if (!mounted) {
            return;
          }
          final int senderBotId = (payload['sender_bot_id'] as num?)?.toInt() ??
              (payload['bot_id'] as num?)?.toInt() ??
              0;
          final int convId = (payload['conv_id'] as num?)?.toInt() ?? 0;
          final WorkspaceState wsNow = ref.read(workspaceProvider);
          final String? botName = wsNow.botById(senderBotId)?.name ??
              wsNow.botForConversationId(convId)?.name;
          unawaited(
            notifSvc.notifyIncomingMessage(
              payload: payload,
              isForActiveConv: isForActiveConv,
              appBackgrounded: ref.read(appBackgroundedProvider),
              botDisplayName: botName,
            ),
          );
        },
      );
      if (!ref.read(accountProvider).enrolled) {
        _bootSplashVisible = true;
        unawaited(
          ref
              .read(primarySessionControllerProvider)
              .restoreSavedSession()
              .catchError((Object _) => false)
              .whenComplete(() {
            if (mounted) {
              setState(() => _bootSplashVisible = false);
            }
          }),
        );
      }
    }
  }

  @override
  void dispose() {
    _approvalsSub?.close();
    _approvalsSub = null;
    _notifSvc?.unbindTapHandler();
    _notifSvc = null;
    _jankObserver.stop();
    _pushBridgeTeardown?.call();
    _pushBridgeTeardown = null;
    WidgetsBinding.instance.removeObserver(this);
    super.dispose();
  }

  @override
  void didChangeAppLifecycleState(AppLifecycleState state) {
    final LifecyclePrivacyChannel channel =
        ref.read(lifecyclePrivacyChannelProvider);
    final PortableLifecycleEvent? mapped = switch (state) {
      AppLifecycleState.inactive => PortableLifecycleEvent.inactive,
      AppLifecycleState.paused ||
      AppLifecycleState.hidden =>
        PortableLifecycleEvent.paused,
      AppLifecycleState.resumed => PortableLifecycleEvent.resumed,
      AppLifecycleState.detached => null,
    };
    if (mapped == null) {
      return;
    }
    final bool backgrounded = mapped == PortableLifecycleEvent.paused;
    if (mapped == PortableLifecycleEvent.paused ||
        mapped == PortableLifecycleEvent.resumed) {
      ref.read(appBackgroundedProvider.notifier).state = backgrounded;
      ref.read(chatVisibilityGateProvider).setAppResumed(!backgrounded);
      SharedSecondTicker.instance.setBackgrounded(backgrounded);
      _jankObserver.setBackgrounded(backgrounded);
      final PortableRpcClient rpc = ref.read(primaryConnectorProvider);
      if (rpc is PrimaryConnector) {
        rpc.setAppBackgrounded(backgrounded);
      }
      if (backgrounded) {
        unawaited(AudioSegmentRecorder.stopAllActive());
        unawaited(ref.read(lanDiscoveryServiceProvider).stop());
      } else if (ref.read(accountProvider).enrolled) {
        unawaited(_refreshOnForegroundResume());
      } else {
        unawaited(
          ref.read(lanDiscoveryServiceProvider).start((peer) {
            if (mounted) {
              ref.read(accountProvider.notifier).upsertLanPeer(peer);
            }
          }),
        );
      }
    }
    unawaited(
      channel.handleLifecycleEvent(
        mapped,
        onPausedEmergencyKill: () async {
          await AudioSegmentRecorder.stopAllActive();
          final RemoteMediaController? activeCtrl =
              ref.read(activeRemoteMediaControllerProvider);
          final ActiveRemoteSession? activeSession =
              ref.read(activeRemoteSessionProvider);
          if (activeCtrl != null) {
            await activeCtrl.emergencyKillAndHandBack(
              todoId: activeSession?.todoId,
            );
          }
          if (mounted) {
            clearRemoteDesktopSession(ref);
          }
        },
      ),
    );
  }

  @override
  Widget build(BuildContext context) {
    final ThemeMode themeMode = ref.watch(themeModeProvider);
    final bool appBackgrounded = ref.watch(appBackgroundedProvider);

    return MaterialApp(
      title: 'BotFlow Portable',
      debugShowCheckedModeBanner: false,
      themeMode: themeMode,
      theme: buildBotFlowTheme(Brightness.light),
      darkTheme: buildBotFlowTheme(Brightness.dark),
      builder: (BuildContext context, Widget? child) {
        final Widget content = TickerMode(
          enabled: !appBackgrounded,
          child: child ?? const SizedBox.shrink(),
        );
        if (kIsWeb || defaultTargetPlatform != TargetPlatform.android) {
          return content;
        }
        return AnnotatedRegion<SystemUiOverlayStyle>(
          key: const Key('android_root_system_ui_overlay'),
          value: botFlowSystemUiOverlayStyle(Theme.of(context).brightness),
          child: content,
        );
      },
      home: Stack(
        children: <Widget>[
          const AdaptiveShell(),
          StartupSplashOverlay(visible: _bootSplashVisible),
        ],
      ),
    );
  }
}
