// GENERATED FROM schema/wire_proto.json sha256:6c10a0c90142261c1f2878d9ae08173f50a90e89d97a9134090f21e7f80bd310 DO NOT EDIT

const int wireSchemaVersion = 1;
const int wireMinProtoVer = 1;
const int wireCurrentProtoVer = 3;

abstract final class DmFrameFlags {
  static const int dmFrameFEncrypt = 0x01;
  static const int dmFrameFCompress = 0x02;
  static const int dmFrameFSensitive = 0x04;
}

abstract final class WireFrameLimits {
  static const int headBytes = 16;
  static const int rpcMaxBytes = 1048576;
  static const int syncMaxBytes = 262144;
  static const int blobChunkMinBytes = 65536;
  static const int blobChunkMaxBytes = 262144;
  static const int blobFileMaxBytes = 52428800;
  static const int meteredRateBps = 524288;
}

enum DeviceFormFactor {
  desktop('desktop'),
  tablet('tablet'),
  phone('phone');

  const DeviceFormFactor(this.wireValue);
  final String wireValue;
}

enum ClusterRole {
  standalone('STANDALONE'),
  primary('PRIMARY'),
  followerSynced('FOLLOWER_SYNCED'),
  leaseSuspect('LEASE_SUSPECT'),
  prevote('PREVOTE'),
  candidate('CANDIDATE'),
  handoverFreezing('HANDOVER_FREEZING');

  const ClusterRole(this.wireValue);
  final String wireValue;
}

abstract final class RoleTier {
  static const int portableCtrl = 1;
  static const int laptop = 10;
  static const int workstation = 20;
  static const int alwaysOnServer = 30;
}

abstract final class WireChannels {
  static const int ctrlId = 1;
  static const int ctrlPort = 41688;
  static const String ctrlAlpn = 'bf-peer-ctrl/1';
  static const int rpcId = 2;
  static const int rpcPort = 41688;
  static const String rpcAlpn = 'bf-peer-rpc/1';
  static const int syncId = 3;
  static const int syncPort = 41690;
  static const String syncAlpn = 'bf-peer-sync/1';
  static const int blobMediaId = 4;
  static const int blobMediaPort = 41691;
  static const String blobMediaAlpn = 'bf-peer-blob/1';
  static const int mediaPort = 41689;
  static const String mediaAlpn = 'bf-media/1';
}

abstract final class BlobSubtypes {
  static const int attachReq = 0x10;
  static const int attachChunk = 0x11;
  static const int uploadInit = 0x12;
  static const int uploadChunk = 0x13;
  static const int uploadCommit = 0x14;
  static const int uploadAck = 0x15;
  static const int streamPushCua = 0x20;
  static const int afarRelay = 0x21;
}

enum BfPresenceCode {
  idle(0, 'IDLE'),
  queued(1, 'QUEUED'),
  starting(2, 'STARTING'),
  streaming(3, 'STREAMING'),
  cancelling(4, 'CANCELLING'),
  thinking(5, 'THINKING'),
  toolCalling(6, 'TOOL_CALLING'),
  waitingUser(7, 'WAITING_USER'),
  paused(8, 'PAUSED'),
  error(9, 'ERROR'),
  offline(10, 'OFFLINE');

  const BfPresenceCode(this.code, this.wireName);
  final int code;
  final String wireName;
}

const Set<int> bfPresenceBusyCodes = <int>{1, 2, 3, 4, 5, 6, 7};
const Set<int> bfPresenceSteadyCodes = <int>{0, 7, 8, 9, 10};

bool bfIsPresenceBusyCode(int code) =>
    bfPresenceBusyCodes.contains(code);

bool bfIsPresenceBusyName(String? name) {
  if (name == null) return false;
  final String upper = name.trim().toUpperCase();
  for (final BfPresenceCode v in BfPresenceCode.values) {
    if (v.wireName == upper) return bfIsPresenceBusyCode(v.code);
  }
  return false;
}

BfPresenceCode bfPresenceFromCode(int code) {
  for (final BfPresenceCode v in BfPresenceCode.values) {
    if (v.code == code) return v;
  }
  return BfPresenceCode.idle;
}

BfPresenceCode bfPresenceFromName(String? name) {
  if (name == null) return BfPresenceCode.idle;
  final String upper = name.trim().toUpperCase();
  for (final BfPresenceCode v in BfPresenceCode.values) {
    if (v.wireName == upper) return v;
  }
  return BfPresenceCode.idle;
}

class PushTopic {
  const PushTopic({
    required this.id,
    required this.constName,
    required this.name,
    required this.stream,
  });

  final int id;
  final String constName;
  final String name;
  final bool stream;
}

const List<PushTopic> pushTopics = <PushTopic>[
  PushTopic(id: 1, constName: 'TOPIC_PROJ', name: 'proj', stream: false),
  PushTopic(id: 2, constName: 'TOPIC_BOT', name: 'bot', stream: false),
  PushTopic(id: 3, constName: 'TOPIC_CONV', name: 'conv', stream: false),
  PushTopic(id: 4, constName: 'TOPIC_MSG', name: 'msg', stream: false),
  PushTopic(
    id: 5,
    constName: 'TOPIC_TURN_STREAM',
    name: 'turn_stream',
    stream: true,
  ),
  PushTopic(
    id: 6,
    constName: 'TOPIC_TURN_METRIC',
    name: 'turn_metric',
    stream: false,
  ),
  PushTopic(id: 7, constName: 'TOPIC_TASK', name: 'task', stream: false),
  PushTopic(id: 8, constName: 'TOPIC_TODO', name: 'todo', stream: false),
  PushTopic(id: 9, constName: 'TOPIC_ACCT', name: 'acct', stream: false),
  PushTopic(
    id: 10,
    constName: 'TOPIC_TERM_STREAM',
    name: 'term_stream',
    stream: true,
  ),
  PushTopic(
    id: 11,
    constName: 'TOPIC_TOOL_STATE',
    name: 'tool_state',
    stream: false,
  ),
  PushTopic(id: 12, constName: 'TOPIC_PROC', name: 'proc', stream: false),
  PushTopic(id: 13, constName: 'TOPIC_DEV', name: 'dev', stream: false),
  PushTopic(id: 14, constName: 'TOPIC_PROXY', name: 'proxy', stream: false),
];
