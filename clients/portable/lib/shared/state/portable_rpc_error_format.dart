import '../proto/gen/rpc.gen.dart';

/// Extracted RPC error fields supporting both flattened C11 `unpackC11Response`
/// keys (`error_code` / `error_name` / `error_message` / string `error`) and
/// nested `error: {code, name, message}` unit-test payloads (`BF-661` P2-1).
({int code, String errorName, String message}) extractPortableRpcError(
  Object? source,
) {
  if (source is Map<Object?, Object?>) {
    final Object? rawNested = source['error'];
    final Map<Object?, Object?>? nested =
        rawNested is Map<Object?, Object?> ? rawNested : null;
    final Object? rawCode =
        source['error_code'] ?? source['code'] ?? nested?['code'];
    final int code = rawCode is num
        ? rawCode.toInt()
        : (int.tryParse((rawCode ?? '').toString().trim()) ?? 0);
    final String errorName = (source['error_name'] ??
            nested?['name'] ??
            source['name'] ??
            '')
        .toString()
        .trim();
    final String message = (source['error_message'] ??
            nested?['message'] ??
            source['message'] ??
            (rawNested is String ? rawNested : ''))
        .toString()
        .trim();
    return (code: code, errorName: errorName, message: message);
  }
  final String text = source == null ? '' : source.toString().trim();
  return (code: 0, errorName: '', message: text);
}

final RegExp _kForwardToPrimaryRe =
    RegExp(r'forward\b.*to primary failed', caseSensitive: false);
final RegExp _kPrintableAsciiRe = RegExp(r'^[\x20-\x7E]+$');
final RegExp _kAsciiWordRe = RegExp(r'[A-Za-z]{2,}');
final RegExp _kCjkRe = RegExp(r'[\u4e00-\u9fff]');

/// Top-priority cross-device English phrase matcher (`BF-662` §3 Step 1):
/// evaluated BEFORE generic `errorName`/`code` tables so `-209007` or `DM_FAILD`
/// never obscures specific cross-device root causes.
String? matchCrossDeviceErrorPhrase(String rawMessage) {
  final String low = rawMessage.trim().toLowerCase();
  if (low.isEmpty) {
    return null;
  }
  if (low.contains('primary unreachable') ||
      low.contains('primary offline') ||
      low.contains('primary device offline') ||
      low.contains('primary forward failed') ||
      _kForwardToPrimaryRe.hasMatch(low)) {
    return '无法连通集群主设备（当前连接在从机）';
  }
  if (low.contains('remote exec device unreachable') ||
      low.contains('remote exec device offline')) {
    return '目标执行电脑当前不可达或已离线，请检查该电脑网络连接';
  }
  if (low.contains('remote device unreachable') ||
      low.contains('remote peer rpc failed')) {
    return '远端设备当前不可达，请稍后重试';
  }
  if (low.contains('remote turn steer unsupported')) {
    return '跨设备执行暂不支持轮中直接插队，请等待本轮结束';
  }
  if (low.contains('chat uid not found') ||
      low.contains('conv_uid not found') ||
      low.contains('bot_uid not found') ||
      low.contains('reply_to_msg_uid')) {
    return '跨机同步尚未就绪，正在刷新会话数据，请稍后重发';
  }
  if (low.contains('failed to fetch') ||
      low.contains('network error') ||
      low.contains('load failed') ||
      low.contains('socketexception') ||
      low.contains('connection refused') ||
      low.contains('connection closed') ||
      low.contains('timed out')) {
    return '与主设备通信中断，正在尝试恢复连接';
  }
  return null;
}

/// Returns true when [source] indicates follower-to-primary reachability failure.
bool isPortablePrimaryUnreachableError(
  Object? source, {
  bool isFollower = false,
}) {
  final ({int code, String errorName, String message}) parsed =
      extractPortableRpcError(source);
  final String low = parsed.message.toLowerCase();
  if (low.contains('primary unreachable') ||
      low.contains('primary offline') ||
      low.contains('primary device offline') ||
      low.contains('primary forward failed') ||
      _kForwardToPrimaryRe.hasMatch(low)) {
    return true;
  }
  if (isFollower &&
      (parsed.code == BfErrors.bfClusterEDeviceOffline ||
          parsed.errorName == 'BF_CLUSTER_E_DEVICE_OFFLINE')) {
    return true;
  }
  return false;
}

const Map<String, String> _kNamedErrorMessages = <String, String>{
  'DM_FAILD': '服务处理失败，请稍后重试',
  'DM_INVALID': '请求参数无效，请检查后重试',
  'DM_NOT_FOUND': '目标记录不存在或已更新',
  'DM_BUSY': '系统当前繁忙，请稍后重试',
  'DM_IO': '与主设备通信中断，正在尝试恢复连接',
  'DM_TIMEOUT': '请求超时，请检查主设备网络后重试',
  'DM_PERM': '当前设备权限不足，无法执行该操作',
  'DM_UNSUPPORTED': '当前设备暂不支持此操作',
  'RPC_NETWORK_ERROR': '与主设备通信中断，正在尝试恢复连接',
  'BF_CLUSTER_E_STALE_EPOCH': '集群状态已变更，已自动刷新最新设备列表',
  'BF_CLUSTER_E_DEVICE_OFFLINE': '目标设备当前离线，请检查网络连接后重试',
  'BF_CLUSTER_E_CAP_UNSUPPORTED': '该设备不支持作为集群主设备',
  'BF_CLUSTER_E_BOT_BUSY': '当前有正在执行的任务轮次尚未排空，请稍后重试',
  'BF_CLUSTER_E_NOT_MANAGED': '目标电脑未在可用执行设备清单内，跨机执行已被拦截',
};

