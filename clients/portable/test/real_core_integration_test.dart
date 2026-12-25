import 'dart:async';
import 'dart:convert';
import 'dart:io';
import 'dart:typed_data';

import 'package:crypto/crypto.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/plat/network_type_channel.dart';
import 'package:botflow_portable/plat/qr_scanner_channel.dart';
import 'package:botflow_portable/shared/media/attachment_transfer.dart';
import 'package:botflow_portable/shared/media/http_blob_transport.dart';
import 'package:botflow_portable/shared/proto/ed25519_verifier.dart';
import 'package:botflow_portable/shared/proto/gen/rpc.gen.dart';
import 'package:botflow_portable/shared/proto/http_ws_transport.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/chat_state.dart';
import 'package:botflow_portable/shared/state/primary_session_controller.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';

String _resolveCoreBinaryPath() {
  final String? fromEnv = Platform.environment['BOTFLOW_CORE_BIN'];
  if (fromEnv != null && fromEnv.isNotEmpty && File(fromEnv).existsSync()) {
    return fromEnv;
  }
  final Directory cwd = Directory.current;
  final List<String> candidates = <String>[
    '${cwd.parent.parent.path}/build/botflow-core',
    '${cwd.path}/build/botflow-core',
  ];
  for (final String candidate in candidates) {
    if (File(candidate).existsSync()) {
      return candidate;
    }
  }
  return candidates.first;
}

Future<int> _pickEphemeralPort() async {
  final ServerSocket sock =
      await ServerSocket.bind(InternetAddress.loopbackIPv4, 0);
  final int port = sock.port;
  await sock.close();
  return port;
}

// Valid 1x1 PNG (68 bytes) accepted by C11 preview / sips / thumbnailer.
final Uint8List _kValidPngBytes = base64Decode(
  'iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mNk+A8AAQUBAScY42YAAAAASUVORK5CYII=',
);

bool _hasImageMagicHeader(Uint8List bytes) {
  if (bytes.length < 4) {
    return false;
  }
  final bool isPng = bytes[0] == 0x89 &&
      bytes[1] == 0x50 &&
      bytes[2] == 0x4E &&
      bytes[3] == 0x47;
  final bool isJpeg = bytes[0] == 0xFF && bytes[1] == 0xD8;
  final bool isWebp = bytes.length >= 12 &&
      bytes[0] == 0x52 &&
      bytes[1] == 0x49 &&
      bytes[2] == 0x46 &&
      bytes[3] == 0x46;
  return isPng || isJpeg || isWebp;
}

