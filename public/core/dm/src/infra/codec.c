/**
 ******************************************************************************
 * @file    codec.c
 * @brief   dm 零依赖 RFC 4648 Base64（标准/URL-Safe）与通用 Hex 编解码实现。
 ******************************************************************************
 */

#include <dm/codec.h>
#include <dm.h>
#include <dm/mem.h>

#include <stdint.h>
#include <string.h>

#define DM__B64_ENCODE_FLAG_MASK (DM_BASE64_FLAG_URLSAFE | DM_BASE64_FLAG_NO_PAD)
#define DM__B64_DECODE_FLAG_MASK                                                                   \
  (DM_BASE64_FLAG_URLSAFE | DM_BASE64_FLAG_NO_PAD | DM_BASE64_FLAG_SKIP_WS)

static const char g_acB64Std[65] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static const char g_acB64Url[65] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
static const char g_acHexLower[17] = "0123456789abcdef";
static const char g_acHexUpper[17] = "0123456789ABCDEF";

typedef struct dm__b64_dec_state
{
  uint8 *pu8Out;
  size_t uCap;
  size_t uWritten;
  size_t uNeed;
  bool_t bOverflow;
} dm__b64_dec_state_st;

static bool_t dm__b64_is_ws(dm_in char cCh)
{
  return ((' ' == cCh) || ('\t' == cCh) || ('\r' == cCh) || ('\n' == cCh)) ? DM_TRUE : DM_FALSE;
}

static uint8 dm__b64_decode_char(dm_in char cCh, dm_in bool_t bUrlSafe)
{
  if ((cCh >= 'A') && (cCh <= 'Z'))
  {
    return (uint8)(cCh - 'A');
  }
  if ((cCh >= 'a') && (cCh <= 'z'))
  {
    return (uint8)((cCh - 'a') + 26);
  }
  if ((cCh >= '0') && (cCh <= '9'))
  {
    return (uint8)((cCh - '0') + 52);
  }
  if (DM_TRUE == bUrlSafe)
  {
    if ('-' == cCh)
    {
      return 62u;
    }
    if ('_' == cCh)
    {
      return 63u;
    }
  }
  else
  {
    if ('+' == cCh)
    {
      return 62u;
    }
    if ('/' == cCh)
    {
      return 63u;
    }
  }
  return 0xFFu;
}

static void dm__b64_emit_bytes(dm_io dm__b64_dec_state_st *pstState, dm_in const uint8 *pu8Bytes,
                               dm_in size_t uCount)
{
  pstState->uNeed += uCount;
  if ((NULL == pstState->pu8Out) || (DM_TRUE == pstState->bOverflow))
  {
    return;
  }
  if (uCount > (pstState->uCap - pstState->uWritten))
  {
    pstState->bOverflow = DM_TRUE;
    return;
  }
  memcpy(pstState->pu8Out + pstState->uWritten, pu8Bytes, uCount);
  pstState->uWritten += uCount;
  return;
}

static int dm__b64_finish_tail(dm_io dm__b64_dec_state_st *pstState, dm_in const uint8 au8Q[4],
                               dm_in size_t uQ, dm_in size_t uPad, dm_in uint32 u32Flags)
{
  uint8 au8Tail[2];

  if (0u == uQ)
  {
    return DM_OK;
  }
  if (1u == uQ)
  {
    return DM_INVALID;
  }
  if (uPad > 0u)
  {
    if ((uQ + uPad) != 4u)
    {
      return DM_INVALID;
    }
  }
  else if (0u == (u32Flags & DM_BASE64_FLAG_NO_PAD))
  {
    return DM_INVALID;
  }

  if (2u == uQ)
  {
    if (0u != (au8Q[1] & 0x0Fu))
    {
      return DM_INVALID;
    }
    au8Tail[0] = (uint8)((au8Q[0] << 2u) | (au8Q[1] >> 4u));
    dm__b64_emit_bytes(pstState, au8Tail, 1u);
    return DM_OK;
  }

  if (0u != (au8Q[2] & 0x03u))
  {
    return DM_INVALID;
  }
  au8Tail[0] = (uint8)((au8Q[0] << 2u) | (au8Q[1] >> 4u));
  au8Tail[1] = (uint8)(((au8Q[1] & 0x0Fu) << 4u) | (au8Q[2] >> 2u));
  dm__b64_emit_bytes(pstState, au8Tail, 2u);
  return DM_OK;
}

