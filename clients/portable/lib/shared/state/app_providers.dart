import 'dart:async';
import 'dart:io';
import 'dart:typed_data';

// ignore: deprecated_member_use
import 'package:flutter/foundation.dart' show defaultTargetPlatform;
// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../../plat/attachment_picker_service.dart';
import '../../plat/external_url_channel.dart';
import '../../plat/file_share_channel.dart';
import '../../plat/h264_decoder_channel.dart';
import '../../plat/lifecycle_privacy_channel.dart';
import '../../plat/network_type_channel.dart';
import '../../plat/notification_channel.dart';
import '../../plat/qr_scanner_channel.dart';
import '../../plat/secure_storage_channel.dart';
import '../media/attachment_transfer.dart';
import '../media/http_blob_transport.dart';
import '../media/remote_media_controller.dart';
import '../proto/ed25519_verifier.dart';
import '../proto/gen/rpc.gen.dart';
import '../proto/gen/vendors.gen.dart';
import '../proto/http_ws_transport.dart';
import '../proto/lan_discovery_service.dart';
import '../proto/primary_connector.dart';
import 'account_state.dart';
import 'bot_perspective_hydrator.dart';
import 'bots_tree_expand_prefs_state.dart';
import 'catalog_models_state.dart';
import 'chat_state.dart';
import 'cluster_state.dart';
import 'files_state.dart';
import 'minute_clock_provider.dart';
import 'model_visibility_state.dart';
import 'portable_notification_service.dart';
import 'portable_primary_redirector.dart';
import 'presence_state.dart';
import 'primary_session_controller.dart';
import 'stream_handoff_state.dart';
import 'system_notice_prefs_state.dart';
import 'theme_mode_state.dart';
import 'todos_tasks_state.dart';
import 'voice_asr_state.dart';
import 'voice_capture_prefs_state.dart';
import 'workspace_state.dart';

export 'bot_perspective_hydrator.dart';
export 'bots_tree_expand_prefs_state.dart';
export 'catalog_models_state.dart';
export 'chat_visibility_gate.dart';
export 'cross_device_alert_provider.dart';
export 'minute_clock_provider.dart';
export 'model_tier_aggregator.dart';
export 'model_visibility_state.dart';
export 'portable_notification_service.dart';
export 'primary_push_bridge.dart' show bindPrimaryConnectorPushBridge;
export 'shared_second_ticker.dart';
export 'stream_handoff_state.dart';
export 'system_notice_prefs_state.dart';
export 'theme_mode_state.dart';
export 'voice_asr_state.dart';
export 'voice_capture_prefs_state.dart';

/// Active remote desktop session descriptor.
class ActiveRemoteSession {
  const ActiveRemoteSession({
    required this.deviceId,
    required this.deviceName,
    this.todoId,
  });

  final String deviceId;
  final String deviceName;
  final String? todoId;
}

/// Selected audio, image, or general file ready for real [AttachmentTransferService].
/// Supports streaming large files (> 20 MiB) via [filePath] / [openRead] without
/// buffering the entire file in memory, while staying backward compatible with [bytes].
class AudioUploadCandidate {
  const AudioUploadCandidate({
    required this.fileName,
    required this.mimeType,
    required this.bytes,
    this.filePath,
    this.sizeBytes,
    this.openRead,
  });

  final String fileName;
  final String mimeType;
  final Uint8List bytes;
  final String? filePath;
  final int? sizeBytes;
  final Stream<List<int>> Function()? openRead;

  int get effectiveSizeBytes =>
      (sizeBytes != null && sizeBytes! > 0) ? sizeBytes! : bytes.length;

  bool get hasStreamSource =>
      openRead != null || (filePath != null && filePath!.isNotEmpty);
}

typedef AudioPickerCallback = Future<AudioUploadCandidate?> Function();
typedef MediaSocketFactory = MediaSocketTransport Function(String deviceId);

/// Live primary connection target configuration (host, port, scheme, token, SPKI).
final StateProvider<PrimaryConnectionConfig?> primaryConnectionConfigProvider =
    StateProvider<PrimaryConnectionConfig?>((Ref ref) => null);

/// Trusted cluster Ed25519 group public key (32 bytes) used for QR & failover verification.
final StateProvider<Uint8List?> trustedGroupPublicKeyProvider =
    StateProvider<Uint8List?>((Ref ref) => null);

