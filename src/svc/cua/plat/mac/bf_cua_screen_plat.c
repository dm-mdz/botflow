/**
 ******************************************************************************
 * @file    bf_cua_screen_plat.c
 * @brief   BotFlow CUA macOS 平台显示边界查询与 CoreGraphics 原生键鼠注入驱动。
 *          - 严格复用 DM 底座 <dm/utf8.h> dm_utf8_decode_one() 有界 RFC 3629 UTF-8 解码；
 *          - 拖拽步进延时统一走 dm_sleep()（零裸 nanosleep）；
 *          - 仅在 Apple 平台编译。
 ******************************************************************************
 */

#if defined(__APPLE__)

#include "svc/cua/bf_cua_screen.h"

#include <dm.h>
#include <dm/utf8.h>

#include <ApplicationServices/ApplicationServices.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>

#include <ctype.h>
#include <string.h>

#define BF__MAC_DRAG_STEPS 6u
#define BF__MAC_TYPE_CHUNK_MAX 20u

typedef struct bf__mac_key_ent
{
  const char *pcName;
  CGKeyCode u16Code;
} bf__mac_key_ent_st;

static const bf__mac_key_ent_st g_astBfMacKeyMap[] = {
    {"a", 0u},           {"s", 1u},           {"d", 2u},
    {"f", 3u},           {"h", 4u},           {"g", 5u},
    {"z", 6u},           {"x", 7u},           {"c", 8u},
    {"v", 9u},           {"b", 11u},          {"q", 12u},
    {"w", 13u},          {"e", 14u},          {"r", 15u},
    {"y", 16u},          {"t", 17u},          {"1", 18u},
    {"2", 19u},          {"3", 20u},          {"4", 21u},
    {"6", 22u},          {"5", 23u},          {"=", 24u},
    {"9", 25u},          {"7", 26u},          {"-", 27u},
    {"8", 28u},          {"0", 29u},          {"]", 30u},
    {"o", 31u},          {"u", 32u},          {"[", 33u},
    {"i", 34u},          {"p", 35u},          {"enter", 36u},
    {"return", 36u},     {"l", 37u},          {"j", 38u},
    {"'", 39u},          {"k", 40u},          {";", 41u},
    {"\\", 42u},         {",", 43u},          {"/", 44u},
    {"n", 45u},          {"m", 46u},          {".", 47u},
    {"tab", 48u},        {"space", 49u},      {" ", 49u},
    {"`", 50u},          {"backspace", 51u},  {"escape", 53u},
    {"esc", 53u},        {"f1", 122u},        {"f2", 120u},
    {"f3", 99u},         {"f4", 118u},        {"f5", 96u},
    {"f6", 97u},         {"f7", 98u},         {"f8", 100u},
    {"f9", 101u},        {"f10", 109u},       {"f11", 103u},
    {"f12", 111u},       {"home", 115u},      {"pageup", 116u},
    {"delete", 117u},    {"end", 119u},       {"pagedown", 121u},
    {"arrowleft", 123u}, {"left", 123u},      {"arrowright", 124u},
    {"right", 124u},     {"arrowdown", 125u}, {"down", 125u},
    {"arrowup", 126u},   {"up", 126u},
};

int bf_cua_screen_capture_file(dm_in const char *pcOutPath, dm_in uint32 u32MaxWidth,
                               dm_out bf_cua_screen_cap_res_st *pstRes)
{
  (void)u32MaxWidth;
  if (NULL != pstRes)
  {
    memset(pstRes, 0, sizeof(*pstRes));
  }
  if ((NULL == pcOutPath) || ('\0' == pcOutPath[0]) || (NULL == pstRes))
  {
    return DM_INVALID;
  }
  return DM_UNSUPPORTED;
}

