import 'dart:typed_data';

import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/plat/qr_scanner_channel.dart';
import 'package:botflow_portable/shared/proto/gen/rpc.gen.dart';
import 'package:botflow_portable/shared/proto/gen/wire.gen.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/chat_state.dart';
import 'package:botflow_portable/shared/state/presence_state.dart';

class _FakePrimaryTransport implements PrimaryTransport {
  _FakePrimaryTransport({
    required this.connectionId,
    required this.endpoint,
    required this.peerSpkiFingerprint,
  });

  @override
  final int connectionId;
  @override
  final PrimaryEndpoint endpoint;
  @override
  final String peerSpkiFingerprint;

  bool _closed = false;
  Map<String, Object?>? lastRegisterPayload;
  int? lastFrameFlags;

  @override
  bool get isClosed => _closed;

  @override
  Future<void> sendRegister(Map<String, Object?> payload) async {
    lastRegisterPayload = payload;
  }

  @override
  Future<Map<String, Object?>> sendRpc({
    required int linkId,
    required String method,
    required Map<String, Object?> params,
    required int frameFlags,
  }) async {
    lastFrameFlags = frameFlags;
    return <String, Object?>{'ok': true, 'link_id': linkId, 'flags': frameFlags};
  }

  @override
  Future<void> closeGracefully() async {
    _closed = true;
  }
}