/// Production [PrimaryConnector] wired directly to live C11 core via
/// [HttpWsPrimaryTransport] and real RFC 8032 [Ed25519Crypto.verifyHex].
final Provider<PrimaryConnector> livePrimaryConnectorProvider =
    Provider<PrimaryConnector>((Ref ref) {
  late final PrimaryConnector connector;
  connector = PrimaryConnector(
    transportFactory: (PrimaryEndpoint ep, int connId) async {
      final PrimaryConnectionConfig? cur =
          ref.read(primaryConnectionConfigProvider);
      final PrimaryConnectionConfig cfg = cur != null
          ? cur.copyWith(
              host: ep.host,
              port: ep.port,
              spkiFingerprint: ep.spkiFingerprint,
              deviceId: ep.deviceId,
            )
          : PrimaryConnectionConfig(
              host: ep.host,
              port: ep.port,
              spkiFingerprint: ep.spkiFingerprint,
              deviceId: ep.deviceId,
            );
      return HttpWsPrimaryTransport(
        connectionId: connId,
        config: cfg,
        endpoint: ep,
        onPushEnvelope: ({
          required int topic,
          required int seq,
          required Map<String, Object?> payload,
        }) {
          unawaited(
            connector.dispatchPushEnvelope(
              topic: topic,
              seq: seq,
              payload: payload,
            ),
          );
        },
        onDisconnected: () =>
            connector.markDisconnected(expectedConnId: connId),
      );
    },
    ed25519Verifier: Ed25519Crypto.verifyHex,
    trustedGroupPublicKey:
        ref.read(trustedGroupPublicKeyProvider) ?? Uint8List(32),
    clientOs: Platform.isIOS
        ? 'ios'
        : (Platform.isAndroid ? 'android' : Platform.operatingSystem),
  );
  ref.onDispose(() {
    unawaited(connector.dispose());
  });
  return connector;
});

/// Core protocol & media providers (overridable in tests).
final Provider<PortableRpcClient> primaryConnectorProvider =
    Provider<PortableRpcClient>(
  (Ref ref) => ref.watch(livePrimaryConnectorProvider),
);

/// Real WebSocket-backed binary media transport factory.
final Provider<MediaSocketFactory> mediaSocketFactoryProvider =
    Provider<MediaSocketFactory>(
  (Ref ref) => (String deviceId) => WebSocketMediaTransport(
        deviceId: deviceId,
        configProvider: () => ref.read(primaryConnectionConfigProvider),
      ),
);

final StateProvider<RemoteMediaController?>
    activeRemoteMediaControllerProvider =
    StateProvider<RemoteMediaController?>((Ref ref) => null);

/// Real HTTP streaming attachment & preview transport (`POST /file/upload`, `GET /file/<token>`).
final Provider<BlobChannelTransport> blobChannelTransportProvider =
    Provider<BlobChannelTransport>(
  (Ref ref) => HttpBlobChannelTransport(
    configProvider: () => ref.read(primaryConnectionConfigProvider),
  ),
);

final Provider<AttachmentTransferService> attachmentTransferServiceProvider =
    Provider<AttachmentTransferService>(
  (Ref ref) => AttachmentTransferService(
    rpcClient: ref.watch(primaryConnectorProvider),
    blobTransport: ref.watch(blobChannelTransportProvider),
    networkTypeChannel: ref.watch(networkTypeChannelProvider),
  ),
);

final Provider<AttachmentPickerService> attachmentPickerServiceProvider =
    Provider<AttachmentPickerService>((Ref ref) => AttachmentPickerService());

final Provider<AudioPickerCallback> audioAttachmentPickerProvider =
    Provider<AudioPickerCallback>(
  (Ref ref) => ref.watch(attachmentPickerServiceProvider).pickAudioFile,
);

/// Picker for regular files/images in `ChatComposerBar` (backed by real `file_picker`).
final Provider<AudioPickerCallback> generalAttachmentPickerProvider =
    Provider<AudioPickerCallback>(
  (Ref ref) => ref.watch(attachmentPickerServiceProvider).pickGeneralFile,
);

/// Picker for system photo gallery images (backed by real `image_picker`).
final Provider<AudioPickerCallback> galleryImagePickerProvider =
    Provider<AudioPickerCallback>(
  (Ref ref) => ref.watch(attachmentPickerServiceProvider).pickGalleryImage,
);