static uint8 dm__hex_nibble(dm_in char cCh)
{
  if ((cCh >= '0') && (cCh <= '9'))
  {
    return (uint8)(cCh - '0');
  }
  if ((cCh >= 'a') && (cCh <= 'f'))
  {
    return (uint8)((cCh - 'a') + 10);
  }
  if ((cCh >= 'A') && (cCh <= 'F'))
  {
    return (uint8)((cCh - 'A') + 10);
  }
  return 0xFFu;
}

size_t dm_base64_encode_size(dm_in size_t uInLen, dm_in uint32 u32Flags)
{
  size_t uFull = uInLen / 3u;
  size_t uRem = uInLen % 3u;
  size_t uTail = 0u;

  if (0u == uInLen)
  {
    return 1u;
  }
  if (uFull > ((SIZE_MAX - 1u) / 4u))
  {
    return 0u;
  }
  if (0u != uRem)
  {
    uTail = (0u != (u32Flags & DM_BASE64_FLAG_NO_PAD)) ? (uRem + 1u) : 4u;
    if ((uFull * 4u) > (SIZE_MAX - 1u - uTail))
    {
      return 0u;
    }
  }
  return (uFull * 4u) + uTail + 1u;
}

size_t dm_base64_decode_max_size(dm_in size_t uB64Len)
{
  if (0u == uB64Len)
  {
    return 0u;
  }
  if (uB64Len > (SIZE_MAX - 3u))
  {
    return 0u;
  }
  return ((uB64Len + 3u) / 4u) * 3u;
}

int dm_base64_encode(dm_in const uint8 *pu8In, dm_in size_t uInLen, dm_out char *pcOut,
                     dm_in size_t uOutCap, dm_in uint32 u32Flags)
{
  const char *pcAlpha = NULL;
  size_t uNeed = 0u;
  size_t uInPos = 0u;
  size_t uOutPos = 0u;
  size_t uRem = 0u;
  bool_t bNoPad = DM_FALSE;

  if ((0u != (u32Flags & ~DM__B64_ENCODE_FLAG_MASK)) || (NULL == pcOut) ||
      ((NULL == pu8In) && (uInLen > 0u)))
  {
    return DM_INVALID;
  }
  uNeed = dm_base64_encode_size(uInLen, u32Flags);
  if ((0u == uNeed) || (uOutCap < uNeed))
  {
    return DM_OVERFLOW;
  }

  pcAlpha = (0u != (u32Flags & DM_BASE64_FLAG_URLSAFE)) ? g_acB64Url : g_acB64Std;
  bNoPad = (0u != (u32Flags & DM_BASE64_FLAG_NO_PAD)) ? DM_TRUE : DM_FALSE;

  while ((uInPos + 3u) <= uInLen)
  {
    uint32 u32Triple = ((uint32)pu8In[uInPos] << 16u) | ((uint32)pu8In[uInPos + 1u] << 8u) |
                       (uint32)pu8In[uInPos + 2u];
    pcOut[uOutPos] = pcAlpha[(u32Triple >> 18u) & 0x3Fu];
    pcOut[uOutPos + 1u] = pcAlpha[(u32Triple >> 12u) & 0x3Fu];
    pcOut[uOutPos + 2u] = pcAlpha[(u32Triple >> 6u) & 0x3Fu];
    pcOut[uOutPos + 3u] = pcAlpha[u32Triple & 0x3Fu];
    uInPos += 3u;
    uOutPos += 4u;
  }

  uRem = uInLen - uInPos;
  if (1u == uRem)
  {
    uint32 u32B0 = (uint32)pu8In[uInPos];
    pcOut[uOutPos++] = pcAlpha[(u32B0 >> 2u) & 0x3Fu];
    pcOut[uOutPos++] = pcAlpha[(u32B0 & 0x03u) << 4u];
    if (DM_FALSE == bNoPad)
    {
      pcOut[uOutPos++] = '=';
      pcOut[uOutPos++] = '=';
    }
  }
  else if (2u == uRem)
  {
    uint32 u32Pair = ((uint32)pu8In[uInPos] << 8u) | (uint32)pu8In[uInPos + 1u];
    pcOut[uOutPos++] = pcAlpha[(u32Pair >> 10u) & 0x3Fu];
    pcOut[uOutPos++] = pcAlpha[(u32Pair >> 4u) & 0x3Fu];
    pcOut[uOutPos++] = pcAlpha[(u32Pair & 0x0Fu) << 2u];
    if (DM_FALSE == bNoPad)
    {
      pcOut[uOutPos++] = '=';
    }
  }

  pcOut[uOutPos] = '\0';
  return DM_OK;
}

