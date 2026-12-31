/**
 ******************************************************************************
 * @file    bf_svc_remote.h
 * @brief   BF-652 Afar_C 远程桌面控制面 L2 服务公开契约（纯 C11、零 OS 宏、
 *          零 biz/ 反向依赖、纯异步 IPC 与 <100ms CUA 抢占联锁）。
 ******************************************************************************
 */
#ifndef BF_SVC_REMOTE_H
#define BF_SVC_REMOTE_H

#include <dm/errno.h>
#include <dm/type.h>

#ifdef __cplusplus
extern "C"
{
#endif

#define BF_REMOTE_SID_BYTES 8u
#define BF_REMOTE_SID_HEX_CAP 17u
#define BF_REMOTE_MASTER_KEY_BYTES 32u
#define BF_REMOTE_MASTER_B64_CAP 48u
#define BF_REMOTE_DISPLAY_MAX 8u
#define BF_REMOTE_HOST_ADDR_MAX 8u
#define BF_REMOTE_TICKET_TTL_MS 60000LL
#define BF_REMOTE_IDLE_REAP_MS 180000LL
#define BF_REMOTE_SIDECAR_KEEPALIVE_MS 30000LL
#define BF_REMOTE_IPC_TMO_MS 5000u
#define BF_REMOTE_FORCE_KILL_MS 50u
#define BF_REMOTE_REPLAY_RING_CAP 64u
#define BF_REMOTE_STDERR_RING_CAP 16u
#define BF_REMOTE_STDERR_LINE_CAP 256u
#define BF_REMOTE_TOPIC_TOOL_STATE 11u
#define BF_REMOTE_SIDECAR_DEFAULT_VER "0.6.4"
#define BF_REMOTE_RELAY_BW_LIMIT_KBPS 4000u
#define BF_REMOTE_RELAY_HDR_BYTES 4u
#define BF_REMOTE_RELAY_CH_VIDEO 1u
#define BF_REMOTE_RELAY_CH_INPUT 2u
#define BF_REMOTE_RELAY_CH_AUDIO 3u
#define BF_REMOTE_RELAY_FLAG_KEYFRAME (1u << 0u)
#define BF_REMOTE_RELAY_FLAG_CONFIG (1u << 1u)

typedef enum bf_remote_state
{
  BF_REMOTE_ST_IDLE = 0,
  BF_REMOTE_ST_STARTING = 1,
  BF_REMOTE_ST_WAIT_HANDSHAKE = 2,
  BF_REMOTE_ST_STREAMING = 3,
  BF_REMOTE_ST_CLOSING = 4
} bf_remote_state_et;

typedef enum bf_remote_input_mode
{
  BF_REMOTE_IN_SHARED_YIELD = 0,
  BF_REMOTE_IN_HUMAN_EXCLUSIVE = 1,
  BF_REMOTE_IN_VIEW_ONLY = 2
} bf_remote_input_mode_et;

typedef enum bf_remote_view_profile
{
  BF_REMOTE_PROFILE_FULL = 0,
  BF_REMOTE_PROFILE_MINI = 1
} bf_remote_view_profile_et;

typedef enum bf_remote_transport_mode
{
  BF_REMOTE_TR_DIRECT_UDP = 0,
  BF_REMOTE_TR_HYBRID = 1
} bf_remote_transport_mode_et;

typedef struct bf_remote_relay_meta
{
  bool_t bAvailable;
  char acKind[24];
  char acPeerID[64];
  uint32 u32MaxKbps;
} bf_remote_relay_meta_st;

typedef struct bf_remote_relay_stats
{
  bool_t bActive;
  uint64 u64RxFrames;
  uint64 u64TxFrames;
  uint64 u64RxBytes;
  uint64 u64TxBytes;
  uint64 u64DroppedNonIdr;
  uint64 u64DroppedMalformed;
  uint32 u32BwLimitKbps;
} bf_remote_relay_stats_st;

typedef struct bf_remote_caps
{
  bool_t bHasCaps;
  bool_t bAxTrusted;
  bool_t bScreenCapture;
  bool_t bScreenLocked;
  bool_t bNativeTouch;
  bool_t bVirtualDisplay;
  bool_t bAudioUpAvail;
  bool_t bElevated;
  char acHostOs[24];
  char acPermHint[48];
} bf_remote_caps_st;

typedef struct bf_remote_input_diag
{
  uint64 u64UdpRx;
  uint64 u64DispatchEv;
  uint64 u64InjectFail;
  uint64 u64MouseEv;
  uint64 u64KeyEv;
  uint64 u64TouchEv;
} bf_remote_input_diag_st;

typedef struct bf_remote_display
{
  uint32 u32DisplayID;
  char acName[96];
  uint16 u16Width;
  uint16 u16Height;
  double dScale;
  bool_t bIsPrimary;
  bool_t bIsVirtual;
  int32 i32OriginX;
  int32 i32OriginY;
  uint16 u16Dpi;
  uint16 u16RefreshHz;
  uint16 u16Rotation;
} bf_remote_display_st;

typedef struct bf_remote_open_req
{
  uint32 u32CallerRole;
  char acViewerDevID[64];
  char acViewerName[96];
  char acViewerForm[24];
  uint32 u32DisplayID;
  uint16 u16MaxWidth;
  uint16 u16MaxHeight;
  uint16 u16Fps;
  bool_t bChroma444;
  bool_t bNoCursor;
  bool_t bAudioDown;
  bool_t bAudioUp;
  bf_remote_input_mode_et eInputMode;
  bool_t bForceTakeover;
  bf_remote_view_profile_et eViewProfile;
  bool_t bClipboardSync;
  bool_t bVirtualDisplay;
  uint32 u32ScreenW;
  uint32 u32ScreenH;
  double dScale;
  char acScale[16];
} bf_remote_open_req_st;

typedef struct bf_remote_open_res
{
  char acSessionHex[BF_REMOTE_SID_HEX_CAP];
  char acHostDevID[64];
  char acHostOs[24];
  char acMasterKeyB64[BF_REMOTE_MASTER_B64_CAP];
  int64 i64TicketExpiresAtMs;
  uint32 u32HostAddrCount;
  char aacHostAddrs[BF_REMOTE_HOST_ADDR_MAX][64];
  uint16 u16VideoPort;
  uint16 u16InputPort;
  uint16 u16AudioPort;
  bool_t bAudioDown;
  bool_t bAudioUpAvail;
  char acAudioErr[64];
  uint32 u32DisplayID;
  uint16 u16Width;
  uint16 u16Height;
  uint16 u16Fps;
  bool_t bChroma444;
  bool_t bNoCursor;
  bf_remote_input_mode_et eInputMode;
  bf_remote_view_profile_et eViewProfile;
  bool_t bClipboardSync;
  bf_remote_transport_mode_et eTransportMode;
  bf_remote_relay_meta_st stRelay;
  uint32 u32DisplayCount;
  bf_remote_display_st astDisplays[BF_REMOTE_DISPLAY_MAX];
  char acCuaBorderState[24];
  bf_remote_caps_st stCaps;
} bf_remote_open_res_st;

typedef struct bf_remote_display_req
{
  char acSessionHex[BF_REMOTE_SID_HEX_CAP];
  uint32 u32DisplayID;
  uint16 u16MaxWidth;
  uint16 u16MaxHeight;
  uint16 u16Fps;
  bool_t bChroma444;
  bool_t bNoCursor;
  bool_t bHasNoCursor;
  bool_t bForceIdr;
  bf_remote_view_profile_et eViewProfile;
  bool_t bHasViewProfile;
} bf_remote_display_req_st;

typedef struct bf_remote_input_policy_req
{
  char acSessionHex[BF_REMOTE_SID_HEX_CAP];
  bf_remote_input_mode_et eInputMode;
  bool_t bAudioDown;
  bool_t bAudioUp;
  bool_t bReleaseModifiers;
  bool_t bClipboardSync;
  bool_t bHasClipboardSync;
} bf_remote_input_policy_req_st;

typedef struct bf_remote_session_view
{
  bool_t bActive;
  bf_remote_state_et eState;
  char acSessionHex[BF_REMOTE_SID_HEX_CAP];
  char acViewerDevID[64];
  char acViewerName[96];
  char acViewerForm[24];
  bf_remote_input_mode_et eInputMode;
  bf_remote_view_profile_et eViewProfile;
  bool_t bClipboardSync;
  bf_remote_transport_mode_et eTransportMode;
  bf_remote_relay_meta_st stRelay;
  uint32 u32DisplayID;
  uint16 u16Width;
  uint16 u16Height;
  uint16 u16Fps;
  bool_t bChroma444;
  bool_t bNoCursor;
  uint16 u16VideoPort;
  uint16 u16InputPort;
  uint16 u16AudioPort;
  bool_t bAudioDown;
  bool_t bAudioUp;
  int64 i64StartedAtMs;
  int64 i64LastInputAtMs;
  uint32 u32RttMs;
  uint32 u32LossPermille;
  uint32 u32DisplayRevision;
  bf_remote_input_diag_st stInputDiag;
} bf_remote_session_view_st;

typedef struct bf_remote_status
{
  char acHostDevID[64];
  char acHostOs[24];
  bool_t bAllowDesktopTakeover;
  bool_t bSidecarAvailable;
  char acSidecarVersion[32];
  char acSidecarState[24];
  bf_remote_session_view_st stSession;
  uint32 u32DisplayCount;
  bf_remote_display_st astDisplays[BF_REMOTE_DISPLAY_MAX];
  bool_t bCuaLeaseHeld;
  bool_t bCuaTakeoverPaused;
  char acCuaBorderState[24];
  uint32 u32CuaPreemptCount;
  bf_remote_caps_st stCaps;
} bf_remote_status_st;

typedef void (*bf_remote_sidecar_ev_cb)(dm_in const char *pcEvJson, dm_in size_t uLen,
                                        dm_io void *pvUser);

typedef struct bf_remote_biz_hooks
{
  bool_t (*pfIsTakeoverAllowed)(void);
  void (*pfOnCuaHumanInput)(dm_in int64 i64NowMs, dm_in const char *pcReason);
  void (*pfSetCuaTakeoverPaused)(dm_in bool_t bPaused);
  void (*pfGetCuaStatus)(dm_out bool_t *pbLeaseHeld, dm_out bool_t *pbTakeoverPaused,
                         dm_out char *pcBorderState, dm_in size_t uBorderCap,
                         dm_out uint32 *pu32PreemptCount);
  void (*pfGetHostMeta)(dm_out char *pcDevID, dm_in size_t uDevCap, dm_out char *pcHostOs,
                        dm_in size_t uOsCap, dm_out char aacAddrs[BF_REMOTE_HOST_ADDR_MAX][64],
                        dm_out uint32 *pu32AddrCount);
  int (*pfSendRelayFrame)(dm_in const char *pcPeerID, dm_in const uint8 *pu8Payload,
                          dm_in uint32 u32Len);
  bool_t (*pfHasSyncPeer)(dm_in const char *pcPeerIDOpt);
} bf_remote_biz_hooks_st;

typedef struct bf_remote_sidecar_ops
{
  int (*pfStart)(dm_in bf_remote_sidecar_ev_cb pfEv, dm_io void *pvUser);
  int (*pfSendCmd)(dm_in const char *pcLineJson, dm_in size_t uLen);
  void (*pfStop)(dm_in bool_t bForceKill);
  bool_t (*pfIsRunning)(void);
  bool_t (*pfResolveBin)(dm_out char *pcPathOut, dm_in size_t uCap, dm_out char *pcVerOut,
                         dm_in size_t uVerCap);
  int64 (*pfNowMs)(void);
} bf_remote_sidecar_ops_st;

typedef void (*bf_remote_open_cb)(dm_in int iRc, dm_in const bf_remote_open_res_st *pstRes,
                                  dm_io void *pvUser);
typedef void (*bf_remote_close_cb)(dm_in int iRc, dm_in const char *pcResolvedSid,
                                   dm_in int64 i64DurationMs, dm_io void *pvUser);
typedef void (*bf_remote_view_cb)(dm_in int iRc, dm_in const bf_remote_session_view_st *pstView,
                                  dm_io void *pvUser);
typedef void (*bf_remote_status_cb)(dm_in int iRc, dm_in const bf_remote_status_st *pstStatus,
                                    dm_io void *pvUser);

int bf_svc_remote_init(void);
void bf_svc_remote_shutdown(void);
void bf_svc_remote_set_hooks(dm_in const bf_remote_biz_hooks_st *pstHooks);
void bf_svc_remote_set_ops(dm_in const bf_remote_sidecar_ops_st *pstOps);
int bf_svc_remote_open_async(dm_in const bf_remote_open_req_st *pstReq,
                             dm_in bf_remote_open_cb pfDone, dm_io void *pvUser);
int bf_svc_remote_close_async(dm_in uint32 u32CallerRole, dm_in const char *pcSessionHexOpt,
                              dm_in const char *pcViewerDevOpt, dm_in const char *pcReason,
                              dm_in bf_remote_close_cb pfDone, dm_io void *pvUser);
int bf_svc_remote_display_set_async(dm_in const bf_remote_display_req_st *pstReq,
                                    dm_in bf_remote_view_cb pfDone, dm_io void *pvUser);
int bf_svc_remote_input_policy_set_async(dm_in const bf_remote_input_policy_req_st *pstReq,
                                         dm_in bf_remote_view_cb pfDone, dm_io void *pvUser);
int bf_svc_remote_status_get_async(dm_in bool_t bIncludeDisplays, dm_in bf_remote_status_cb pfDone,
                                   dm_io void *pvUser);
int bf_svc_remote_request_permissions_async(dm_in const char *pcPerm,
                                            dm_in bf_remote_status_cb pfDone, dm_io void *pvUser);
bool_t bf_svc_remote_last_stderr(dm_out char *pcOut, dm_in size_t uCap);
int bf_svc_remote_disconnect_all(dm_in const char *pcReason);
void bf_svc_remote_on_tick(dm_in int64 i64NowMs);
const char *bf_svc_remote_input_mode_str(dm_in bf_remote_input_mode_et eMode);
bool_t bf_svc_remote_input_mode_parse(dm_in const char *pcMode,
                                      dm_out bf_remote_input_mode_et *peOut);
const char *bf_svc_remote_state_str(dm_in bf_remote_state_et eState);
void bf_svc_remote_get_cua_status(dm_out bool_t *pbLeaseHeld, dm_out bool_t *pbTakeoverPaused,
                                  dm_out char *pcBorderState, dm_in size_t uBorderCap,
                                  dm_out uint32 *pu32PreemptCount);
bool_t bf_svc_remote_sid_is_replayed(dm_in const char *pcSidHex);
const char *bf_svc_remote_view_profile_str(dm_in bf_remote_view_profile_et eProfile);
bool_t bf_svc_remote_view_profile_parse(dm_in const char *pcProfile,
                                        dm_out bf_remote_view_profile_et *peOut);
const char *bf_svc_remote_transport_mode_str(dm_in bf_remote_transport_mode_et eMode);
bool_t bf_svc_remote_sidecar_resolve_for_exe(dm_in const char *pcExePath,
                                             dm_in const char *pcPlatformTag,
                                             dm_out char *pcPathOut, dm_in size_t uCap);
void bf_svc_remote_set_pending_view_profile(dm_in bool_t bHas,
                                            dm_in bf_remote_view_profile_et eProfile);
bool_t bf_svc_remote_take_pending_view_profile(dm_out bf_remote_view_profile_et *peOut);

/* BF-823 GAP-03: Channel-4 (0x21u) E2E-encrypted AFV6 datagram relay bridge */
int bf_svc_remote_relay_start(dm_in const char *pcPeerID, dm_in uint16 u16VideoPort,
                              dm_in uint16 u16InputPort, dm_in uint16 u16AudioPort,
                              dm_in uint32 u32BwLimitKbps);
void bf_svc_remote_relay_stop(void);
int bf_svc_remote_relay_on_chan4_frame(dm_in const char *pcSrcPeerID, dm_in const uint8 *pu8Data,
                                       dm_in uint32 u32Len);
int bf_svc_remote_relay_send_datagram(dm_in uint8 u8Ch, dm_in uint8 u8Flags,
                                      dm_in const uint8 *pu8Datagram, dm_in uint16 u16Len,
                                      dm_in int64 i64NowMs);
void bf_svc_remote_relay_get_stats(dm_out bf_remote_relay_stats_st *pstOut);
bool_t bf_svc_remote_relay_is_active(void);

#ifdef __cplusplus
}
#endif

#endif /* BF_SVC_REMOTE_H */
