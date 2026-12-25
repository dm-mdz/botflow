import 'dart:async';
import 'dart:typed_data';

import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/proto/reconnect_timer_controller.dart';
import 'package:botflow_portable/shared/state/keyed_debounce_scheduler.dart';

class _TimerTestTransport implements PrimaryTransport {
  _TimerTestTransport(this.connectionId, this.endpoint);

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
  Future<void> closeGracefully() async => _closed = true;

  @override
  Future<void> sendRegister(Map<String, Object?> payload) async {}

  @override
  Future<Map<String, Object?>> sendRpc({
    required int linkId,
    required String method,
    required Map<String, Object?> params,
    required int frameFlags,
  }) async =>
      const <String, Object?>{'ok': true};
}

void main() {
  group('[BF-679] W3-MOB-A Portable Timer Consolidation', () {
    test('KeyedDebounceScheduler coalesces per key, supports re-entrant schedule, cancel & dispose', () async {
      final KeyedDebounceScheduler debouncer = KeyedDebounceScheduler();
      final List<String> fired = <String>[];

      debouncer.schedule('sync', const Duration(milliseconds: 25), () {
        fired.add('sync-1');
      });
      debouncer.schedule('sync', const Duration(milliseconds: 25), () {
        expect(debouncer.hasPending('sync'), isFalse);
        fired.add('sync-2');
        // Re-entrant schedule for the same key must survive cleanly.
        debouncer.schedule('sync', const Duration(milliseconds: 20), () {
          fired.add('sync-reentrant');
        });
      });
      debouncer.schedule('todos', const Duration(milliseconds: 25), () {
        fired.add('todos');
      });
      debouncer.schedule('topology', const Duration(milliseconds: 25), () {
        fired.add('topology');
      });
      expect(debouncer.activeCount, equals(3));

      debouncer.cancel('topology');
      expect(debouncer.activeCount, equals(2));
      expect(debouncer.hasPending('topology'), isFalse);

      await Future<void>.delayed(const Duration(milliseconds: 80));
      expect(fired, equals(<String>['sync-2', 'todos', 'sync-reentrant']));
      expect(debouncer.activeCount, equals(0));

      // dispose() cancels pending timers and ignores subsequent schedule() calls.
      debouncer.schedule('sync', const Duration(milliseconds: 25), () {
        fired.add('should-never-run');
      });
      expect(debouncer.activeCount, equals(1));
      debouncer.dispose();
      expect(debouncer.isDisposed, isTrue);
      expect(debouncer.activeCount, equals(0));

      debouncer.schedule('after-dispose', const Duration(milliseconds: 10), () {
        fired.add('also-never-run');
      });
      expect(debouncer.activeCount, equals(0));
      await Future<void>.delayed(const Duration(milliseconds: 45));
      expect(fired, equals(<String>['sync-2', 'todos', 'sync-reentrant']));
    });

    test('ReconnectTimerController enforces re-entrant scheduleReconnect, idempotent ticker, resumable pause vs permanent dispose', () async {
      final ReconnectTimerController ctrl = ReconnectTimerController();
      int fires = 0;

      // 1. Re-entrancy: _reconnectTimer is cleared BEFORE onFire so re-arming survives.
      final Completer<void> secondArmed = Completer<void>();
      ctrl.scheduleReconnect(const Duration(milliseconds: 15), () async {
        fires += 1;
        expect(ctrl.hasPendingReconnect, isFalse);
        ctrl.scheduleReconnect(const Duration(milliseconds: 15), () async {
          fires += 1;
        });
        expect(ctrl.hasPendingReconnect, isTrue);
        secondArmed.complete();
      });
      expect(ctrl.hasPendingReconnect, isTrue);
      await secondArmed.future;
      expect(ctrl.hasPendingReconnect, isTrue);
      await Future<void>.delayed(const Duration(milliseconds: 45));
      expect(fires, equals(2));
      expect(ctrl.hasPendingReconnect, isFalse);

      // 2. Idempotent startUnreachableTicker preserves single ticker instance.
      int ticks = 0;
      ctrl.startUnreachableTicker(
        () => ticks += 1,
        interval: const Duration(milliseconds: 20),
      );
      ctrl.startUnreachableTicker(
        () => ticks += 100,
        interval: const Duration(milliseconds: 5),
      );
      expect(ctrl.isUnreachableTicking, isTrue);
      await Future<void>.delayed(const Duration(milliseconds: 55));
      expect(ticks, greaterThanOrEqualTo(1));
      expect(ticks, lessThan(20));

      // 3. pauseForBackground cancels both timers WITHOUT setting isDisposed.
      ctrl.scheduleReconnect(const Duration(seconds: 5), () async {
        fires += 99;
      });
      expect(ctrl.hasPendingReconnect, isTrue);
      ctrl.pauseForBackground();
      expect(ctrl.hasPendingReconnect, isFalse);
      expect(ctrl.isUnreachableTicking, isFalse);
      expect(ctrl.isDisposed, isFalse);

      // Resumable after pauseForBackground:
      ctrl.startUnreachableTicker(
        () => ticks += 1,
        interval: const Duration(milliseconds: 20),
      );
      ctrl.scheduleReconnect(const Duration(seconds: 5), () async {});
      expect(ctrl.isUnreachableTicking, isTrue);
      expect(ctrl.hasPendingReconnect, isTrue);

      // 4. dispose() permanently closes and blocks subsequent scheduling.
      ctrl.dispose();
      expect(ctrl.isDisposed, isTrue);
      expect(ctrl.hasPendingReconnect, isFalse);
      expect(ctrl.isUnreachableTicking, isFalse);

      ctrl.scheduleReconnect(const Duration(milliseconds: 10), () async {
        fires += 1000;
      });
      ctrl.startUnreachableTicker(() => ticks += 1000);
      expect(ctrl.hasPendingReconnect, isFalse);
      expect(ctrl.isUnreachableTicking, isFalse);
    });

    test('PrimaryConnector delegates hasScheduledReconnect & hasActiveUnreachableTicker across disconnect/background/resume/dispose', () async {
      final PrimaryConnector connector = PrimaryConnector(
        transportFactory: (PrimaryEndpoint ep, int id) async =>
            _TimerTestTransport(id, ep),
        ed25519Verifier: ({required publicKey, required message, required signatureHex}) => true,
        trustedGroupPublicKey: Uint8List(32),
      );
      const PrimaryEndpoint ep = PrimaryEndpoint(
        deviceId: 'dev-mac-1',
        host: '127.0.0.1',
        port: 41689,
        spkiFingerprint: 'sha256:testfp',
      );
      expect(await connector.connect(ep, isTablet: false), isTrue);
      expect(connector.hasScheduledReconnect, isFalse);
      expect(connector.hasActiveUnreachableTicker, isFalse);

      connector.markDisconnected();
      expect(connector.hasScheduledReconnect, isTrue);
      expect(connector.hasActiveUnreachableTicker, isTrue);

      connector.setAppBackgrounded(true);
      expect(connector.hasScheduledReconnect, isFalse);
      expect(connector.hasActiveUnreachableTicker, isFalse);

      connector.setAppBackgrounded(false);
      expect(connector.hasScheduledReconnect, isTrue);
      expect(connector.hasActiveUnreachableTicker, isTrue);

      await connector.dispose();
      expect(connector.hasScheduledReconnect, isFalse);
      expect(connector.hasActiveUnreachableTicker, isFalse);
    });
  });
}
