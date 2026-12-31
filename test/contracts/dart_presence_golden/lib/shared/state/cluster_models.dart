import '../proto/gen/rpc.gen.dart';
import '../proto/gen/wire.gen.dart';

/// Harness availability status reported by a compute computer via `dev.node.list`.
class HarnessCapEntry {
  const HarnessCapEntry({
    required this.enabled,
    this.version = '',
  });

  final bool enabled;
  final String version;
}

/// Device node descriptor mirrored from primary `dev.node.list(6401)`.
class ClusterNode {
  const ClusterNode({
    required this.deviceId,
    required this.displayName,
    required this.osLabel,
    required this.nodeTier,
    required this.formFactor,
    required this.online,
    required this.rttMs,
    this.isPrimary = false,
    this.headless = false,
    this.allowDesktopTakeover = true,
    this.addrLan = '',
    this.botCap = '',
    bool? canRunBot,
    this.vendorReady,
    this.harnessCaps = const <String, HarnessCapEntry>{},
  }) : _canRunBot = canRunBot;

  final String deviceId;
  final String displayName;
  final String osLabel;
  final int nodeTier;
  final DeviceFormFactor formFactor;
  final bool online;
  final int rttMs;
  final bool isPrimary;
  final bool headless;
  final bool allowDesktopTakeover;
  final String addrLan;
  final String botCap;
  final bool? _canRunBot;

  /// Single-authority static compute capability from `6401` `can_run_bot` (`BF-692`).
  /// Falls back on legacy cores omitting `can_run_bot` to `isComputer && botCap != 'managed_only'`.
  bool get canRunBot =>
      _canRunBot ?? (isComputer && botCap.trim().toLowerCase() != 'managed_only');

  /// Dynamic per-vendor readiness hint from `6401`/`6428` `vendor_ready` (`BF-692`).
  final bool? vendorReady;
  final Map<String, HarnessCapEntry> harnessCaps;

  /// Portable controllers (`nodeTier == 1` or phone/tablet) are NEVER Bot computers.
  bool get isPortableController =>
      nodeTier <= RoleTier.portableCtrl ||
      formFactor == DeviceFormFactor.phone ||
      formFactor == DeviceFormFactor.tablet;

  /// Eligible computer node (`nodeTier >= 10` and desktop form factor).
  bool get isComputer => !isPortableController && nodeTier >= 10;

  /// Category A: computer with target vendor harness enabled.
  bool hasHarnessEnabled(String vendorId) {
    return isComputer && (harnessCaps[vendorId]?.enabled ?? false);
  }

  /// Dynamic hint combining `vendor_ready` with `harnessCaps` (`BF-692`).
  bool isVendorReadyFor(String vendorId) {
    if (vendorReady != null) {
      return vendorReady!;
    }
    return hasHarnessEnabled(vendorId);
  }

  String harnessVersion(String vendorId) {
    return harnessCaps[vendorId]?.version ?? '';
  }
}

/// Managed computer authorization row (`bot_managed_device`).
class BotManagedBinding {
  const BotManagedBinding({
    required this.botId,
    required this.targetDeviceId,
    required this.enabled,
    this.scopeMask = 0x07,
  });

  final int botId;
  final String targetDeviceId;
  final bool enabled;
  final int scopeMask;
}

/// Audit log row for cross-device / CUA execution (read-only view).
class CrossDeviceAuditEntry {
  const CrossDeviceAuditEntry({
    required this.id,
    required this.botId,
    required this.targetDeviceId,
    required this.actionSummary,
    required this.createdAtLabel,
  });

  final int id;
  final int botId;
  final String targetDeviceId;
  final String actionSummary;
  final String createdAtLabel;
}

/// Action mode when switching a busy Bot's primary execution device.
enum ExecSwitchMode {
  reject('reject'),
  waitIdle('wait_idle'),
  stopNow('stop_now');

  const ExecSwitchMode(this.wireValue);
  final String wireValue;
}

/// Result of attempting an execution-device switch.
class ExecSwitchResult {
  const ExecSwitchResult({
    required this.ok,
    required this.errorCode,
    required this.message,
    this.newBindEpoch,
  });

  final bool ok;
  final int errorCode;
  final String message;
  final int? newBindEpoch;
}

/// Maps cluster error codes from `rpc.gen.dart` to clear user-facing copy.
String mapClusterErrorMessage(int errorCode, String vendorId) {
  switch (errorCode) {
    case BfErrors.bfClusterEHarnessNotEnabled:
      return '目标电脑未安装或未启用 $vendorId 本地引擎，无法切为主运行设备。';
    case BfErrors.bfClusterEDeviceOffline:
      return '目标电脑当前离线，请待其上线后重试。';
    case BfErrors.bfClusterEStaleEpoch:
      return '该 Bot 的运行电脑已被其他端或管理 Bot 修改，已为你刷新最新状态。';
    case BfErrors.bfClusterEBotBusy:
      return '该 Bot 正在执行轮次，请选择等待本轮结束或立即停止并切换。';
    case BfErrors.bfClusterENotManaged:
      return '目标电脑未在该 Bot 纳管可用设备清单内，跨机执行已被拦截。';
    default:
      return '手机与平板仅作控制端，不可作为 Bot 运行电脑。';
  }
}
