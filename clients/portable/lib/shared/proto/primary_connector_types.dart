import 'dart:typed_data';

import 'gen/wire.gen.dart';

/// Connection lifecycle for the portable primary connector.
enum PrimaryConnStatus {
  disconnected,
  connecting,
  connected,
  reconnecting,
}

/// Endpoint descriptor for a cluster primary device.
class PrimaryEndpoint {
  const PrimaryEndpoint({
    required this.deviceId,
    required this.host,
    this.port = WireChannels.ctrlPort,
    required this.spkiFingerprint,
  });

  final String deviceId;
  final String host;
  final int port;
  final String spkiFingerprint;
}

/// Topology failover broadcast received from the cluster.
class FailoverNotice {
  const FailoverNotice({
    required this.newPrimaryId,
    required this.newEpoch,
    required this.endpoints,
    required this.tsMs,
    required this.sigEd25519,
  });

  final String newPrimaryId;
  final int newEpoch;
  final List<PrimaryEndpoint> endpoints;
  final int tsMs;
  final String sigEd25519;

  String canonicalSignPayload() {
    final String epStr = endpoints
        .map((PrimaryEndpoint e) => '${e.host}:${e.port}:${e.spkiFingerprint}')
        .join(',');
    return '$newPrimaryId|$newEpoch|$tsMs|$epStr';
  }
}

/// Verifies an Ed25519 signature over [message] using trusted group [publicKey].
typedef Ed25519Verifier = bool Function({
  required Uint8List publicKey,
  required Uint8List message,
  required String signatureHex,
});

/// Abstract single TCP/TLS transport connection to a primary node.
/// Each connection instance owns a distinct [connectionId] (zero FD reuse across failovers).
abstract class PrimaryTransport {
  int get connectionId;
  PrimaryEndpoint get endpoint;
  bool get isClosed;
  String get peerSpkiFingerprint;

  Future<void> sendRegister(Map<String, Object?> payload);
  Future<Map<String, Object?>> sendRpc({
    required int linkId,
    required String method,
    required Map<String, Object?> params,
    required int frameFlags,
  });
  Future<void> closeGracefully();
}

/// Factory creating fresh transport instances for a target [PrimaryEndpoint].
typedef PrimaryTransportFactory = Future<PrimaryTransport> Function(
  PrimaryEndpoint endpoint,
  int nextConnectionId,
);

/// Abstract RPC client interface consumed by UI, media, and transfer controllers.
abstract class PortableRpcClient {
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
  });

  /// Sends a sensitive RPC frame with mandatory `DM_FRAME_F_SENSITIVE` (`0x04`) flag.
  Future<Map<String, Object?>> callSensitive(
    int linkId,
    String method,
    Map<String, Object?> params,
  );
}

/// Immutable status snapshot exposed by [PrimaryConnector].
class PrimaryConnectorState {
  const PrimaryConnectorState({
    required this.status,
    required this.localEpoch,
    required this.currentEndpoint,
    required this.activeConnectionId,
    required this.reconnectAttempt,
    required this.unreachableSeconds,
    required this.failoverCountdownSeconds,
    required this.showUnreachableBanner,
    this.lastSecurityAlert,
    this.lastSeq = 0,
    this.lastSeqByTopic = const <int, int>{},
  });

  final PrimaryConnStatus status;
  final int localEpoch;
  final PrimaryEndpoint? currentEndpoint;
  final int? activeConnectionId;
  final int reconnectAttempt;
  final int unreachableSeconds;
  final int failoverCountdownSeconds;
  final bool showUnreachableBanner;
  final String? lastSecurityAlert;
  final int lastSeq;
  final Map<int, int> lastSeqByTopic;

  PrimaryConnectorState copyWith({
    PrimaryConnStatus? status,
    int? localEpoch,
    PrimaryEndpoint? currentEndpoint,
    int? activeConnectionId,
    bool clearConnectionId = false,
    int? reconnectAttempt,
    int? unreachableSeconds,
    int? failoverCountdownSeconds,
    bool? showUnreachableBanner,
    String? lastSecurityAlert,
    bool clearSecurityAlert = false,
    int? lastSeq,
    Map<int, int>? lastSeqByTopic,
  }) {
    return PrimaryConnectorState(
      status: status ?? this.status,
      localEpoch: localEpoch ?? this.localEpoch,
      currentEndpoint: currentEndpoint ?? this.currentEndpoint,
      activeConnectionId: clearConnectionId
          ? null
          : (activeConnectionId ?? this.activeConnectionId),
      reconnectAttempt: reconnectAttempt ?? this.reconnectAttempt,
      unreachableSeconds: unreachableSeconds ?? this.unreachableSeconds,
      failoverCountdownSeconds:
          failoverCountdownSeconds ?? this.failoverCountdownSeconds,
      showUnreachableBanner:
          showUnreachableBanner ?? this.showUnreachableBanner,
      lastSecurityAlert: clearSecurityAlert
          ? null
          : (lastSecurityAlert ?? this.lastSecurityAlert),
      lastSeq: lastSeq ?? this.lastSeq,
      lastSeqByTopic: lastSeqByTopic ?? this.lastSeqByTopic,
    );
  }
}

/// Callback invoked when a push event arrives for a subscribed topic.
typedef TopicPushHandler = void Function(Map<String, Object?> payload);

/// Callback invoked after `chat.snapshot` self-healing completes on reconnect or replay gap.
typedef SnapshotRecoveredCallback = void Function(
  Map<String, Object?> snapshot,
  String reason,
);

/// Result of attempting to apply a [FailoverNotice].
enum FailoverResult {
  applied,
  ignoredStaleEpoch,
  rejectedTimestampOutOfWindow,
  rejectedInvalidSignature,
  rejectedNoEndpoint,
  rejectedSpkiMismatch,
  failedAllEndpoints,
}
