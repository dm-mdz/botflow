/**
 ******************************************************************************
 * @file    codec.h
 * @brief   dm 零依赖 RFC 4648 Base64（标准/URL-Safe）与通用 Hex 编解码原语。
 *          管什么：调用方缓冲模式下的无堆编解码、严格填充校验与解码失败擦零。
 *          不管什么：不做堆分配、不做 PEM/Data-URI 业务头解析。
 *          线程约束：纯无状态函数，任意线程并发安全。
 ******************************************************************************
 */
#ifndef DM_CODEC_H
#define DM_CODEC_H

#include <dm/errno.h>
#include <dm/type.h>

#ifdef __cplusplus
extern "C"
{
#endif

#define DM_BASE64_FLAG_STANDARD 0x00u /* RFC 4648 §4：'+' '/' + '=' 填充（默认） */
#define DM_BASE64_FLAG_URLSAFE 0x01u  /* RFC 4648 §5：'-' '_' */
#define DM_BASE64_FLAG_NO_PAD 0x02u   /* 编码省略 '='；解码允许无 '=' 填充 */
#define DM_BASE64_FLAG_SKIP_WS 0x04u  /* 仅解码生效：跳过 ASCII 空白(' ' '\t' '\r' '\n') */

#define DM_HEX_FLAG_LOWER 0x00u /* 小写 0-9a-f（默认） */
#define DM_HEX_FLAG_UPPER 0x01u /* 大写 0-9A-F */

/**
 * @brief 计算 Base64 编码所需输出缓冲区最小字节数（含末尾 '\0'）。
 *        若 uInLen 导致 size_t 溢出返回 0；uInLen == 0 返回 1（仅 '\0'）。
 */
size_t dm_base64_encode_size(dm_in size_t uInLen, dm_in uint32 u32Flags);

/**
 * @brief 计算 Base64 解码输出缓冲区安全上界字节数（不含 '\0'，用于预分配）。
 *        若 uB64Len 导致 size_t 溢出返回 0；uB64Len == 0 返回 0。
 */
size_t dm_base64_decode_max_size(dm_in size_t uB64Len);

/**
 * @brief 将二进制缓冲编码为 NUL 结尾 Base64 字符串（不支持原地重叠缓冲）。
 *        uInLen == 0 且 pu8In == NULL 合法（写出 ""）。
 *        u32Flags 仅接受 DM_BASE64_FLAG_{STANDARD,URLSAFE,NO_PAD} 组合，未知位返回 DM_INVALID。
 * @return DM_OK 成功；DM_INVALID 参数或标志非法；DM_OVERFLOW uOutCap 不足或长度溢出。
 */
int dm_base64_encode(dm_in const uint8 *pu8In, dm_in size_t uInLen, dm_out char *pcOut,
                     dm_in size_t uOutCap, dm_in uint32 u32Flags);

/**
 * @brief 严格按 RFC 4648 解码 Base64 文本至原始字节缓冲。
 *        puOutLen 为双向参数：入参传入 pu8Out 容量，出参写回实际解码字节数。
 *        1. 长度探测模式：pu8Out == NULL 时校验输入合法性并将精确解码字节数写入 *puOutLen
 *           返回 DM_OK；
 *        2. 严格校验：拒绝非法字符、错位 '='、孤立单字符量子(mod 4 == 1)及非规范非零填充尾位
 *           （RFC 4648 §3.5）；未设 DM_BASE64_FLAG_NO_PAD 时要求去除空白后长度为 4 的倍数且
 *           填充合法；
 *        3. 安全擦零：任何解码失败路径均对已写入的 pu8Out 前缀调用 dm_mem_zeroize()
 *           防止密钥碎片残留。
 * @return DM_OK 成功；DM_INVALID 输入/标志非法；DM_OVERFLOW 容量不足（*puOutLen 回填所需字节数）。
 */
int dm_base64_decode(dm_in const char *pcIn, dm_in size_t uInLen, dm_out uint8 *pu8Out,
                     dm_io size_t *puOutLen, dm_in uint32 u32Flags);

/**
 * @brief 将任意长度二进制缓冲编码为 NUL 结尾十六进制字符串（uOutCap 须 >= uInLen * 2 + 1）。
 *        uInLen == 0 且 pu8In == NULL 合法（写出 ""）；u32Flags 支持 DM_HEX_FLAG_{LOWER,UPPER}。
 * @return DM_OK 成功；DM_INVALID 参数或标志非法；DM_OVERFLOW 缓冲不足或长度溢出。
 */
int dm_hex_encode(dm_in const uint8 *pu8In, dm_in size_t uInLen, dm_out char *pcOut,
                  dm_in size_t uOutCap, dm_in uint32 u32Flags);

/**
 * @brief 将十六进制字符串（兼容大小写 0-9a-fA-F）解码为原始字节缓冲。
 *        puOutLen 为双向参数：入参传入 pu8Out 容量，出参写回实际解码字节数（uHexLen / 2）。
 *        1. 长度探测模式：pu8Out == NULL 时校验全串合法性并写入 uHexLen / 2 返回 DM_OK；
 *        2. 拒绝奇数长度与任意非十六进制字符；失败时对已写前缀调用 dm_mem_zeroize() 擦零。
 * @return DM_OK 成功；DM_INVALID 参数非法、奇数长度或含非法字符；DM_OVERFLOW 容量不足。
 */
int dm_hex_decode(dm_in const char *pcHex, dm_in size_t uHexLen, dm_out uint8 *pu8Out,
                  dm_io size_t *puOutLen);

#ifdef __cplusplus
}
#endif

#endif /* DM_CODEC_H */