int dm_base64_decode(dm_in const char *pcIn, dm_in size_t uInLen, dm_out uint8 *pu8Out,
                     dm_io size_t *puOutLen, dm_in uint32 u32Flags)
{
  dm__b64_dec_state_st stState;
  uint8 au8Q[4];
  size_t uQ = 0u;
  size_t uPad = 0u;
  size_t uIdx = 0u;
  bool_t bUrlSafe = DM_FALSE;
  bool_t bSkipWs = DM_FALSE;
  int iRc = DM_OK;

  if ((0u != (u32Flags & ~DM__B64_DECODE_FLAG_MASK)) || (NULL == puOutLen) ||
      ((NULL == pcIn) && (uInLen > 0u)))
  {
    return DM_INVALID;
  }

  memset(&stState, 0, sizeof(stState));
  stState.pu8Out = pu8Out;
  stState.uCap = (NULL != pu8Out) ? *puOutLen : 0u;
  bUrlSafe = (0u != (u32Flags & DM_BASE64_FLAG_URLSAFE)) ? DM_TRUE : DM_FALSE;
  bSkipWs = (0u != (u32Flags & DM_BASE64_FLAG_SKIP_WS)) ? DM_TRUE : DM_FALSE;

  for (uIdx = 0u; uIdx < uInLen; uIdx++)
  {
    char cCh = pcIn[uIdx];
    uint8 u8Val = 0u;

    if ((DM_TRUE == bSkipWs) && (DM_TRUE == dm__b64_is_ws(cCh)))
    {
      continue;
    }
    if ('=' == cCh)
    {
      if ((uQ < 2u) || ((uQ + uPad) >= 4u))
      {
        iRc = DM_INVALID;
        break;
      }
      uPad++;
      continue;
    }
    if (uPad > 0u)
    {
      iRc = DM_INVALID;
      break;
    }
    u8Val = dm__b64_decode_char(cCh, bUrlSafe);
    if (0xFFu == u8Val)
    {
      iRc = DM_INVALID;
      break;
    }
    au8Q[uQ++] = u8Val;
    if (4u == uQ)
    {
      uint8 au8Out3[3];
      au8Out3[0] = (uint8)((au8Q[0] << 2u) | (au8Q[1] >> 4u));
      au8Out3[1] = (uint8)(((au8Q[1] & 0x0Fu) << 4u) | (au8Q[2] >> 2u));
      au8Out3[2] = (uint8)(((au8Q[2] & 0x03u) << 6u) | au8Q[3]);
      dm__b64_emit_bytes(&stState, au8Out3, 3u);
      uQ = 0u;
    }
  }

  if (DM_OK == iRc)
  {
    iRc = dm__b64_finish_tail(&stState, au8Q, uQ, uPad, u32Flags);
  }
  dm_mem_zeroize(au8Q, sizeof(au8Q));

  if (DM_OK != iRc)
  {
    if ((NULL != pu8Out) && (stState.uWritten > 0u))
    {
      dm_mem_zeroize(pu8Out, stState.uWritten);
    }
    return iRc;
  }
  if (NULL == pu8Out)
  {
    *puOutLen = stState.uNeed;
    return DM_OK;
  }
  if (DM_TRUE == stState.bOverflow)
  {
    if (stState.uWritten > 0u)
    {
      dm_mem_zeroize(pu8Out, stState.uWritten);
    }
    *puOutLen = stState.uNeed;
    return DM_OVERFLOW;
  }
  *puOutLen = stState.uNeed;
  return DM_OK;
}