/// Real RFC 8032 Ed25519 fail-closed QR signature verifier.
final Provider<QrSignatureVerifier> qrSignatureVerifierProvider =
    Provider<QrSignatureVerifier>(
  (Ref ref) => Ed25519Crypto.buildQrVerifier(
    trustedPublicKey: ref.watch(trustedGroupPublicKeyProvider),
  ),
);

/// Session lifecycle & real-core hydration controller.
final Provider<PrimarySessionController> primarySessionControllerProvider =
    Provider<PrimarySessionController>((Ref ref) => PrimarySessionController(ref));

/// Event-driven LAN UDP discovery service (aligned with C11 UDP 45889 beacon/probe).
final Provider<LanDiscoveryService> lanDiscoveryServiceProvider =
    Provider<LanDiscoveryService>((Ref ref) {
  final LanDiscoveryService service = LanDiscoveryService();
  ref.onDispose(() {
    unawaited(service.stop());
  });
  return service;
});

/// Reachability prober for discovered LAN candidates against `:41689` (`BF-370`).
/// Overridable in tests to avoid real network sockets.
final Provider<LanPeerReachabilityProber> lanPeerReachabilityProberProvider =
    Provider<LanPeerReachabilityProber>(
  (Ref ref) => LanDiscoveryService.defaultProbeReachability,
);

/// Native channel providers (overridable in tests).
final Provider<QrScannerChannel> qrScannerChannelProvider =
    Provider<QrScannerChannel>((Ref ref) => QrScannerChannel());

final Provider<H264DecoderChannel> h264DecoderChannelProvider =
    Provider<H264DecoderChannel>((Ref ref) => H264DecoderChannel());

final Provider<LifecyclePrivacyChannel> lifecyclePrivacyChannelProvider =
    Provider<LifecyclePrivacyChannel>((Ref ref) => LifecyclePrivacyChannel());

final Provider<SecureStorageChannel> secureStorageChannelProvider =
    Provider<SecureStorageChannel>((Ref ref) => SecureStorageChannel());

final Provider<NetworkTypeChannel> networkTypeChannelProvider =
    Provider<NetworkTypeChannel>((Ref ref) => NetworkTypeChannel());

/// Independent platform channel opening http/https URLs in the system browser.
final Provider<ExternalUrlChannel> externalUrlChannelProvider =
    Provider<ExternalUrlChannel>((Ref ref) => ExternalUrlChannel());

/// Native file save/share channel (`botflow.native/file_share`, `BF-714`).
final Provider<FileShareChannel> fileShareChannelProvider =
    Provider<FileShareChannel>((Ref ref) => FileShareChannel());

/// Native system notification platform (`BF-652`, overridable in tests).
final Provider<PortableNotificationPlatform>
    portableNotificationPlatformProvider =
    Provider<PortableNotificationPlatform>((Ref ref) {
  if (defaultTargetPlatform == TargetPlatform.android) {
    return MethodChannelNotificationPlatform();
  }
  return NoopNotificationPlatform();
});

/// Application-level notification coordinator (`BF-652`: dual-channel Android
/// alerts, lockscreen redaction, 3s per-conv cooldown & cross-device clearance).
final Provider<PortableNotificationService>
    portableNotificationServiceProvider = Provider<PortableNotificationService>(
  (Ref ref) => PortableNotificationService(
    platform: ref.watch(portableNotificationPlatformProvider),
  ),
);

/// Optional preloaded [ThemeMode] hydrated in `main()` before `runApp` so
/// Dark/Light mode applies on Frame 1 with zero cold-start flash.
final Provider<ThemeMode?> preloadedThemeModeProvider =
    Provider<ThemeMode?>((Ref ref) => null);

/// Pure UI theme preference (Light / Dark / System) persisted locally via
/// [SecureStorageChannel] (`bf.prefs.theme`, `DEFECT-V3-THEME-PERSIST-1`).
final StateNotifierProvider<ThemeModeNotifier, ThemeMode> themeModeProvider =
    StateNotifierProvider<ThemeModeNotifier, ThemeMode>(
  (Ref ref) => ThemeModeNotifier(
    storage: ref.watch(secureStorageChannelProvider),
    preloadedMode: ref.watch(preloadedThemeModeProvider),
  ),
);