int bf_cua_screen_primary_bounds(dm_out uint32 *pu32Width, dm_out uint32 *pu32Height)
{
  CGRect stBounds;

  if (NULL != pu32Width)
  {
    *pu32Width = 0u;
  }
  if (NULL != pu32Height)
  {
    *pu32Height = 0u;
  }
  if ((NULL == pu32Width) || (NULL == pu32Height))
  {
    return DM_INVALID;
  }
  stBounds = CGDisplayBounds(CGMainDisplayID());
  if ((stBounds.size.width <= 0.0) || (stBounds.size.height <= 0.0))
  {
    return DM_FAILD;
  }
  *pu32Width = (uint32)stBounds.size.width;
  *pu32Height = (uint32)stBounds.size.height;
  return DM_OK;
}

static double bf__mac_clamp01(dm_in double dVal)
{
  if (dVal < 0.0)
  {
    return 0.0;
  }
  if (dVal > 1.0)
  {
    return 1.0;
  }
  return dVal;
}

static CGPoint bf__mac_resolve_point(dm_in CGRect stBounds, dm_in bool_t bNorm, dm_in double dNormX,
                                     dm_in double dNormY, dm_in int32 i32X, dm_in int32 i32Y)
{
  CGPoint stPt;

  if (DM_TRUE == bNorm)
  {
    stPt.x = stBounds.origin.x + (bf__mac_clamp01(dNormX) * stBounds.size.width);
    stPt.y = stBounds.origin.y + (bf__mac_clamp01(dNormY) * stBounds.size.height);
  }
  else
  {
    stPt.x = (double)i32X;
    stPt.y = (double)i32Y;
  }
  return stPt;
}

static CGEventFlags bf__mac_mod_flags(dm_in uint32 u32Mods)
{
  CGEventFlags u64Flags = 0u;

  if (0u != (u32Mods & BF_CUA_SCR_MOD_SHIFT))
  {
    u64Flags |= kCGEventFlagMaskShift;
  }
  if (0u != (u32Mods & BF_CUA_SCR_MOD_CTRL))
  {
    u64Flags |= kCGEventFlagMaskControl;
  }
  if (0u != (u32Mods & BF_CUA_SCR_MOD_ALT))
  {
    u64Flags |= kCGEventFlagMaskAlternate;
  }
  if (0u != (u32Mods & BF_CUA_SCR_MOD_META))
  {
    u64Flags |= kCGEventFlagMaskCommand;
  }
  return u64Flags;
}

static int bf__mac_post_mouse(dm_in CGEventType eType, dm_in CGPoint stPt, dm_in CGMouseButton eBtn,
                              dm_in int64 i64ClickState, dm_in CGEventFlags u64Flags)
{
  CGEventRef pEv = CGEventCreateMouseEvent(NULL, eType, stPt, eBtn);

  if (NULL == pEv)
  {
    return DM_FAILD;
  }
  if (i64ClickState > 0)
  {
    CGEventSetIntegerValueField(pEv, kCGMouseEventClickState, i64ClickState);
  }
  if (0u != u64Flags)
  {
    CGEventSetFlags(pEv, u64Flags);
  }
  CGEventPost(kCGHIDEventTap, pEv);
  CFRelease(pEv);
  return DM_OK;
}

static int bf__mac_inject_drag(dm_in CGPoint stFrom, dm_in CGPoint stTo,
                               dm_in CGEventFlags u64Flags)
{
  uint32 u32I = 0u;
  int iRc = bf__mac_post_mouse(kCGEventLeftMouseDown, stFrom, kCGMouseButtonLeft, 1, u64Flags);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  for (u32I = 1u; u32I <= BF__MAC_DRAG_STEPS; u32I++)
  {
    CGPoint stStep;
    double dT = (double)u32I / (double)BF__MAC_DRAG_STEPS;
    dm_sleep(8u);
    stStep.x = stFrom.x + ((stTo.x - stFrom.x) * dT);
    stStep.y = stFrom.y + ((stTo.y - stFrom.y) * dT);
    iRc = bf__mac_post_mouse(kCGEventLeftMouseDragged, stStep, kCGMouseButtonLeft, 0, u64Flags);
    if (DM_OK != iRc)
    {
      return iRc;
    }
  }
  dm_sleep(8u);
  return bf__mac_post_mouse(kCGEventLeftMouseUp, stTo, kCGMouseButtonLeft, 1, u64Flags);
}

