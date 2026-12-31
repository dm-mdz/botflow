import 'package:flutter_riverpod/flutter_riverpod.dart';

/// Real-time cross-device alert event emitted by `BF-617` `TOPIC_TODO(8)` and
/// `TOPIC_TASK(7)` push listeners to drive the top 3s solid toast banner.
class CrossDeviceAlertEvent {
  const CrossDeviceAlertEvent({
    required this.kind,
    required this.refId,
    required this.projId,
    required this.title,
    this.subtitle = '',
    this.isHighRisk = false,
    required this.createdAtMs,
  });

  /// `'todo'` | `'decision'`
  final String kind;
  final String refId;
  final int projId;
  final String title;
  final String subtitle;
  final bool isHighRisk;
  final int createdAtMs;
}

/// Shared Riverpod provider defined inside W1-B so `main.dart` and `primary_push_bridge.dart`
/// compile independently without coupling to W1-C `app_providers.dart`.
final StateProvider<CrossDeviceAlertEvent?> crossDeviceAlertProvider =
    StateProvider<CrossDeviceAlertEvent?>((Ref ref) => null);