/// Local iOS voice-capture OS noise-suppression preference (`bf.prefs.voice_os_ns`,
/// default `false` -> raw `RemoteIO` capture, `BF-718`).
final StateNotifierProvider<VoiceOsNsNotifier, bool> voiceOsNsProvider =
    StateNotifierProvider<VoiceOsNsNotifier, bool>(
  (Ref ref) => VoiceOsNsNotifier(
    storage: ref.watch(secureStorageChannelProvider),
  ),
);

/// Optional preloaded preferences hydrated in `main()` before `runApp` (`BF-721`, `BF-708`).
final Provider<SystemNoticeDisplayMode?> preloadedSystemNoticeModeProvider =
    Provider<SystemNoticeDisplayMode?>((Ref ref) => null);
final Provider<BotsTreeExpandState?> preloadedBotsTreeExpandProvider =
    Provider<BotsTreeExpandState?>((Ref ref) => null);

/// System notice display mode (`bf.prefs.system_notice_mode`, `BF-721`).
final StateNotifierProvider<SystemNoticeModeNotifier, SystemNoticeDisplayMode>
    systemNoticeModeProvider =
    StateNotifierProvider<SystemNoticeModeNotifier, SystemNoticeDisplayMode>(
  (Ref ref) => SystemNoticeModeNotifier(
    storage: ref.watch(secureStorageChannelProvider),
    preloadedMode: ref.watch(preloadedSystemNoticeModeProvider),
  ),
);

/// Persisted Bots tree fold state (`bf.prefs.bots_tree_expand`, `BF-708`).
final StateNotifierProvider<BotsTreeExpandNotifier, BotsTreeExpandState>
    botsTreeExpandProvider =
    StateNotifierProvider<BotsTreeExpandNotifier, BotsTreeExpandState>(
  (Ref ref) => BotsTreeExpandNotifier(
    storage: ref.watch(secureStorageChannelProvider),
    preloadedState: ref.watch(preloadedBotsTreeExpandProvider),
  ),
);

/// Tracks whether the Flutter app is currently backgrounded/hidden so periodic UI
/// timers & reconnect tickers pause immediately with 0 background CPU drain.
final StateProvider<bool> appBackgroundedProvider =
    StateProvider<bool>((Ref ref) => false);

/// Option A bottom navigation index:
/// `0=Bot | 1=审批 | 2=正中56pt毛绒主控大Bot(默认启动页) | 3=资料 | 4=我的/设备`.
final StateProvider<int> phoneTabIndexProvider =
    StateProvider<int>((Ref ref) => 2);

/// Active full-screen conversation id on PhoneShell (persisted across resizes).
final StateProvider<int?> phoneFullScreenConvIdProvider =
    StateProvider<int?>((Ref ref) => null);

/// Tab 1 Approvals batch multi-select mode (`PhoneTopBar` <-> `ApprovalInboxList`).
final StateProvider<bool> approvalMultiSelectProvider =
    StateProvider<bool>((Ref ref) => false);

/// Selected approval todo ids while [approvalMultiSelectProvider] is active.
final StateProvider<Set<String>> approvalSelectedIdsProvider =
    StateProvider<Set<String>>((Ref ref) => <String>{});

final StateProvider<bool> searchBarVisibleProvider =
    StateProvider<bool>((Ref ref) => false);

final StateProvider<ActiveRemoteSession?> activeRemoteSessionProvider =
    StateProvider<ActiveRemoteSession?>((Ref ref) => null);

/// Starts a remote session and wires a real [RemoteMediaController] into state.
void startRemoteDesktopSession(
  WidgetRef ref, {
  required String deviceId,
  required String deviceName,
  String? todoId,
}) {
  final MediaSocketFactory socketFactory = ref.read(mediaSocketFactoryProvider);
  final PortableRpcClient rpc = ref.read(primaryConnectorProvider);
  final H264DecoderChannel decoder = ref.read(h264DecoderChannelProvider);
  ref.read(activeRemoteMediaControllerProvider.notifier).state =
      RemoteMediaController(
    mediaSocket: socketFactory(deviceId),
    rpcClient: rpc,
    h264Decoder: decoder,
  );
  ref.read(activeRemoteSessionProvider.notifier).state = ActiveRemoteSession(
    deviceId: deviceId,
    deviceName: deviceName,
    todoId: todoId,
  );
}