static int bf__mac_inject_scroll(dm_in CGPoint stPt, dm_in int32 i32DeltaX, dm_in int32 i32DeltaY)
{
  CGEventRef pMove = CGEventCreateMouseEvent(NULL, kCGEventMouseMoved, stPt, kCGMouseButtonLeft);
  CGEventRef pScroll = NULL;

  if (NULL != pMove)
  {
    CGEventPost(kCGHIDEventTap, pMove);
    CFRelease(pMove);
  }
  pScroll =
      CGEventCreateScrollWheelEvent(NULL, kCGScrollEventUnitPixel, 2u, -i32DeltaY, -i32DeltaX);
  if (NULL == pScroll)
  {
    return DM_FAILD;
  }
  CGEventPost(kCGHIDEventTap, pScroll);
  CFRelease(pScroll);
  return DM_OK;
}

static bool_t bf__mac_str_eq_ci(dm_in const char *pcA, dm_in size_t uALen, dm_in const char *pcB)
{
  size_t uI = 0u;

  if (strlen(pcB) != uALen)
  {
    return DM_FALSE;
  }
  for (uI = 0u; uI < uALen; uI++)
  {
    if (tolower((unsigned char)pcA[uI]) != tolower((unsigned char)pcB[uI]))
    {
      return DM_FALSE;
    }
  }
  return DM_TRUE;
}

