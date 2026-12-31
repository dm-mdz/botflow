/**
 ******************************************************************************
 * @file    uuid.c
 * @brief   dm 零第三方加密依赖 RFC 9562/4122 UUIDv4 生成与格式校验实现。
 ******************************************************************************
 */

#include <dm/uuid.h>
#include <dm.h>
#include <dm/mem.h>

#include <string.h>

static const char g_acUuidHex[17] = "0123456789abcdef";

static bool_t dm__uuid_is_hex(dm_in char cCh)
{
  if ((cCh >= '0') && (cCh <= '9'))
  {
    return DM_TRUE;
  }
  if ((cCh >= 'a') && (cCh <= 'f'))
  {
    return DM_TRUE;
  }
  if ((cCh >= 'A') && (cCh <= 'F'))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

int dm_uuid_v4_bytes(dm_out uint8 au8Out[DM_UUID_BIN_SIZE])
{
  dm_random_st stReq;
  int iRc = 0;

  if (NULL == au8Out)
  {
    return DM_INVALID;
  }
  memset(&stReq, 0, sizeof(stReq));
  iRc = dm_random(NULL, &stReq, au8Out, DM_UUID_BIN_SIZE, 0u, NULL);
  if (0 != iRc)
  {
    dm_mem_zeroize(au8Out, DM_UUID_BIN_SIZE);
    return DM_IO;
  }

  /* RFC 9562 §5.4 / RFC 4122 §4.4: version = 4 (0100), variant = RFC (10xx) */
  au8Out[6] = (uint8)((au8Out[6] & 0x0Fu) | 0x40u);
  au8Out[8] = (uint8)((au8Out[8] & 0x3Fu) | 0x80u);
  return DM_OK;
}

int dm_uuid_v4(dm_out char *pcOut, dm_in size_t uCap)
{
  uint8 au8Bin[DM_UUID_BIN_SIZE];
  size_t uIdx = 0u;
  size_t uPos = 0u;
  int iRc = DM_OK;

  if (NULL == pcOut)
  {
    return DM_INVALID;
  }
  if (uCap < DM_UUID_STR_SIZE)
  {
    if (uCap > 0u)
    {
      pcOut[0] = '\0';
    }
    return DM_OVERFLOW;
  }

  iRc = dm_uuid_v4_bytes(au8Bin);
  if (DM_OK != iRc)
  {
    pcOut[0] = '\0';
    dm_mem_zeroize(au8Bin, sizeof(au8Bin));
    return iRc;
  }

  for (uIdx = 0u; uIdx < DM_UUID_BIN_SIZE; uIdx++)
  {
    uint8 u8Byte = au8Bin[uIdx];
    pcOut[uPos++] = g_acUuidHex[(u8Byte >> 4u) & 0x0Fu];
    pcOut[uPos++] = g_acUuidHex[u8Byte & 0x0Fu];
    if ((3u == uIdx) || (5u == uIdx) || (7u == uIdx) || (9u == uIdx))
    {
      pcOut[uPos++] = '-';
    }
  }
  pcOut[uPos] = '\0';
  dm_mem_zeroize(au8Bin, sizeof(au8Bin));
  return DM_OK;
}

bool_t dm_uuid_is_valid(dm_in const char *pcStr)
{
  size_t uIdx = 0u;

  if (NULL == pcStr)
  {
    return DM_FALSE;
  }
  for (uIdx = 0u; uIdx < (DM_UUID_STR_SIZE - 1u); uIdx++)
  {
    char cCh = pcStr[uIdx];
    if ('\0' == cCh)
    {
      return DM_FALSE;
    }
    if ((8u == uIdx) || (13u == uIdx) || (18u == uIdx) || (23u == uIdx))
    {
      if ('-' != cCh)
      {
        return DM_FALSE;
      }
    }
    else if (DM_FALSE == dm__uuid_is_hex(cCh))
    {
      return DM_FALSE;
    }
  }
  return ('\0' == pcStr[DM_UUID_STR_SIZE - 1u]) ? DM_TRUE : DM_FALSE;
}