int dm_hex_encode(dm_in const uint8 *pu8In, dm_in size_t uInLen, dm_out char *pcOut,
                  dm_in size_t uOutCap, dm_in uint32 u32Flags)
{
  const char *pcAlpha = NULL;
  size_t uIdx = 0u;

  if ((0u != (u32Flags & ~DM_HEX_FLAG_UPPER)) || (NULL == pcOut) ||
      ((NULL == pu8In) && (uInLen > 0u)))
  {
    return DM_INVALID;
  }
  if (uInLen > ((SIZE_MAX - 1u) / 2u))
  {
    return DM_OVERFLOW;
  }
  if (uOutCap < ((uInLen * 2u) + 1u))
  {
    return DM_OVERFLOW;
  }

  pcAlpha = (0u != (u32Flags & DM_HEX_FLAG_UPPER)) ? g_acHexUpper : g_acHexLower;
  for (uIdx = 0u; uIdx < uInLen; uIdx++)
  {
    uint8 u8Byte = pu8In[uIdx];
    pcOut[uIdx * 2u] = pcAlpha[(u8Byte >> 4u) & 0x0Fu];
    pcOut[(uIdx * 2u) + 1u] = pcAlpha[u8Byte & 0x0Fu];
  }
  pcOut[uInLen * 2u] = '\0';
  return DM_OK;
}

int dm_hex_decode(dm_in const char *pcHex, dm_in size_t uHexLen, dm_out uint8 *pu8Out,
                  dm_io size_t *puOutLen)
{
  size_t uNeed = 0u;
  size_t uCap = 0u;
  size_t uIdx = 0u;
  size_t uWritten = 0u;
  bool_t bOverflow = DM_FALSE;

  if ((NULL == puOutLen) || ((NULL == pcHex) && (uHexLen > 0u)))
  {
    return DM_INVALID;
  }
  if (0u != (uHexLen & 1u))
  {
    return DM_INVALID;
  }

  uNeed = uHexLen / 2u;
  uCap = (NULL != pu8Out) ? *puOutLen : 0u;
  if ((NULL != pu8Out) && (uCap < uNeed))
  {
    bOverflow = DM_TRUE;
  }

  for (uIdx = 0u; uIdx < uNeed; uIdx++)
  {
    uint8 u8Hi = dm__hex_nibble(pcHex[uIdx * 2u]);
    uint8 u8Lo = dm__hex_nibble(pcHex[(uIdx * 2u) + 1u]);
    if ((0xFFu == u8Hi) || (0xFFu == u8Lo))
    {
      if ((NULL != pu8Out) && (uWritten > 0u))
      {
        dm_mem_zeroize(pu8Out, uWritten);
      }
      return DM_INVALID;
    }
    if ((NULL != pu8Out) && (DM_FALSE == bOverflow))
    {
      pu8Out[uIdx] = (uint8)((u8Hi << 4u) | u8Lo);
      uWritten++;
    }
  }

  *puOutLen = uNeed;
  return (DM_TRUE == bOverflow) ? DM_OVERFLOW : DM_OK;
}