const Map<int, String> _kNumericErrorMessages = <int, String>{
  -100000: '服务处理失败，请稍后重试', // DM_FAILD
  -100001: '请求参数无效，请检查后重试', // DM_INVALID
  -100003: '目标记录不存在或已更新', // DM_NOT_FOUND
  -100005: '系统当前繁忙，请稍后重试', // DM_BUSY
  -100006: '与主设备通信中断，正在尝试恢复连接', // DM_IO
  -100007: '请求超时，请检查主设备网络后重试', // DM_TIMEOUT
  -100008: '当前设备权限不足，无法执行该操作', // DM_PERM
  -100017: '当前设备暂不支持此操作', // DM_UNSUPPORTED
  -1000: '与主设备通信中断，正在尝试恢复连接',
  -1001: '请求超时，请检查主设备网络后重试',
  -1: '服务处理失败，请稍后重试',
  -2: '请求参数无效，请检查后重试',
  -5: '目标记录不存在或已更新',
  -7: '请求超时，请检查主设备网络后重试',
  -8: '当前设备权限不足，无法执行该操作',
  -17: '当前设备暂不支持此操作',
  BfErrors.bfClusterEStaleEpoch: '集群状态已变更，已自动刷新最新设备列表',
  BfErrors.bfClusterEDeviceOffline: '目标设备当前离线，请检查网络连接后重试',
  BfErrors.bfClusterECapUnsupported: '该设备不支持作为集群主设备',
  BfErrors.bfClusterEBotBusy: '当前有正在执行的任务轮次尚未排空，请稍后重试',
  BfErrors.bfClusterENotManaged: '目标电脑未在可用执行设备清单内，跨机执行已被拦截',
};

/// Formats any C11 RPC error map or thrown exception into pure Chinese UI copy
/// (`BF-662`: cross-device phrase top priority -> DM/cluster tables -> wide ASCII guard).
String formatPortableRpcError(
  Object? source, {
  String fallback = '操作失败，请稍后重试',
}) {
  final ({int code, String errorName, String message}) parsed =
      extractPortableRpcError(source);

  final String? phrase = matchCrossDeviceErrorPhrase(parsed.message);
  if (phrase != null) {
    return phrase;
  }
  if (parsed.errorName.isNotEmpty) {
    final String? byName = _kNamedErrorMessages[parsed.errorName];
    if (byName != null) {
      return byName;
    }
  }
  if (parsed.code != 0) {
    final String? byCode = _kNumericErrorMessages[parsed.code];
    if (byCode != null) {
      return byCode;
    }
  }
  final String msg = parsed.message;
  if (msg.isNotEmpty) {
    final bool isPureAscii = _kPrintableAsciiRe.hasMatch(msg) &&
        _kAsciiWordRe.hasMatch(msg) &&
        !_kCjkRe.hasMatch(msg);
    if (!isPureAscii && _kCjkRe.hasMatch(msg)) {
      return msg;
    }
  }
  return fallback;
}

/// Formats a chat send failure with a SINGLE `（草稿已保留）` suffix (0 duplicates, 0 raw English).
String formatPortableRpcSendError(
  Object? source, {
  String fallback = '发送失败，请稍后重试',
}) {
  final String base = formatPortableRpcError(source, fallback: fallback);
  if (base.contains('草稿已保留')) {
    return base;
  }
  return '$base（草稿已保留）';
}

/// Pure Chinese error mapper for `6407 dev.primary.handover` / `6406 dev.primary.promote`
/// (`BF-661` §1.4: zero raw `-209xxx` / `-100xxx` codes exposed to users).
String mapPrimarySwitchErrorMessage(
  int code,
  String errorName, {
  String rawMessage = '',
}) {
  if (code == BfErrors.bfClusterECapUnsupported ||
      errorName == 'BF_CLUSTER_E_CAP_UNSUPPORTED') {
    return '该设备不支持作为集群主设备';
  }
  if (code == BfErrors.bfClusterEBotBusy ||
      errorName == 'BF_CLUSTER_E_BOT_BUSY') {
    return '当前有正在执行的任务轮次尚未排空，请稍后重试';
  }
  if (code == BfErrors.bfClusterEStaleEpoch ||
      errorName == 'BF_CLUSTER_E_STALE_EPOCH') {
    return '集群状态已变更，已自动刷新最新设备列表';
  }
  if (code == BfErrors.bfClusterEDeviceOffline ||
      errorName == 'BF_CLUSTER_E_DEVICE_OFFLINE') {
    if (rawMessage.toLowerCase().contains('target_peer_offline')) {
      return '目标电脑已离线，无法设为主设备';
    }
    return '目标电脑或主设备当前离线，请刷新后重试';
  }
  return formatPortableRpcError(
    <String, Object?>{
      'error_code': code,
      'error_name': errorName,
      'error_message': rawMessage,
    },
    fallback: '切换主设备失败，请稍后重试',
  );
}