/// Clears active remote session & controller reference after emergency kill completes.
void clearRemoteDesktopSession(WidgetRef ref) {
  ref.read(activeRemoteSessionProvider.notifier).state = null;
  ref.read(activeRemoteMediaControllerProvider.notifier).state = null;
}

/// Domain Riverpod Providers — strictly empty by default until synced from live core.
final StateNotifierProvider<WorkspaceNotifier, WorkspaceState>
    workspaceProvider = StateNotifierProvider<WorkspaceNotifier, WorkspaceState>(
  (Ref ref) => WorkspaceNotifier(
    const WorkspaceState.empty(),
    rpc: ref.watch(primaryConnectorProvider),
    catalogVendorsReader: () => ref.read(liveCatalogVendorsProvider),
  ),
);

final StateNotifierProvider<AccountNotifier, AccountState> accountProvider =
    StateNotifierProvider<AccountNotifier, AccountState>(
  (Ref ref) => AccountNotifier(
    const AccountState.empty(),
    rpc: ref.watch(primaryConnectorProvider),
  ),
);

final StateNotifierProvider<PresenceNotifier, PresenceState> presenceProvider =
    StateNotifierProvider<PresenceNotifier, PresenceState>(
  (Ref ref) => PresenceNotifier(const PresenceState.empty()),
);

final Provider<PortablePrimaryRedirector> portablePrimaryRedirectorProvider =
    Provider<PortablePrimaryRedirector>(
  (Ref ref) => PortablePrimaryRedirector(
    readClusterState: () => ref.read(clusterProvider),
    readCurrentConfig: () => ref.read(primaryConnectionConfigProvider),
    switchToPrimary: (PrimaryConnectionConfig nextCfg) => ref
        .read(primarySessionControllerProvider)
        .connectAndSync(nextCfg, persist: true),
    onAuthRequired: (String host, int port, String deviceName) {
      ref.read(crossDeviceAlertProvider.notifier).state = CrossDeviceAlertEvent(
        kind: 'cluster',
        refId: 'reauth_${DateTime.now().millisecondsSinceEpoch}',
        projId: ref.read(workspaceProvider).selectedProjectId,
        title: '发现主设备 $deviceName，请重新扫码或登录认证',
        subtitle: '$host:$port',
        isHighRisk: true,
        createdAtMs: DateTime.now().millisecondsSinceEpoch,
      );
    },
  ),
);

final StateNotifierProvider<ChatNotifier, ChatState> chatProvider =
    StateNotifierProvider<ChatNotifier, ChatState>(
  (Ref ref) => ChatNotifier(
    const ChatState.empty(),
    rpc: ref.watch(primaryConnectorProvider),
    onPrimaryUnreachable: () => unawaited(
      ref
          .read(portablePrimaryRedirectorProvider)
          .maybeRedirectFromFollower(reason: 'send_err', urgent: true),
    ),
  ),
);

final StateNotifierProvider<ClusterNotifier, ClusterState> clusterProvider =
    StateNotifierProvider<ClusterNotifier, ClusterState>(
  (Ref ref) => ClusterNotifier(
    const ClusterState.empty(),
    rpc: ref.watch(primaryConnectorProvider),
    snapshotCache: ClusterSnapshotCache(
      storage: ref.watch(secureStorageChannelProvider),
    ),
  ),
);

final StateNotifierProvider<TodosTasksNotifier, TodosTasksState>
    todosTasksProvider =
    StateNotifierProvider<TodosTasksNotifier, TodosTasksState>(
  (Ref ref) => TodosTasksNotifier(
    const TodosTasksState.empty(),
    rpc: ref.watch(primaryConnectorProvider),
  ),
);

/// BF-717: 4 domain-isolated subdomain providers (SSOT owned by `todosTasksProvider`).
final StateNotifierProvider<ApprovalsNotifier, ApprovalsState>
    approvalsProvider =
    StateNotifierProvider<ApprovalsNotifier, ApprovalsState>(
  (Ref ref) => ref.watch(todosTasksProvider.notifier).approvals,
);

final StateNotifierProvider<TasksScheduleNotifier, TasksScheduleState>
    tasksScheduleProvider =
    StateNotifierProvider<TasksScheduleNotifier, TasksScheduleState>(
  (Ref ref) => ref.watch(todosTasksProvider.notifier).tasksSchedule,
);