static bool_t bf__mac_lookup_keycode(dm_in const char *pcTok, dm_in size_t uLen,
                                     dm_out CGKeyCode *pu16Out)
{
  size_t uI = 0u;

  for (uI = 0u; uI < (sizeof(g_astBfMacKeyMap) / sizeof(g_astBfMacKeyMap[0])); uI++)
  {
    if (DM_TRUE == bf__mac_str_eq_ci(pcTok, uLen, g_astBfMacKeyMap[uI].pcName))
    {
      *pu16Out = g_astBfMacKeyMap[uI].u16Code;
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static int bf__mac_post_unicode_chunk(dm_in const UniChar *pu16Chars, dm_in size_t uCount,
                                      dm_in CGEventFlags u64Flags)
{
  CGEventRef pDown = CGEventCreateKeyboardEvent(NULL, 0u, true);
  CGEventRef pUp = CGEventCreateKeyboardEvent(NULL, 0u, false);

  if ((NULL == pDown) || (NULL == pUp))
  {
    if (NULL != pDown)
    {
      CFRelease(pDown);
    }
    if (NULL != pUp)
    {
      CFRelease(pUp);
    }
    return DM_FAILD;
  }
  if (0u != u64Flags)
  {
    CGEventSetFlags(pDown, u64Flags);
    CGEventSetFlags(pUp, u64Flags);
  }
  CGEventKeyboardSetUnicodeString(pDown, (UniCharCount)uCount, pu16Chars);
  CGEventKeyboardSetUnicodeString(pUp, (UniCharCount)uCount, pu16Chars);
  CGEventPost(kCGHIDEventTap, pDown);
  CGEventPost(kCGHIDEventTap, pUp);
  CFRelease(pDown);
  CFRelease(pUp);
  return DM_OK;
}

static int bf__mac_inject_type(dm_in const char *pcText, dm_in CGEventFlags u64Flags)
{
  const char *pcCur = pcText;
  size_t uRem = 0u;
  UniChar au16Buf[BF__MAC_TYPE_CHUNK_MAX];
  size_t uCnt = 0u;

  if ((NULL == pcText) || ('\0' == pcText[0]))
  {
    return DM_INVALID;
  }
  uRem = strlen(pcText);
  while (uRem > 0u)
  {
    uint32 u32Cp = 0xFFFDu;
    size_t uAdv = 1u;
    size_t uNeed = 1u;
    int iDecRc = dm_utf8_decode_one(pcCur, uRem, &u32Cp, &uAdv);
    if (DM_OK != iDecRc)
    {
      u32Cp = 0xFFFDu;
      uAdv = 1u;
    }
    if ((0u == uAdv) || (uAdv > uRem))
    {
      break;
    }
    pcCur += uAdv;
    uRem -= uAdv;
    uNeed = (u32Cp > 0xFFFFu) ? 2u : 1u;
    if ((uCnt + uNeed) > BF__MAC_TYPE_CHUNK_MAX)
    {
      int iRc = bf__mac_post_unicode_chunk(au16Buf, uCnt, u64Flags);
      if (DM_OK != iRc)
      {
        return iRc;
      }
      uCnt = 0u;
    }
    if (u32Cp <= 0xFFFFu)
    {
      au16Buf[uCnt++] = (UniChar)u32Cp;
    }
    else
    {
      uint32 u32Sub = u32Cp - 0x10000u;
      au16Buf[uCnt++] = (UniChar)(0xD800u + (u32Sub >> 10u));
      au16Buf[uCnt++] = (UniChar)(0xDC00u + (u32Sub & 0x3FFu));
    }
  }
  if (uCnt > 0u)
  {
    return bf__mac_post_unicode_chunk(au16Buf, uCnt, u64Flags);
  }
  return DM_OK;
}

static uint32 bf__mac_parse_mod_token(dm_in const char *pcTok, dm_in size_t uLen)
{
  if (DM_TRUE == bf__mac_str_eq_ci(pcTok, uLen, "shift"))
  {
    return BF_CUA_SCR_MOD_SHIFT;
  }
  if ((DM_TRUE == bf__mac_str_eq_ci(pcTok, uLen, "ctrl")) ||
      (DM_TRUE == bf__mac_str_eq_ci(pcTok, uLen, "control")))
  {
    return BF_CUA_SCR_MOD_CTRL;
  }
  if ((DM_TRUE == bf__mac_str_eq_ci(pcTok, uLen, "alt")) ||
      (DM_TRUE == bf__mac_str_eq_ci(pcTok, uLen, "option")))
  {
    return BF_CUA_SCR_MOD_ALT;
  }
  if ((DM_TRUE == bf__mac_str_eq_ci(pcTok, uLen, "cmd")) ||
      (DM_TRUE == bf__mac_str_eq_ci(pcTok, uLen, "command")) ||
      (DM_TRUE == bf__mac_str_eq_ci(pcTok, uLen, "meta")) ||
      (DM_TRUE == bf__mac_str_eq_ci(pcTok, uLen, "super")))
  {
    return BF_CUA_SCR_MOD_META;
  }
  return 0u;
}

static int bf__mac_inject_key(dm_in const char *pcKey, dm_in uint32 u32BaseMods)
{
  const char *pcP = pcKey;
  const char *pcLastTok = pcKey;
  size_t uLastLen = 0u;
  uint32 u32Mods = u32BaseMods;
  CGKeyCode u16Code = 0u;
  CGEventFlags u64Flags = 0u;

  if ((NULL == pcKey) || ('\0' == pcKey[0]))
  {
    return DM_INVALID;
  }
  while ('\0' != *pcP)
  {
    const char *pcPlus = strchr(pcP, '+');
    size_t uTokLen = (NULL != pcPlus) ? (size_t)(pcPlus - pcP) : strlen(pcP);
    if ((NULL != pcPlus) && (uTokLen > 0u))
    {
      u32Mods |= bf__mac_parse_mod_token(pcP, uTokLen);
      pcP = pcPlus + 1;
    }
    else
    {
      pcLastTok = pcP;
      uLastLen = uTokLen;
      break;
    }
  }
  u64Flags = bf__mac_mod_flags(u32Mods);
  if ((uLastLen > 0u) && (DM_TRUE == bf__mac_lookup_keycode(pcLastTok, uLastLen, &u16Code)))
  {
    CGEventRef pDown = CGEventCreateKeyboardEvent(NULL, u16Code, true);
    CGEventRef pUp = CGEventCreateKeyboardEvent(NULL, u16Code, false);
    if ((NULL == pDown) || (NULL == pUp))
    {
      if (NULL != pDown)
      {
        CFRelease(pDown);
      }
      if (NULL != pUp)
      {
        CFRelease(pUp);
      }
      return DM_FAILD;
    }
    if (0u != u64Flags)
    {
      CGEventSetFlags(pDown, u64Flags);
      CGEventSetFlags(pUp, u64Flags);
    }
    CGEventPost(kCGHIDEventTap, pDown);
    CGEventPost(kCGHIDEventTap, pUp);
    CFRelease(pDown);
    CFRelease(pUp);
    return DM_OK;
  }
  if (uLastLen > 0u)
  {
    return bf__mac_inject_type(pcLastTok, u64Flags);
  }
  return DM_INVALID;
}

int bf_cua_screen_input_inject(dm_in const bf_cua_screen_input_req_st *pstReq)
{
  CGRect stBounds;
  CGPoint stPt;
  CGEventFlags u64Flags = 0u;

  if (NULL == pstReq)
  {
    return DM_INVALID;
  }
  if (!AXIsProcessTrusted())
  {
    return DM_PERM;
  }
  stBounds = CGDisplayBounds(CGMainDisplayID());
  stPt = bf__mac_resolve_point(stBounds, pstReq->bNormCoord, pstReq->dNormX, pstReq->dNormY,
                               pstReq->i32X, pstReq->i32Y);
  u64Flags = bf__mac_mod_flags(pstReq->u32Modifiers);

  switch (pstReq->eKind)
  {
  case BF_CUA_SCR_IN_CLICK:
    if (DM_OK != bf__mac_post_mouse(kCGEventLeftMouseDown, stPt, kCGMouseButtonLeft, 1, u64Flags))
    {
      return DM_FAILD;
    }
    return bf__mac_post_mouse(kCGEventLeftMouseUp, stPt, kCGMouseButtonLeft, 1, u64Flags);
  case BF_CUA_SCR_IN_DBLCLICK:
    if ((DM_OK !=
         bf__mac_post_mouse(kCGEventLeftMouseDown, stPt, kCGMouseButtonLeft, 1, u64Flags)) ||
        (DM_OK != bf__mac_post_mouse(kCGEventLeftMouseUp, stPt, kCGMouseButtonLeft, 1, u64Flags)) ||
        (DM_OK != bf__mac_post_mouse(kCGEventLeftMouseDown, stPt, kCGMouseButtonLeft, 2, u64Flags)))
    {
      return DM_FAILD;
    }
    return bf__mac_post_mouse(kCGEventLeftMouseUp, stPt, kCGMouseButtonLeft, 2, u64Flags);
  case BF_CUA_SCR_IN_RCLICK:
    if (DM_OK != bf__mac_post_mouse(kCGEventRightMouseDown, stPt, kCGMouseButtonRight, 1, u64Flags))
    {
      return DM_FAILD;
    }
    return bf__mac_post_mouse(kCGEventRightMouseUp, stPt, kCGMouseButtonRight, 1, u64Flags);
  case BF_CUA_SCR_IN_DRAG:
  {
    CGPoint stTo = bf__mac_resolve_point(stBounds, pstReq->bNormCoord, pstReq->dNormToX,
                                         pstReq->dNormToY, pstReq->i32ToX, pstReq->i32ToY);
    return bf__mac_inject_drag(stPt, stTo, u64Flags);
  }
  case BF_CUA_SCR_IN_SCROLL:
    return bf__mac_inject_scroll(stPt, pstReq->i32DeltaX, pstReq->i32DeltaY);
  case BF_CUA_SCR_IN_KEY:
  case BF_CUA_SCR_IN_HOTKEY:
    return bf__mac_inject_key(pstReq->pcKey, pstReq->u32Modifiers);
  case BF_CUA_SCR_IN_TYPE:
    return bf__mac_inject_type(pstReq->pcText, u64Flags);
  default:
    return DM_INVALID;
  }
}

void bf_cua_screen_fini(void)
{
}

#else

extern int g_iBfCuaScreenMacStub;

#endif /* __APPLE__ */