void main() {
  final String coreBin = _resolveCoreBinaryPath();
  final bool hasCoreBinary = File(coreBin).existsSync();

  group('Real C11 botflow-core E2E integration', () {
    late Directory tempDataDir;
    late Process coreProc;
    late int httpPort;
    const String authToken = 'bf_portable_real_e2e_token_2026';

    setUpAll(() async {
      if (!hasCoreBinary) {
        fail('botflow-core binary not found at $coreBin');
      }
      tempDataDir = await Directory.systemTemp.createTemp('bf_portable_e2e_');
      httpPort = await _pickEphemeralPort();
      final String ipcPath = '${tempDataDir.path}/core.sock';

      coreProc = await Process.start(
        coreBin,
        <String>[
          '--headless',
          '--data-dir',
          tempDataDir.path,
          '--ipc',
          ipcPath,
          '--host',
          '127.0.0.1',
          '--http-port',
          httpPort.toString(),
          '--auth-token-env',
          'BF_E2E_AUTH_TOKEN',
          '--device-id',
          'dev-mac-e2e-primary',
        ],
        environment: <String, String>{
          ...Platform.environment,
          'BF_E2E_AUTH_TOKEN': authToken,
        },
      );

      // Drain stdout/stderr so subprocess never blocks on pipe buffers.
      coreProc.stdout.transform(utf8.decoder).listen((_) {});
      coreProc.stderr.transform(utf8.decoder).listen((_) {});

      // Poll dm.ping until core HTTP RPC listener is ready (up to 6s).
      final PrimaryConnectionConfig probeCfg = PrimaryConnectionConfig(
        host: '127.0.0.1',
        port: httpPort,
        scheme: 'http',
        authToken: authToken,
        connectTimeout: const Duration(milliseconds: 500),
        requestTimeout: const Duration(seconds: 2),
      );
      bool ready = false;
      final DateTime deadline = DateTime.now().add(const Duration(seconds: 6));
      while (DateTime.now().isBefore(deadline)) {
        final PrimaryConnectivityResult res =
            await HttpWsPrimaryTransport.testConnectivity(probeCfg);
        if (res.ok) {
          ready = true;
          break;
        }
        await Future<void>.delayed(const Duration(milliseconds: 120));
      }
      expect(ready, isTrue, reason: 'botflow-core failed to start on :$httpPort');
    });

    tearDownAll(() async {
      coreProc.kill(ProcessSignal.sigterm);
      try {
        await coreProc.exitCode.timeout(const Duration(seconds: 3));
      } on TimeoutException {
        coreProc.kill(ProcessSignal.sigkill);
      }
      if (tempDataDir.existsSync()) {
        await tempDataDir.delete(recursive: true);
      }
    });

    test(
      '1. Connectivity test (dm.ping + dm.hello), WS push handshake, live hydration & chat persistence',
      () async {
        final ProviderContainer container = ProviderContainer();
        addTearDown(container.dispose);

        final PrimarySessionController session =
            container.read(primarySessionControllerProvider);

        // Wrong token must fail closed cleanly.
        final PrimaryConnectivityResult badToken =
            await session.testConnectivity(
          PrimaryConnectionConfig(
            host: '127.0.0.1',
            port: httpPort,
            scheme: 'http',
            authToken: 'wrong_token_denied',
          ),
        );
        expect(badToken.ok, isFalse);

        // Valid token succeeds with real RTT, device_id, boot_id.
        final PrimaryConnectionConfig validCfg = PrimaryConnectionConfig(
          host: '127.0.0.1',
          port: httpPort,
          scheme: 'http',
          authToken: authToken,
          accountName: 'e2e_user',
        );
        final PrimaryConnectivityResult okProbe =
            await session.testConnectivity(validCfg, isTablet: true);
        expect(okProbe.ok, isTrue, reason: okProbe.errorMessage);
        expect(okProbe.rttMs, greaterThanOrEqualTo(0));
        expect(okProbe.deviceId, equals('dev-mac-e2e-primary'));

        // Full connect (HTTP + WS dm.hello handshake) + live hydration.
        final bool connected = await session.connectAndSync(
          validCfg,
          isTablet: true,
          persist: false,
        );
        expect(connected, isTrue);

        final PortableRpcClient rpc = container.read(primaryConnectorProvider);
        expect(rpc, isA<PrimaryConnector>());
        final PrimaryConnector connector = rpc as PrimaryConnector;
        expect(connector.state.status, equals(PrimaryConnStatus.connected));
        expect(container.read(accountProvider).enrolled, isTrue);
        expect(container.read(accountProvider).primaryPort, equals(httpPort));

        // Create a real project in C11 SQLite via chat.proj.create.
        final Map<String, Object?> projRes = await connector.call(
          'chat.proj.create',
          <String, Object?>{
            'name': '便携端真核联调项目',
            'work_dir': tempDataDir.path,
            'manager_vendor': 'claude',
          },
        );
        expect(projRes['ok'], isTrue, reason: 'chat.proj.create: $projRes');
        final int projId = (projRes['id'] as num?)?.toInt() ??
            (projRes['proj_id'] as num?)?.toInt() ??
            0;
        expect(projId, greaterThan(0));

        // Create a real bot & conversation inside the project.
        final Map<String, Object?> botRes = await connector.call(
          'chat.bot.create',
          <String, Object?>{
            'proj_id': projId,
            'name': '真核测试 Bot',
            'vendor': 'claude',
            'model': 'claude-opus-4-6',
          },
        );
        expect(botRes['ok'], isTrue, reason: 'chat.bot.create: $botRes');
        final int botId = (botRes['id'] as num?)?.toInt() ??
            (botRes['bot_id'] as num?)?.toInt() ??
            0;
        expect(botId, greaterThan(0));

        final Map<String, Object?> convRes = await connector.call(
          'chat.conv.create',
          <String, Object?>{
            'proj_id': projId,
            'kind': 'named_group',
            'title': '真核消息会话',
            'bots': <int>[botId],
          },
        );
        expect(convRes['ok'], isTrue, reason: 'chat.conv.create: $convRes');
        final int convId = (convRes['id'] as num?)?.toInt() ??
            (convRes['conv_id'] as num?)?.toInt() ??
            0;
        expect(convId, greaterThan(0));

        // Send a real message persisted in C11 SQLite.
        const String msgBody = '便携端直连真 botflow-core 验收消息';
        final Map<String, Object?> sendRes = await connector.call(
          'chat.msg.send',
          <String, Object?>{
            'conv_id': convId,
            'bot_id': botId,
            'text': msgBody,
            'client_msg_id': 'e2e_msg_1',
          },
        );
        expect(sendRes['ok'], isTrue, reason: 'chat.msg.send: $sendRes');

        // Re-sync all Riverpod stores from live core and verify hydrated data.
        await session.syncAllFromCore();
        final WorkspaceState ws = container.read(workspaceProvider);
        expect(
          ws.projects.any((ProjectItem p) => p.id == projId),
          isTrue,
        );
        expect(
          ws.bots.any((BotItem b) => b.id == botId && b.name == '真核测试 Bot'),
          isTrue,
        );
        expect(
          ws.conversations.any((ConversationItem c) => c.id == convId),
          isTrue,
        );

        await container.read(chatProvider.notifier).loadHistory(convId: convId);
        final List<ChatMessage> history =
            container.read(chatProvider).messagesFor(convId);
        expect(
          history.any((ChatMessage m) => m.content.contains(msgBody)),
          isTrue,
        );

        await connector.dispose();
      },
    );

    test(
      '2. Real Ed25519 QR verification (RFC 8032 valid/tampered/fail-closed) + C11 dev.cluster.enroll(issue_qr)',
      () async {
        final ProviderContainer container = ProviderContainer();
        addTearDown(container.dispose);

        final PrimarySessionController session =
            container.read(primarySessionControllerProvider);
        final PrimaryConnectionConfig cfg = PrimaryConnectionConfig(
          host: '127.0.0.1',
          port: httpPort,
          scheme: 'http',
          authToken: authToken,
        );
        expect(
          await session.connectAndSync(cfg, persist: false),
          isTrue,
        );

        final PrimaryConnector connector =
            container.read(primaryConnectorProvider) as PrimaryConnector;

        // Exercise real C11 0x04 /rpc/sensitive dev.cluster.enroll (login + issue_qr).
        final Map<String, Object?> loginRes = await connector.callSensitive(
          BfRpcIds.devClusterEnroll,
          'dev.cluster.enroll',
          <String, Object?>{
            'action': 'login',
            'account_name': 'demo_e2e',
            'passphrase': 'StrongE2EPassphrase!2026',
          },
        );
        expect(loginRes['ok'], isTrue, reason: 'enroll login: $loginRes');

        final Map<String, Object?> qrRes = await connector.callSensitive(
          BfRpcIds.devClusterEnroll,
          'dev.cluster.enroll',
          <String, Object?>{'action': 'issue_qr'},
        );
        expect(qrRes['ok'], isTrue, reason: 'enroll issue_qr: $qrRes');
        final String issuedUri = (qrRes['qr_uri'] ?? '').toString();
        final String corePubHex = (qrRes['ed25519_pub'] ?? '').toString();
        expect(issuedUri, startsWith('botflow://account-pair?'));
        expect(issuedUri, contains('&sig='));
        expect(corePubHex.length, equals(64));

        // Cross-language real verification: C11 Ed25519 signature verified by Dart RFC 8032!
        final Uint8List? corePubKey = Ed25519Crypto.decodeHex(corePubHex);
        expect(corePubKey, isNotNull);
        final QrParseResult c11LiveParsed = QrScannerChannel.parseAndValidate(
          issuedUri,
          verifySignature: Ed25519Crypto.buildQrVerifier(
            trustedPublicKey: corePubKey,
          ),
        );
        expect(
          c11LiveParsed.isOk,
          isTrue,
          reason: 'C11 issued QR failed Dart Ed25519 verify: ${c11LiveParsed.errorCode}',
        );
        expect(c11LiveParsed.payload?.accountId, equals('demo_e2e'));

        // Tamper 1 character in C11-issued QR -> Dart RFC 8032 verifier MUST reject!
        final QrParseResult c11Tampered = QrScannerChannel.parseAndValidate(
          issuedUri.replaceFirst('account=demo_e2e', 'account=demo_e2f'),
          verifySignature: Ed25519Crypto.buildQrVerifier(
            trustedPublicKey: corePubKey,
          ),
        );
        expect(c11Tampered.isOk, isFalse);
        expect(c11Tampered.errorCode, equals('ERR_SIG_INVALID'));

        // Verify RFC 8032 Ed25519 sign + verify + tamper rejection + fail-closed.
        final Uint8List seed = Uint8List.fromList(
          List<int>.generate(32, (int i) => (i * 17 + 5) & 0xFF),
        );
        final Uint8List pubKey = Ed25519Crypto.publicKeyFromSeed(seed);
        final DateTime now = DateTime.utc(2026, 12, 6, 12, 0, 0);
        final int expMs =
            now.add(const Duration(minutes: 5)).millisecondsSinceEpoch;

        // C11 cluster QR format: unsigned prefix before &sig=
        final String c11Unsigned =
            'botflow://account-pair?account=demo_e2e&group=0102030405060708&token=tok123456&exp=$expMs';
        final Uint8List c11Sig = Ed25519Crypto.sign(
          seed32: seed,
          message: Uint8List.fromList(utf8.encode(c11Unsigned)),
        );
        final String c11SignedUri =
            '$c11Unsigned&sig=${Ed25519Crypto.encodeHex(c11Sig)}';

        final QrSignatureVerifier realVerifier =
            Ed25519Crypto.buildQrVerifier(trustedPublicKey: pubKey);
        final QrParseResult okParsed = QrScannerChannel.parseAndValidate(
          c11SignedUri,
          verifySignature: realVerifier,
          nowMs: now.millisecondsSinceEpoch,
        );
        expect(okParsed.isOk, isTrue, reason: okParsed.errorCode);
        expect(okParsed.payload?.accountId, equals('demo_e2e'));
        expect(okParsed.payload?.token, equals('tok123456'));

        // Tamper 1 character in payload -> MUST fail closed with ERR_SIG_INVALID.
        final String tamperedPayloadUri =
            c11SignedUri.replaceFirst('tok123456', 'tok123457');
        final QrParseResult tamperedPayloadRes =
            QrScannerChannel.parseAndValidate(
          tamperedPayloadUri,
          verifySignature: realVerifier,
          nowMs: now.millisecondsSinceEpoch,
        );
        expect(tamperedPayloadRes.isOk, isFalse);
        expect(tamperedPayloadRes.errorCode, equals('ERR_SIG_INVALID'));

        // Tamper 1 byte in signature -> MUST fail closed with ERR_SIG_INVALID.
        final Uint8List badSig = Uint8List.fromList(c11Sig);
        badSig[0] ^= 0x01;
        final String tamperedSigUri =
            '$c11Unsigned&sig=${Ed25519Crypto.encodeHex(badSig)}';
        final QrParseResult tamperedSigRes = QrScannerChannel.parseAndValidate(
          tamperedSigUri,
          verifySignature: realVerifier,
          nowMs: now.millisecondsSinceEpoch,
        );
        expect(tamperedSigRes.isOk, isFalse);
        expect(tamperedSigRes.errorCode, equals('ERR_SIG_INVALID'));

        // Missing public key -> fail-closed false.
        final QrParseResult noKeyRes = QrScannerChannel.parseAndValidate(
          c11SignedUri,
          verifySignature: Ed25519Crypto.buildQrVerifier(),
          nowMs: now.millisecondsSinceEpoch,
        );
        expect(noKeyRes.isOk, isFalse);
        expect(noKeyRes.errorCode, equals('ERR_SIG_INVALID'));

        await connector.dispose();
      },
    );

    test(
      '3. >20 MiB (21 MiB) streaming upload via POST /file/upload in <=64 KiB raw chunks + SHA-256 disk parity + image thumb/original preview',
      () async {
        final ProviderContainer container = ProviderContainer();
        addTearDown(container.dispose);

        final PrimarySessionController session =
            container.read(primarySessionControllerProvider);
        final PrimaryConnectionConfig cfg = PrimaryConnectionConfig(
          host: '127.0.0.1',
          port: httpPort,
          scheme: 'http',
          authToken: authToken,
        );
        expect(
          await session.connectAndSync(cfg, persist: false),
          isTrue,
        );

        final PrimaryConnector connector =
            container.read(primaryConnectorProvider) as PrimaryConnector;
        final HttpBlobChannelTransport httpBlob =
            container.read(blobChannelTransportProvider)
                as HttpBlobChannelTransport;
        final AttachmentTransferService transfer = AttachmentTransferService(
          rpcClient: connector,
          blobTransport: httpBlob,
          networkTypeChannel: NetworkTypeChannel(),
        );

        // Create a project first so tool.file.preview_token(5683) can scope the attachment.
        final Map<String, Object?> projRes = await connector.call(
          'chat.proj.create',
          <String, Object?>{
            'name': '大文件与图片预览测试项目',
            'work_dir': tempDataDir.path,
            'manager_vendor': 'claude',
          },
        );
        final int projId = (projRes['id'] as num?)?.toInt() ?? 1;

        // A. Generate deterministic 21 MiB file (> 20 MiB threshold) & compute SHA-256.
        const int targetBytes = 21 * 1024 * 1024;
        final File bigFile = File('${tempDataDir.path}/video_21mib.bin');
        final Uint8List patternBlock = Uint8List.fromList(
          List<int>.generate(64 * 1024, (int i) => (i * 31 + 7) & 0xFF),
        );
        final IOSink sink = bigFile.openWrite();
        for (int i = 0; i < targetBytes ~/ patternBlock.length; i += 1) {
          sink.add(patternBlock);
        }
        await sink.flush();
        await sink.close();
        expect(bigFile.lengthSync(), equals(targetBytes));

        final Digest expectedBigSha = await sha256.bind(bigFile.openRead()).first;

        final AttachmentUploadResult bigUpload = await transfer.uploadStream(
          fileName: 'video_21mib.mp4',
          mimeType: 'video/mp4',
          sizeBytes: targetBytes,
          filePath: bigFile.path,
          projId: projId,
        );

        expect(bigUpload.ok, isTrue, reason: bigUpload.errorMessage);
        expect(bigUpload.track, equals(UploadTrack.httpStream));
        expect(bigUpload.deliveryMode, equals('path_ref'));
        expect(bigUpload.maxChunkBytes, lessThanOrEqualTo(64 * 1024));
        expect(bigUpload.maxChunkBytes, greaterThan(0));
        expect(bigUpload.chunksSent, greaterThanOrEqualTo(336));
        expect(bigUpload.sizeBytes, equals(targetBytes));
        expect(bigUpload.sha256Hex, equals(expectedBigSha.toString()));
        expect(bigUpload.path, isNotEmpty);

        // Verify the uploaded file exists on disk with exact size & SHA-256!
        final File savedOnCore = File(bigUpload.path);
        expect(savedOnCore.existsSync(), isTrue);
        expect(savedOnCore.lengthSync(), equals(targetBytes));
        final Digest diskSha = await sha256.bind(savedOnCore.openRead()).first;
        expect(diskSha.toString(), equals(expectedBigSha.toString()));

        // B. Upload real PNG image -> tool.file.preview_token(5683) -> GET ?thumb=1 & original.
        final AttachmentUploadResult imgUpload = await transfer.uploadStream(
          fileName: 'preview_shot.png',
          mimeType: 'image/png',
          sizeBytes: _kValidPngBytes.length,
          fallbackBytes: _kValidPngBytes,
          projId: projId,
        );
        expect(imgUpload.ok, isTrue, reason: imgUpload.errorMessage);
        final String uploadedImgPath = imgUpload.path;
        expect(uploadedImgPath, isNotEmpty);

        final Map<String, Object?> tokenRes = await connector.call(
          'tool.file.preview_token',
          <String, Object?>{
            'proj_id': projId,
            'file_path': uploadedImgPath,
          },
          linkId: BfRpcIds.toolFilePreviewToken,
        );
        expect(tokenRes['ok'], isTrue, reason: 'preview_token: $tokenRes');
        final String previewToken = (tokenRes['token'] ?? '').toString();
        expect(previewToken, isNotEmpty);

        final Uint8List? thumbBytes = await httpBlob.fetchPreviewBytes(
          token: previewToken,
          thumb: true,
        );
        expect(thumbBytes, isNotNull);
        expect(_hasImageMagicHeader(thumbBytes ?? Uint8List(0)), isTrue);

        final Uint8List? origBytes = await httpBlob.fetchPreviewBytes(
          token: previewToken,
          thumb: false,
        );
        expect(origBytes, isNotNull);
        expect(origBytes, equals(_kValidPngBytes));

        await connector.dispose();
      },
    );

    test(
      '4. Zero-token cold-start closed-loop enroll: passphrase login (wrong rejected, right exchanges session_token) & live C11 QR join_qr (Ed25519 + one-time replay rejection) + dynamic failover pubkey sync',
      () async {
        // First, issue a fresh real C11 signed QR from the authenticated primary.
        final ProviderContainer adminContainer = ProviderContainer();
        addTearDown(adminContainer.dispose);
        expect(
          await adminContainer
              .read(primarySessionControllerProvider)
              .connectAndSync(
                PrimaryConnectionConfig(
                  host: '127.0.0.1',
                  port: httpPort,
                  scheme: 'http',
                  authToken: authToken,
                ),
                persist: false,
              ),
          isTrue,
        );
        final PrimaryConnector adminRpc =
            adminContainer.read(primaryConnectorProvider) as PrimaryConnector;
        final Map<String, Object?> qrRes = await adminRpc.callSensitive(
          BfRpcIds.devClusterEnroll,
          'dev.cluster.enroll',
          <String, Object?>{'action': 'issue_qr'},
        );
        expect(qrRes['ok'], isTrue, reason: 'issue_qr: $qrRes');
        final String liveC11QrUri = (qrRes['qr_uri'] ?? '').toString();
        final String corePubHex = (qrRes['ed25519_pub'] ?? '').toString();
        expect(liveC11QrUri, startsWith('botflow://account-pair?'));
        expect(corePubHex.length, equals(64));
        await adminRpc.dispose();

        // A. Cold-start ZERO-TOKEN container -> Account + Passphrase enroll (Path 2).
        final ProviderContainer passContainer = ProviderContainer();
        addTearDown(passContainer.dispose);
        expect(passContainer.read(accountProvider).enrolled, isFalse);

        // Wrong passphrase MUST be rejected with zero token.
        final Uint8List wrongPassBytes =
            Uint8List.fromList(utf8.encode('WrongPassphrase!999'));
        final bool wrongOk = await passContainer
            .read(primarySessionControllerProvider)
            .enrollWithPassphraseAndSync(
              config: PrimaryConnectionConfig(
                host: '127.0.0.1',
                port: httpPort,
                scheme: 'http',
              ),
              accountName: 'demo_e2e',
              passphraseBytes: wrongPassBytes,
              persist: false,
            );
        expect(wrongOk, isFalse);
        expect(wrongPassBytes.every((int b) => b == 0), isTrue);
        expect(passContainer.read(accountProvider).enrolled, isFalse);

        // Right passphrase with ZERO token -> C11 /rpc/sensitive exchanges session_token + ed25519_pub!
        final Uint8List rightPassBytes =
            Uint8List.fromList(utf8.encode('StrongE2EPassphrase!2026'));
        final bool passOk = await passContainer
            .read(primarySessionControllerProvider)
            .enrollWithPassphraseAndSync(
              config: PrimaryConnectionConfig(
                host: '127.0.0.1',
                port: httpPort,
                scheme: 'http',
              ),
              accountName: 'demo_e2e',
              passphraseBytes: rightPassBytes,
              persist: false,
            );
        expect(passOk, isTrue);
        expect(rightPassBytes.every((int b) => b == 0), isTrue);
        expect(passContainer.read(accountProvider).enrolled, isTrue);
        expect(passContainer.read(accountProvider).accountName, equals('demo_e2e'));
        expect(
          Ed25519Crypto.encodeHex(
            passContainer.read(trustedGroupPublicKeyProvider) ?? Uint8List(0),
          ),
          equals(corePubHex),
        );
        expect(
          (passContainer.read(primaryConnectorProvider) as PrimaryConnector)
              .state
              .status,
          equals(PrimaryConnStatus.connected),
        );
        expect(passContainer.read(workspaceProvider).projects, isNotEmpty);
        await (passContainer.read(primaryConnectorProvider) as PrimaryConnector)
            .dispose();

        // B. Second cold-start ZERO-TOKEN container -> Real C11 QR join_qr (Path 1).
        final ProviderContainer qrContainer = ProviderContainer();
        addTearDown(qrContainer.dispose);
        expect(qrContainer.read(accountProvider).enrolled, isFalse);
        expect(qrContainer.read(trustedGroupPublicKeyProvider), isNull);

        final QrParseResult parsed = QrScannerChannel.parseAndValidate(
          liveC11QrUri,
          verifySignature: qrContainer.read(qrSignatureVerifierProvider),
          verifySignatureLocally: false,
        );
        expect(parsed.isOk, isTrue, reason: parsed.errorCode);

        final bool qrOk = await qrContainer
            .read(primarySessionControllerProvider)
            .enrollWithQrAndSync(
              payload: parsed.payload!,
              fallbackConfig: PrimaryConnectionConfig(
                host: '127.0.0.1',
                port: httpPort,
                scheme: 'http',
              ),
              rawQrUri: liveC11QrUri,
              persist: false,
            );
        expect(qrOk, isTrue);
        expect(qrContainer.read(accountProvider).enrolled, isTrue);
        expect(qrContainer.read(accountProvider).accountName, equals('demo_e2e'));
        expect(
          Ed25519Crypto.encodeHex(
            qrContainer.read(trustedGroupPublicKeyProvider) ?? Uint8List(0),
          ),
          equals(corePubHex),
        );
        expect(
          (qrContainer.read(primaryConnectorProvider) as PrimaryConnector)
              .state
              .status,
          equals(PrimaryConnStatus.connected),
        );
        expect(qrContainer.read(workspaceProvider).projects, isNotEmpty);
        await (qrContainer.read(primaryConnectorProvider) as PrimaryConnector)
            .dispose();

        // C. Replaying the exact same consumed QR token MUST be rejected by C11!
        final ProviderContainer replayContainer = ProviderContainer();
        addTearDown(replayContainer.dispose);
        final bool replayOk = await replayContainer
            .read(primarySessionControllerProvider)
            .enrollWithQrAndSync(
              payload: parsed.payload!,
              fallbackConfig: PrimaryConnectionConfig(
                host: '127.0.0.1',
                port: httpPort,
                scheme: 'http',
              ),
              rawQrUri: liveC11QrUri,
              persist: false,
            );
        expect(replayOk, isFalse);
        expect(replayContainer.read(accountProvider).enrolled, isFalse);
      },
    );
  });
}