final StateNotifierProvider<UsageNotifier, UsageState> usageProvider =
    StateNotifierProvider<UsageNotifier, UsageState>(
  (Ref ref) => ref.watch(todosTasksProvider.notifier).usage,
);

final StateNotifierProvider<BotPlanNotifier, BotPlanState> botPlanProvider =
    StateNotifierProvider<BotPlanNotifier, BotPlanState>(
  (Ref ref) => ref.watch(todosTasksProvider.notifier).activeBotPlan,
);

final StateNotifierProvider<FilesNotifier, FilesState> filesProvider =
    StateNotifierProvider<FilesNotifier, FilesState>(
  (Ref ref) => FilesNotifier(const FilesState.empty()),
);

/// BF-483: Cross-device hidden model visibility backed by `7937 catalog.list` &
/// `7938 catalog.hidden_models.set` (with live `TOPIC_ACCT` updates).
final StateNotifierProvider<ModelVisibilityNotifier, ModelVisibilityState>
    modelVisibilityProvider =
    StateNotifierProvider<ModelVisibilityNotifier, ModelVisibilityState>(
  (Ref ref) {
    final PortableRpcClient rpc = ref.watch(primaryConnectorProvider);
    final ModelVisibilityNotifier notifier = ModelVisibilityNotifier(
      const ModelVisibilityState.empty(),
      rpc: rpc,
    );
    if (rpc is PrimaryConnector) {
      final void Function() unsubAcct =
          rpc.onTopic(BfTopics.topicAcct, notifier.applyAcctPush);
      ref.onDispose(unsubAcct);
    }
    return notifier;
  },
);

/// BF-632: Authoritative live per-vendor model catalog hydrated from `7937 catalog.list`
/// and live `TOPIC_ACCT` `catalog_models_updated` pushes (graceful offline fallback to `bfVendors`).
final StateNotifierProvider<CatalogModelsNotifier, CatalogModelsState>
    catalogModelsProvider =
    StateNotifierProvider<CatalogModelsNotifier, CatalogModelsState>(
  (Ref ref) {
    final PortableRpcClient rpc = ref.watch(primaryConnectorProvider);
    final CatalogModelsNotifier notifier = CatalogModelsNotifier(
      const CatalogModelsState.empty(),
      rpc: rpc,
    );
    if (rpc is PrimaryConnector) {
      final void Function() unsubAcct =
          rpc.onTopic(BfTopics.topicAcct, notifier.applyAcctPush);
      ref.onDispose(unsubAcct);
    }
    return notifier;
  },
);

/// BF-632: Derived live vendor list overlaying `catalog.list(7937)` models onto `bfVendors`.
final Provider<List<VendorSpec>> liveCatalogVendorsProvider =
    Provider<List<VendorSpec>>(
  (Ref ref) => ref.watch(catalogModelsProvider).resolveVendors(),
);

/// BF-630: Single source of truth for foreground chat visibility & background hydration gate.
final Provider<ChatVisibilityGate> chatVisibilityGateProvider =
    Provider<ChatVisibilityGate>((Ref ref) => ChatVisibilityGate());

/// Switches directly into single-session (`ChatPerspective.session`) view for [convId] (`BF-666` M5).
void jumpToSessionConversation(WidgetRef ref, int convId) {
  if (convId <= 0) {
    return;
  }
  ref.read(workspaceProvider.notifier).setPerspective(ChatPerspective.session);
  ref.read(workspaceProvider.notifier).selectConversation(convId);
  ref.read(chatProvider.notifier).selectConversation(convId);
  if (ref.read(phoneFullScreenConvIdProvider) != null) {
    ref.read(phoneFullScreenConvIdProvider.notifier).state = convId;
  }
  syncForegroundPerspectiveVisibilityAndResume(
    ref,
    activeConvId: convId,
    perspectiveOverride: ChatPerspective.session,
    forceLoadPrimaryHistory: true,
  );
}

/// Bounded concurrency (`<=4`) history & capped (`<=3`) `5929` hydrator (`BF-666` M4).
final Provider<BotPerspectiveHydrator> botPerspectiveHydratorProvider =
    Provider<BotPerspectiveHydrator>((Ref ref) => BotPerspectiveHydrator());

