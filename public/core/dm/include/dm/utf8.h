/**
 ******************************************************************************
 * @file    utf8.h
 * @brief   dm 零依赖 RFC 3629 UTF-8 校验、码点解码、边界安全截断与 U+FFFD 清洗原语。
 *          管什么：纯内存 UTF-8 字节序列校验、码点计数、无损安全切片与规范化清洗。
 *          不管什么：不做堆分配、不做业务长度策略或 Unicode 规范化(NFC/NFD)。
 *          线程约束：纯无状态函数，任意线程并发安全。
 ******************************************************************************
 */
#ifndef DM_UTF8_H
#define DM_UTF8_H

#include <dm/errno.h>
#include <dm/type.h>

#ifdef __cplusplus
extern "C"
{
#endif

/**
 * @brief 严格按 RFC 3629 校验字节区间是否为合法 UTF-8（拒收过长编码、UTF-16 代理对
 *        U+D800..U+DFFF、超 U+10FFFF、截断尾序列与孤立续字节 0x80..0xBF）。
 *        说明：uLen == 0 返回 DM_TRUE；pcStr == NULL 且 uLen > 0 返回 DM_FALSE；
 *        允许按 RFC 3629 存在的 0x00（U+0000），若业务禁止内嵌 NUL 请调用方自行检查。
 * @return DM_TRUE 合法；DM_FALSE 非法。
 */
bool_t dm_utf8_is_valid(dm_in const char *pcStr, dm_in size_t uLen);

/**
 * @brief 从序列起始位置解码单个 RFC 3629 Unicode 标量值。
 *        pu32Cp 可为 NULL（仅测步长）；puStep 必填，成功时写入 1..4 字节步长。
 * @return DM_OK 成功；DM_INVALID 参数非法、uLen == 0 或首字符编码非法/截断。
 */
int dm_utf8_decode_one(dm_in const char *pcStr, dm_in size_t uLen, dm_out uint32 *pu32Cp,
                       dm_out size_t *puStep);

/**
 * @brief 严格按 RFC 3629 校验并统计 UTF-8 字节区间内的 Unicode 标量值（码点）总数。
 *        puCount 可为 NULL（纯校验模式）；uLen == 0 返回 DM_OK 且 *puCount = 0。
 * @return DM_OK 合法；DM_INVALID 参数非法或存在非法 UTF-8 字节序列。
 */
int dm_utf8_count_codepoints(dm_in const char *pcStr, dm_in size_t uLen, dm_out size_t *puCount);

/**
 * @brief 计算不超过 uMaxBytes 的最大 UTF-8 安全前缀字节数（绝不截断合法多字节字符，
 *        且绝不越过 uLen 读内存）。
 *        若 uLen <= uMaxBytes，对合法串返回 uLen；遇尾部不完整多字节序列回退至前一个完整边界。
 *        pcStr == NULL 或 uLen == 0 或 uMaxBytes == 0 返回 0。
 * @return 安全前缀字节数（范围 0..min(uLen, uMaxBytes)）。
 */
size_t dm_utf8_safe_len(dm_in const char *pcStr, dm_in size_t uLen, dm_in size_t uMaxBytes);

/**
 * @brief 按最大码点数与输出缓冲容量双重约束拷贝合法 UTF-8 前缀并保证 '\0' 结尾。
 *        最多拷贝 uMaxCodepoints 个完整合法码点，遇输出容量不足或首个非法字节立即干净截停。
 *        pcDst 必填且 uDstCap >= 1；uSrcLen == 0 写入空串并返回 DM_OK。
 * @return DM_OK 成功；DM_INVALID 参数非法（pcDst == NULL、uDstCap == 0 或 pcSrc == NULL 且
 *         uSrcLen > 0）。
 */
int dm_utf8_prefix_copy(dm_in const char *pcSrc, dm_in size_t uSrcLen, dm_in size_t uMaxCodepoints,
                        dm_out char *pcDst, dm_in size_t uDstCap);

/**
 * @brief 清洗 UTF-8 字节序列：将每段非法最大子序列（Unicode §3.9 Maximal Subpart）替换为
 *        U+FFFD（0xEF 0xBF 0xBD），写入 pcDst 并保证 '\0' 结尾。
 *        1. 长度探测模式：pcDst == NULL 且 uDstCap == 0 且 puOutLen != NULL 时，不写输出缓冲，
 *           仅计算清洗后精确字节数（不含 '\0'）写入 *puOutLen 并返回 DM_OK；
 *        2. 容量不足模式：pcDst != NULL 且 uDstCap < need + 1 时，若 uDstCap > 0 则写入尽可能多的
 *           完整合法 UTF-8 字符 + '\0'（uDstCap == 0 不写任何字节），将完整所需字节数写入
 *           *puOutLen（若非 NULL）并返回 DM_OVERFLOW。
 * @return DM_OK 成功；DM_OVERFLOW 输出缓冲不足；DM_INVALID 参数非法。
 */
int dm_utf8_sanitize(dm_in const char *pcSrc, dm_in size_t uSrcLen, dm_out char *pcDst,
                     dm_in size_t uDstCap, dm_out size_t *puOutLen);

#ifdef __cplusplus
}
#endif

#endif /* DM_UTF8_H */
