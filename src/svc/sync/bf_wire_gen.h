/* GENERATED FROM schema/wire_proto.json sha256:6c10a0c90142261c1f2878d9ae08173f50a90e89d97a9134090f21e7f80bd310 DO NOT EDIT */
/**
 ******************************************************************************
 * @file    bf_wire_gen.h
 * @brief   Auto-generated 4-channel wire protocol constants, frame limits,
 *          device_form_factor, role_tier, and cluster_role enumerations.
 ******************************************************************************
 */
#ifndef BF_WIRE_GEN_H
#define BF_WIRE_GEN_H

#include <dm/type.h>

#ifdef __cplusplus
extern "C"
{
#endif

#define BF_WIRE_SCHEMA_VERSION 1u
#define BF_WIRE_MIN_PROTO_VER 1u
#define BF_WIRE_CURRENT_PROTO_VER 3u

/* Frame size & rate limits */
#define BF_WIRE_HEAD_BYTES 16u
#define BF_WIRE_RPC_MAX_BYTES 1048576u
#define BF_WIRE_SYNC_MAX_BYTES 262144u
#define BF_WIRE_BLOB_CHUNK_MIN_BYTES 65536u
#define BF_WIRE_BLOB_CHUNK_MAX_BYTES 262144u
#define BF_WIRE_BLOB_FILE_MAX_BYTES 52428800u
#define BF_WIRE_METERED_RATE_BPS 524288u

/* 4 isolated wire channels */
#define BF_CHAN_ID_CTRL 1u
#define BF_CHAN_PORT_CTRL 41688u
#define BF_CHAN_ALPN_CTRL "bf-peer-ctrl/1"
#define BF_CHAN_MAX_FRAME_CTRL 65536u
#define BF_CHAN_ID_RPC 2u
#define BF_CHAN_PORT_RPC 41688u
#define BF_CHAN_ALPN_RPC "bf-peer-rpc/1"
#define BF_CHAN_MAX_FRAME_RPC 1048576u
#define BF_CHAN_ID_SYNC 3u
#define BF_CHAN_PORT_SYNC 41690u
#define BF_CHAN_ALPN_SYNC "bf-peer-sync/1"
#define BF_CHAN_MAX_FRAME_SYNC 262144u
#define BF_CHAN_ID_BLOB_MEDIA 4u
#define BF_CHAN_PORT_BLOB_MEDIA 41691u
#define BF_CHAN_ALPN_BLOB_MEDIA "bf-peer-blob/1"
#define BF_CHAN_MAX_FRAME_BLOB_MEDIA 262160u
#define BF_CHAN_MEDIA_PORT 41689u
#define BF_CHAN_MEDIA_ALPN "bf-media/1"

/* Device form factors */
typedef enum bf_device_form_factor
{
  BF_FORM_DESKTOP = 1u,
  BF_FORM_TABLET = 2u,
  BF_FORM_PHONE = 3u
} bf_device_form_factor_et;

/* Role tiers */
typedef enum bf_role_tier
{
  BF_ROLE_TIER_PORTABLE_CTRL = 1u,
  BF_ROLE_TIER_LAPTOP = 10u,
  BF_ROLE_TIER_WORKSTATION = 20u,
  BF_ROLE_TIER_ALWAYS_ON_SERVER = 30u
} bf_role_tier_et;

/* Cluster roles */
typedef enum bf_wire_cluster_role
{
  BF_WIRE_CROLE_STANDALONE = 0u,
  BF_WIRE_CROLE_PRIMARY = 1u,
  BF_WIRE_CROLE_FOLLOWER_SYNCED = 2u,
  BF_WIRE_CROLE_LEASE_SUSPECT = 3u,
  BF_WIRE_CROLE_PREVOTE = 4u,
  BF_WIRE_CROLE_CANDIDATE = 5u,
  BF_WIRE_CROLE_HANDOVER_FREEZING = 6u
} bf_wire_cluster_role_et;

/* M7 BLOB channel subtypes (0x10..0x15) */
typedef enum bf_blob_subtype
{
  BF_BLOB_SUB_ATTACH_REQ = 0x10u,
  BF_BLOB_SUB_ATTACH_CHUNK = 0x11u,
  BF_BLOB_SUB_UPLOAD_INIT = 0x12u,
  BF_BLOB_SUB_UPLOAD_CHUNK = 0x13u,
  BF_BLOB_SUB_UPLOAD_COMMIT = 0x14u,
  BF_BLOB_SUB_UPLOAD_ACK = 0x15u,
  BF_BLOB_SUB_STREAM_PUSH_CUA = 0x20u,
  BF_BLOB_SUB_AFAR_RELAY = 0x21u
} bf_blob_subtype_et;

/* Authoritative Bot Presence States (0..10) */
typedef enum bf_wire_presence_state
{
  BF_WIRE_PRES_IDLE = 0u,
  BF_WIRE_PRES_QUEUED = 1u,
  BF_WIRE_PRES_STARTING = 2u,
  BF_WIRE_PRES_STREAMING = 3u,
  BF_WIRE_PRES_CANCELLING = 4u,
  BF_WIRE_PRES_THINKING = 5u,
  BF_WIRE_PRES_TOOL_CALLING = 6u,
  BF_WIRE_PRES_WAITING_USER = 7u,
  BF_WIRE_PRES_PAUSED = 8u,
  BF_WIRE_PRES_ERROR = 9u,
  BF_WIRE_PRES_OFFLINE = 10u
} bf_wire_presence_state_et;

static inline bool_t bf_wire_presence_is_busy(dm_in uint32 u32State)
{
  switch (u32State)
  {
  case BF_WIRE_PRES_QUEUED:
  case BF_WIRE_PRES_STARTING:
  case BF_WIRE_PRES_STREAMING:
  case BF_WIRE_PRES_CANCELLING:
  case BF_WIRE_PRES_THINKING:
  case BF_WIRE_PRES_TOOL_CALLING:
  case BF_WIRE_PRES_WAITING_USER:
    return DM_TRUE;
  default:
    return DM_FALSE;
  }
}

static inline bool_t bf_wire_presence_is_steady(dm_in uint32 u32State)
{
  switch (u32State)
  {
  case BF_WIRE_PRES_IDLE:
  case BF_WIRE_PRES_WAITING_USER:
  case BF_WIRE_PRES_PAUSED:
  case BF_WIRE_PRES_ERROR:
  case BF_WIRE_PRES_OFFLINE:
    return DM_TRUE;
  default:
    return DM_FALSE;
  }
}

static inline const char *bf_wire_presence_state_name(dm_in uint32 u32State)
{
  switch (u32State)
  {
  case BF_WIRE_PRES_IDLE:
    return "IDLE";
  case BF_WIRE_PRES_QUEUED:
    return "QUEUED";
  case BF_WIRE_PRES_STARTING:
    return "STARTING";
  case BF_WIRE_PRES_STREAMING:
    return "STREAMING";
  case BF_WIRE_PRES_CANCELLING:
    return "CANCELLING";
  case BF_WIRE_PRES_THINKING:
    return "THINKING";
  case BF_WIRE_PRES_TOOL_CALLING:
    return "TOOL_CALLING";
  case BF_WIRE_PRES_WAITING_USER:
    return "WAITING_USER";
  case BF_WIRE_PRES_PAUSED:
    return "PAUSED";
  case BF_WIRE_PRES_ERROR:
    return "ERROR";
  case BF_WIRE_PRES_OFFLINE:
    return "OFFLINE";
  default:
    return "IDLE";
  }
}

#ifdef __cplusplus
}
#endif

#endif /* BF_WIRE_GEN_H */