/// Synchronizes [ChatVisibilityGate] for the active perspective (`Dialog` /
/// `Session` / `Bot视角`), evicts non-visible background ephemeral streams,
/// loads missing/stale history with bounded concurrency (`<=4`), and triggers
/// capped single-flight `5929 chat.stream.resume` (`<=3`) (`BF-630` + `BF-666` M4).
void syncForegroundPerspectiveVisibilityAndResume(
  WidgetRef ref, {
  required int activeConvId,
  ChatPerspective? perspectiveOverride,
  String? botDisplayName,
  bool forceLoadPrimaryHistory = false,
}) {
  final WorkspaceState ws = ref.read(workspaceProvider);
  final ChatPerspective perspective = perspectiveOverride ?? ws.perspective;
  final ChatVisibilityGate gate = ref.read(chatVisibilityGateProvider);
  final ChatNotifier chatNotifier = ref.read(chatProvider.notifier);
  final StreamTimelineNotifier timelineNotifier =
      ref.read(streamTimelineProvider.notifier);
  final ({int botId, Set<int> convIds}) targets =
      resolveVisibleTargetsForPerspective(
    ws: ws,
    activeConvId: activeConvId,
    perspective: perspective,
  );
  gate.setForegroundPerspective(
    visible: targets.convIds.isNotEmpty || targets.botId > 0,
    perspective: perspective,
    convId: activeConvId,
    botId: targets.botId,
    visibleConvIds: targets.convIds,
  );
  chatNotifier.clearBackgroundStreamsExceptSet(targets.convIds);
  timelineNotifier.clearLiveConvsExceptSet(targets.convIds);
  unawaited(
    ref.read(botPerspectiveHydratorProvider).hydrateAndResumeWithNotifiers(
          ws: ws,
          perspective: perspective,
          activeConvId: activeConvId,
          anchorBotId: targets.botId,
          visibleConvIds: targets.convIds,
          gate: gate,
          rpc: ref.read(primaryConnectorProvider),
          chatNotifier: chatNotifier,
          currentChatState: ref.read(chatProvider),
          presenceNotifier: ref.read(presenceProvider.notifier),
          presenceState: ref.read(presenceProvider),
          timelineNotifier: timelineNotifier,
          botDisplayName: botDisplayName,
          forceLoadPrimaryHistory: forceLoadPrimaryHistory,
        ),
  );
}

/// BF-500 / BF-628: Voice ASR configuration & RPC proxy (`5720..5723`) with
/// Layer-2 Portable `PrimaryConnector` multi-host desktop Core failover (0 client-direct ASR).
final StateNotifierProvider<VoiceAsrNotifier, VoiceAsrState> voiceAsrProvider =
    StateNotifierProvider<VoiceAsrNotifier, VoiceAsrState>(
  (Ref ref) {
    final PortableRpcClient rpc = ref.watch(primaryConnectorProvider);
    return VoiceAsrNotifier(
      const VoiceAsrState.empty(),
      rpc: rpc,
      onCoreFailover: rpc is PrimaryConnector
          ? () async {
              final PrimaryEndpoint? cur = rpc.state.currentEndpoint;
              final PrimaryConnectionConfig? curCfg =
                  ref.read(primaryConnectionConfigProvider);
              final List<LanDiscoveredPeer> peers =
                  ref.read(accountProvider).lanPeers;
              for (final LanDiscoveredPeer peer in peers) {
                if (cur != null &&
                    peer.host == cur.host &&
                    peer.port == cur.port) {
                  continue;
                }
                final PrimaryEndpoint candidate = PrimaryEndpoint(
                  host: peer.host,
                  port: peer.port,
                  spkiFingerprint: peer.spkiFingerprint.isNotEmpty
                      ? peer.spkiFingerprint
                      : (cur?.spkiFingerprint ??
                          curCfg?.spkiFingerprint ??
                          ''),
                  deviceId: peer.deviceId,
                );
                try {
                  final bool ok = await rpc.connect(
                    candidate,
                    isTablet: false,
                  );
                  if (ok) {
                    return (
                      switched: true,
                      hostName: peer.deviceName.isNotEmpty
                          ? peer.deviceName
                          : peer.host,
                      deviceId: peer.deviceId,
                    );
                  }
                } on Object {
                  // Try next paired desktop Core over Tailscale/LAN.
                }
              }
              return (switched: false, hostName: '', deviceId: '');
            }
          : null,
    );
  },
);