void main() {
  test(
    'PrimaryConnector enforces role_tier=1, epoch filter, tsMs window, Ed25519 signature, multi-endpoint failover, auto-reconnect timer, and strict resolveLinkId',
    () async {
      final List<_FakePrimaryTransport> created = <_FakePrimaryTransport>[];
      const PrimaryEndpoint ep1 = PrimaryEndpoint(
        deviceId: 'dev-mac-1',
        host: '192.0.2.10',
        spkiFingerprint: 'aa:bb:cc:dd',
      );
      const PrimaryEndpoint epBad = PrimaryEndpoint(
        deviceId: 'dev-win-2',
        host: '192.0.2.99',
        spkiFingerprint: '11:22:33:44',
      );
      const PrimaryEndpoint ep2 = PrimaryEndpoint(
        deviceId: 'dev-win-2',
        host: '192.0.2.5',
        spkiFingerprint: '11:22:33:44',
      );

      final PrimaryConnector connector = PrimaryConnector(
        transportFactory: (PrimaryEndpoint ep, int nextId) async {
          if (ep.host == '192.0.2.99') {
            throw StateError('connection refused on first endpoint');
          }
          final _FakePrimaryTransport t = _FakePrimaryTransport(
            connectionId: nextId,
            endpoint: ep,
            peerSpkiFingerprint: ep.spkiFingerprint,
          );
          created.add(t);
          return t;
        },
        ed25519Verifier: ({
          required Uint8List publicKey,
          required Uint8List message,
          required String signatureHex,
        }) {
          return signatureHex == 'valid_ed25519_sig';
        },
        trustedGroupPublicKey: Uint8List.fromList(<int>[1, 2, 3, 4]),
        failoverTimeoutSeconds: 90,
      );
      addTearDown(connector.dispose);

      // 0. Unknown RPC method must throw ArgumentError (never silently fall back to dm.ping).
      expect(
        () => PrimaryConnector.resolveLinkId('unknown.nonexistent.rpc'),
        throwsArgumentError,
      );
      expect(
        PrimaryConnector.resolveLinkId('agent.turn.cancel'),
        equals(BfRpcIds.agentTurnCancel),
      );

      // 1. Connect and verify handshake payload strictly sets role_tier = 1.
      final bool connected =
          await connector.connect(ep1, isTablet: true, epoch: 3);
      expect(connected, isTrue);
      expect(created.length, equals(1));
      expect(
        created.first.lastRegisterPayload?['role_tier'],
        equals(RoleTier.portableCtrl),
      );
      expect(
        created.first.lastRegisterPayload?['device_form_factor'],
        equals('tablet'),
      );
      expect(
        created.first.lastRegisterPayload?['proto_ver'],
        equals(wireCurrentProtoVer),
      );

      // Verify callSensitive sets DM_FRAME_F_SENSITIVE (0x04).
      await connector.callSensitive(
        BfRpcIds.secVaultUpsert,
        'sec.vault.upsert',
        <String, Object?>{'label': 'k'},
      );
      expect(created.first.lastFrameFlags, equals(DmFrameFlags.dmFrameFSensitive));

      const int nowMs = 1733390010000;

      // 2. Stale epoch failover must be ignored.
      final FailoverResult stale = await connector.handleFailoverNotice(
        const FailoverNotice(
          newPrimaryId: 'dev-win-2',
          newEpoch: 3,
          endpoints: <PrimaryEndpoint>[ep2],
          tsMs: nowMs,
          sigEd25519: 'valid_ed25519_sig',
        ),
        isTablet: true,
        nowMs: nowMs,
      );
      expect(stale, equals(FailoverResult.ignoredStaleEpoch));

      // 2b. Out-of-window timestamp (replay / future) must be rejected.
      final FailoverResult replayed = await connector.handleFailoverNotice(
        const FailoverNotice(
          newPrimaryId: 'dev-win-2',
          newEpoch: 4,
          endpoints: <PrimaryEndpoint>[ep2],
          tsMs: nowMs - 400000,
          sigEd25519: 'valid_ed25519_sig',
        ),
        isTablet: true,
        nowMs: nowMs,
      );
      expect(replayed, equals(FailoverResult.rejectedTimestampOutOfWindow));

      // 3. Forged signature must be rejected and security alert recorded.
      final FailoverResult forged = await connector.handleFailoverNotice(
        const FailoverNotice(
          newPrimaryId: 'dev-evil',
          newEpoch: 4,
          endpoints: <PrimaryEndpoint>[ep2],
          tsMs: nowMs,
          sigEd25519: 'forged_sig',
        ),
        isTablet: true,
        nowMs: nowMs,
      );
      expect(forged, equals(FailoverResult.rejectedInvalidSignature));
      expect(connector.state.localEpoch, equals(3));
      expect(created.first.isClosed, isFalse);

      // 4. Multi-endpoint failover falls through unreachable epBad to ep2, closing old FD.
      final FailoverResult applied = await connector.handleFailoverNotice(
        const FailoverNotice(
          newPrimaryId: 'dev-win-2',
          newEpoch: 4,
          endpoints: <PrimaryEndpoint>[epBad, ep2],
          tsMs: nowMs,
          sigEd25519: 'valid_ed25519_sig',
        ),
        isTablet: true,
        nowMs: nowMs,
      );
      expect(applied, equals(FailoverResult.applied));
      expect(created.length, equals(2));
      expect(created[0].isClosed, isTrue);
      expect(created[1].isClosed, isFalse);
      expect(created[1].connectionId, isNot(equals(created[0].connectionId)));
      expect(connector.state.localEpoch, equals(4));

      // 5. Backoff sequence 5s -> 10s -> 20s -> 40s -> 60s (+/-10%).
      expect(connector.nextReconnectDelayMs(0, jitterFactor: 0), equals(5000));
      expect(connector.nextReconnectDelayMs(1, jitterFactor: 0), equals(10000));
      expect(connector.nextReconnectDelayMs(2, jitterFactor: 0), equals(20000));
      expect(connector.nextReconnectDelayMs(3, jitterFactor: 0), equals(40000));
      expect(connector.nextReconnectDelayMs(4, jitterFactor: 0), equals(60000));
      expect(
        connector.nextReconnectDelayMs(4, jitterFactor: 1.0),
        equals(66000),
      );
      expect(
        connector.nextReconnectDelayMs(4, jitterFactor: -1.0),
        equals(54000),
      );

      // 6. markDisconnected schedules real backoff reconnect timer & triggers 30s banner.
      final DateTime t0 = DateTime.utc(2026, 12, 5, 10, 0, 0);
      connector.markDisconnected(now: t0, jitterFactor: 0);
      expect(connector.hasScheduledReconnect, isTrue);

      connector.updateUnreachableElapsed(
        now: t0.add(const Duration(seconds: 29)),
      );
      expect(connector.state.showUnreachableBanner, isFalse);

      connector.updateUnreachableElapsed(
        now: t0.add(const Duration(seconds: 30)),
      );
      expect(connector.state.showUnreachableBanner, isTrue);
      expect(connector.state.failoverCountdownSeconds, equals(60));
    },
  );

  test(
    'QrScannerChannel requires verifySignature (fail-closed), signs token, and enforces 300s expiry',
    () {
      const int nowMs = 1733390200000;
      const String validCanonical =
          'account-pair|192.0.2.10:41688|demo|abcd|1733390100000|1733390400000|tok_abc';

      bool verifier(String canonical, String sig) {
        return canonical == validCanonical && sig == 'sig_valid';
      }

      final QrParseResult okPair = QrScannerChannel.parseAndValidate(
        'botflow://account-pair?host=192.0.2.10&port=41688&acct=demo&spki=abcd&ts=1733390100&token=tok_abc&sig=sig_valid',
        nowMs: nowMs,
        verifySignature: verifier,
      );
      expect(okPair.isOk, isTrue);
      expect(okPair.payload?.token, equals('tok_abc'));

      // Tampering token with original signature must be rejected!
      final QrParseResult tamperedToken = QrScannerChannel.parseAndValidate(
        'botflow://account-pair?host=192.0.2.10&port=41688&acct=demo&spki=abcd&ts=1733390100&token=tok_evil&sig=sig_valid',
        nowMs: nowMs,
        verifySignature: verifier,
      );
      expect(tamperedToken.isOk, isFalse);
      expect(tamperedToken.errorCode, equals('ERR_SIG_INVALID'));

      // enroll/v1 scheme supported with signature verification.
      final QrParseResult okEnroll = QrScannerChannel.parseAndValidate(
        'enroll/v1?host=192.0.2.5&port=41688&acct=demo&spki=ef01&ts=1733390150&token=t2&sig=sig2',
        nowMs: nowMs,
        verifySignature: (String canonical, String sig) =>
            canonical.endsWith('|t2') && sig == 'sig2',
      );
      expect(okEnroll.isOk, isTrue);
      expect(okEnroll.payload?.schemeType, equals('enroll/v1'));

      // Expired (> 300s old).
      final QrParseResult expired = QrScannerChannel.parseAndValidate(
        'botflow://account-pair?host=192.0.2.10&port=41688&acct=demo&spki=abcd&ts=1733389800&sig=sig_valid',
        nowMs: nowMs,
        verifySignature: (_, __) => true,
      );
      expect(expired.isOk, isFalse);
      expect(expired.errorCode, equals('ERR_EXPIRED'));
    },
  );

  test(
    'Presence monotonic seq & Chat conv_seq ordering + idempotent clientMsgId + NaN guard',
    () {
      final PresenceNotifier presence = PresenceNotifier(
        const PresenceState(entries: <int, BotPresenceEntry>{}),
      );
      expect(
        presence.applyPush(
          const BotPresenceEntry(
            botId: 1,
            status: BotPresenceStatus.streaming,
            presenceSeq: 10,
            execDeviceId: 'dev-a',
          ),
        ),
        isTrue,
      );
      expect(
        presence.applyPush(
          const BotPresenceEntry(
            botId: 1,
            status: BotPresenceStatus.idle,
            presenceSeq: 9,
            execDeviceId: 'dev-a',
          ),
        ),
        isFalse,
      );
      expect(presence.state.isBotBusy(1), isTrue);

      final ChatNotifier chat = ChatNotifier(
        const ChatState(
          activeConvId: 1,
          messagesByConv: <int, List<ChatMessage>>{},
          queuedByConv: <int, List<QueuedMessage>>{},
          draftsByConv: <int, String>{},
          usageByConv: <int, ContextUsage>{},
          compactionsByConv: <int, List<CompactionMarker>>{},
        ),
      );
      chat.upsertMessage(
        const ChatMessage(
          convId: 1,
          convSeq: 5,
          clientMsgId: 'm5',
          senderName: 'Bot',
          isUser: false,
          content: 'second',
          createdAtMs: 100,
        ),
      );
      chat.upsertMessage(
        const ChatMessage(
          convId: 1,
          convSeq: 2,
          clientMsgId: 'm2',
          senderName: '我',
          isUser: true,
          content: 'first',
          createdAtMs: 999,
        ),
      );
      chat.upsertMessage(
        const ChatMessage(
          convId: 1,
          convSeq: 5,
          clientMsgId: 'm5',
          senderName: 'Bot',
          isUser: false,
          content: 'second-updated',
          createdAtMs: 105,
        ),
      );
      final List<ChatMessage> msgs = chat.state.messagesFor(1);
      expect(msgs.length, equals(2));
      expect(msgs[0].convSeq, equals(2));
      expect(msgs[1].content, equals('second-updated'));

      const ContextUsage zeroWindow =
          ContextUsage(usedTokens: 100, windowSize: 0);
      expect(zeroWindow.ratio, equals(0.0));
    },
  );
}
