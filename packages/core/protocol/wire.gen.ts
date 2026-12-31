// GENERATED FROM schema/wire_proto.json sha256:6c10a0c90142261c1f2878d9ae08173f50a90e89d97a9134090f21e7f80bd310 DO NOT EDIT

export const WIRE_SCHEMA_VERSION = 1 as const;
export const WIRE_MIN_PROTO_VER = 1 as const;
export const WIRE_CURRENT_PROTO_VER = 3 as const;

export type DeviceFormFactor = "desktop" | "tablet" | "phone";
export type ClusterRole = "STANDALONE" | "PRIMARY" | "FOLLOWER_SYNCED" | "LEASE_SUSPECT" | "PREVOTE" | "CANDIDATE" | "HANDOVER_FREEZING";

export const FRAME_FLAGS = {
  "DM_FRAME_F_ENCRYPT": 1,
  "DM_FRAME_F_COMPRESS": 2,
  "DM_FRAME_F_SENSITIVE": 4
} as const;

export const FRAME_LIMITS = {
  "head_bytes": 16,
  "rpc_max_bytes": 1048576,
  "sync_max_bytes": 262144,
  "blob_chunk_min_bytes": 65536,
  "blob_chunk_max_bytes": 262144,
  "blob_file_max_bytes": 52428800,
  "metered_rate_bps": 524288
} as const;

export const ROLE_TIER = {
  "PORTABLE_CTRL": 1,
  "LAPTOP": 10,
  "WORKSTATION": 20,
  "ALWAYS_ON_SERVER": 30
} as const;
export type RoleTier = (typeof ROLE_TIER)[keyof typeof ROLE_TIER];

export const BLOB_SUBTYPES = {
  "ATTACH_REQ": 16,
  "ATTACH_CHUNK": 17,
  "UPLOAD_INIT": 18,
  "UPLOAD_CHUNK": 19,
  "UPLOAD_COMMIT": 20,
  "UPLOAD_ACK": 21,
  "STREAM_PUSH_CUA": 32,
  "AFAR_RELAY": 33
} as const;

export const BOT_PRESENCE_STATE = {
  "IDLE": 0,
  "QUEUED": 1,
  "STARTING": 2,
  "STREAMING": 3,
  "CANCELLING": 4,
  "THINKING": 5,
  "TOOL_CALLING": 6,
  "WAITING_USER": 7,
  "PAUSED": 8,
  "ERROR": 9,
  "OFFLINE": 10
} as const;
export type BotPresenceStateName = keyof typeof BOT_PRESENCE_STATE;
export type BotPresenceStateCode = (typeof BOT_PRESENCE_STATE)[BotPresenceStateName];

export const BOT_PRESENCE_BUSY_CODES: ReadonlySet<number> = new Set([1, 2, 3, 4, 5, 6, 7]);
export const BOT_PRESENCE_STEADY_CODES: ReadonlySet<number> = new Set([0, 7, 8, 9, 10]);
export const BOT_PRESENCE_BUSY_NAMES: ReadonlySet<string> = new Set(["QUEUED", "STARTING", "STREAMING", "CANCELLING", "THINKING", "TOOL_CALLING", "WAITING_USER"]);

export function isBotPresenceBusy(state: number | string | null | undefined): boolean {
  if (typeof state === 'number') {
    return BOT_PRESENCE_BUSY_CODES.has(state);
  }
  if (typeof state === 'string') {
    return BOT_PRESENCE_BUSY_NAMES.has(state.trim().toUpperCase());
  }
  return false;
}

export const WIRE_CHANNELS = [
  {
    "id": 1,
    "const_name": "CTRL",
    "wire_name": "ctrl",
    "alpn": "bf-peer-ctrl/1",
    "peer_port": 41688,
    "priority": 0,
    "max_frame_bytes": 65536,
    "isolated": true,
    "desc": "跨网/直连控制通道（默认 41688）：心跳、选主投票、手动切主交接、集群拓扑广播"
  },
  {
    "id": 2,
    "const_name": "RPC",
    "wire_name": "dm_rpc",
    "alpn": "bf-peer-rpc/1",
    "peer_port": 41688,
    "priority": 1,
    "max_frame_bytes": 1048576,
    "isolated": true,
    "desc": "跨网/直连 RPC 通道（默认 41688）：聊天发消息、撤回、审批答复、跨机工具调用与流式文本推送"
  },
  {
    "id": 3,
    "const_name": "SYNC",
    "wire_name": "sync_stream",
    "alpn": "bf-peer-sync/1",
    "peer_port": 41690,
    "priority": 2,
    "max_frame_bytes": 262144,
    "isolated": true,
    "desc": "跨网/直连同步通道（默认 41690）：M3 增量实体同步帧、删除墓碑帧、60 秒 SHA-256 摘要对账帧"
  },
  {
    "id": 4,
    "const_name": "BLOB_MEDIA",
    "wire_name": "blob_media_stream",
    "alpn": "bf-peer-blob/1",
    "peer_port": 41691,
    "media_alpn": "bf-media/1",
    "media_port": 41689,
    "priority": 3,
    "max_frame_bytes": 262160,
    "isolated": true,
    "desc": "跨网/直连附件与媒体通道（默认 41691/41689）：M7 附件分块传输(0x10..0x15)与远程桌面/浏览器实时视频流，物理隔离不堵 1~3 通道"
  }
] as const;

export const PUSH_TOPICS = [
  {
    "id": 1,
    "const_name": "TOPIC_PROJ",
    "name": "proj",
    "stream": false
  },
  {
    "id": 2,
    "const_name": "TOPIC_BOT",
    "name": "bot",
    "stream": false
  },
  {
    "id": 3,
    "const_name": "TOPIC_CONV",
    "name": "conv",
    "stream": false
  },
  {
    "id": 4,
    "const_name": "TOPIC_MSG",
    "name": "msg",
    "stream": false
  },
  {
    "id": 5,
    "const_name": "TOPIC_TURN_STREAM",
    "name": "turn_stream",
    "stream": true
  },
  {
    "id": 6,
    "const_name": "TOPIC_TURN_METRIC",
    "name": "turn_metric",
    "stream": false
  },
  {
    "id": 7,
    "const_name": "TOPIC_TASK",
    "name": "task",
    "stream": false
  },
  {
    "id": 8,
    "const_name": "TOPIC_TODO",
    "name": "todo",
    "stream": false
  },
  {
    "id": 9,
    "const_name": "TOPIC_ACCT",
    "name": "acct",
    "stream": false
  },
  {
    "id": 10,
    "const_name": "TOPIC_TERM_STREAM",
    "name": "term_stream",
    "stream": true
  },
  {
    "id": 11,
    "const_name": "TOPIC_TOOL_STATE",
    "name": "tool_state",
    "stream": false
  },
  {
    "id": 12,
    "const_name": "TOPIC_PROC",
    "name": "proc",
    "stream": false
  },
  {
    "id": 13,
    "const_name": "TOPIC_DEV",
    "name": "dev",
    "stream": false
  },
  {
    "id": 14,
    "const_name": "TOPIC_PROXY",
    "name": "proxy",
    "stream": false
  }
] as const;