/// BF-497: Global single 60s relative-time clock paused automatically when backgrounded.
final StateNotifierProvider<MinuteClockNotifier, int> minuteClockProvider =
    StateNotifierProvider<MinuteClockNotifier, int>(
  (Ref ref) {
    final MinuteClockNotifier notifier = MinuteClockNotifier(
      startPaused: ref.read(appBackgroundedProvider),
    );
    ref.listen<bool>(appBackgroundedProvider, (bool? prev, bool next) {
      notifier.setPaused(next);
    });
    return notifier;
  },
);

/// BF-497 & BF-490: Shared timeline sidecar capturing `blocks` / `block_seq` /
/// `finished_at_ms` and `session_handoff` / `card_json` from live pushes & `5929`.
/// Pushes are routed exclusively through `bindPrimaryConnectorPushBridge` (`BF-648`,
/// eliminating duplicate per-chunk & per-snapshot processing).
final StateNotifierProvider<StreamTimelineNotifier, StreamTimelineState>
    streamTimelineProvider =
    StateNotifierProvider<StreamTimelineNotifier, StreamTimelineState>(
  (Ref ref) => StreamTimelineNotifier(const StreamTimelineState.empty()),
);

/// BF-496: Optional primary CLI/vendor diagnostics hydrated during sync.
final StateProvider<Map<String, VendorHarnessDiag>> harnessDiagProvider =
    StateProvider<Map<String, VendorHarnessDiag>>(
  (Ref ref) => const <String, VendorHarnessDiag>{},
);

final StateProvider<bool> catalogProbedProvider =
    StateProvider<bool>((Ref ref) => false);

/// BF-496 / BF-642 / BF-648: Single-source-of-truth Bot display status keyed
/// strictly by primitive `int botId` with `.autoDispose` and fine-grained
/// `.select(...)` isolation (zero leaked `ProviderElement`s across snapshot
/// re-allocations; streaming deltas on Bot A trigger 0 rebuilds on Bot B).
final AutoDisposeProviderFamily<BotStatusDisplay, int>
    botStatusDisplayProvider =
    Provider.autoDispose.family<BotStatusDisplay, int>(
  (Ref ref, int botId) {
    final ({bool paused, String name, String vendorId}) botMeta = ref.watch(
      workspaceProvider.select((WorkspaceState s) {
        final BotItem? b = s.botById(botId) ?? s.retiredById[botId];
        if (b == null) {
          return (paused: false, name: '', vendorId: '');
        }
        return (
          paused: b.paused,
          name: b.name,
          vendorId: b.vendorId.trim().toLowerCase(),
        );
      }),
    );
    final BotPresenceEntry? presenceEntry = ref.watch(
      presenceProvider.select((PresenceState s) => s.forBot(botId)),
    );
    final ActiveStreamBotStatus? streamState = ref.watch(
      chatProvider.select(
        (ChatState s) => resolveBotActiveStreamState(botId, s.streamsByConv),
      ),
    );
    final ({bool paused, bool waiting}) taskFlags = ref.watch(
      tasksScheduleProvider.select(
        (TasksScheduleState s) =>
            resolveBotTaskPauseWait(botId, botMeta.name, s.tasks),
      ),
    );
    final bool hasWaitingTodo = ref.watch(
      approvalsProvider.select(
        (ApprovalsState s) =>
            s.todos.any((ApprovalTodoItem td) => td.botName == botMeta.name),
      ),
    );
    final ({VendorHarnessDiag? diag, bool hasAny}) diagSlice = ref.watch(
      harnessDiagProvider.select(
        (Map<String, VendorHarnessDiag> m) =>
            (diag: m[botMeta.vendorId], hasAny: m.isNotEmpty),
      ),
    );
    final bool hasProbedCatalog = ref.watch(catalogProbedProvider);

    return resolveBotStatusDisplayFromScoped(
      botPaused: botMeta.paused,
      presenceEntry: presenceEntry,
      streamState: streamState,
      pausedByTask: taskFlags.paused,
      hasWaitingTodoOrTask: taskFlags.waiting || hasWaitingTodo,
      diag: diagSlice.diag,
      hasAnyHarnessDiag: diagSlice.hasAny,
      hasProbedCatalog: hasProbedCatalog,
    );
  },
);
