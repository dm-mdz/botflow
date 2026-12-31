/**
 ******************************************************************************
 * @file    uuid.h
 * @brief   dm 零第三方加密依赖 RFC 9562/4122 UUIDv4 生成与格式校验原语。
 *          管什么：基于 Layer 0 OS CSPRNG (dm_random) 生成密码学强度 UUIDv4 及格式校验。
 *          不管什么：不生成 UUIDv1/v5/v7、不回退时间戳弱随机、不附带业务前缀。
 *          线程约束：无全局可变状态，任意线程并发安全。
 ******************************************************************************
 */
#ifndef DM_UUID_H
#define DM_UUID_H

#include <dm/errno.h>
#include <dm/type.h>

#ifdef __cplusplus
extern "C"
{
#endif

#define DM_UUID_BIN_SIZE 16u /* 128-bit 原始二进制 UUID 字节数 */
#define DM_UUID_STR_SIZE 37u /* 36 字符规范串 "xxxxxxxx-xxxx-4xxx-yxxx-xxxxxxxxxxxx" + '\0' */

/**
 * @brief 生成 16 字节 RFC 9562 §5.4 / RFC 4122 §4.4 UUIDv4 原始字节。
 *        直接调用 Layer 0 OS CSPRNG (dm_random)，设置 version=4 (0100) 与 variant=RFC (10xx)。
 *        失败闭环红线：OS 熵源失败时立即擦零 au8Out 并返回 DM_IO，绝不退化为时间戳或伪随机。
 * @return DM_OK 成功；DM_INVALID 参数为 NULL；DM_IO 系统熵源读取失败。
 */
int dm_uuid_v4_bytes(dm_out uint8 au8Out[DM_UUID_BIN_SIZE]);

/**
 * @brief 生成小写规范格式 UUIDv4 字符串（36 字符 + '\0'，要求 uCap >= DM_UUID_STR_SIZE）。
 *        失败时若 pcOut != NULL 且 uCap > 0 则置 pcOut[0] = '\0'，并擦零内部栈随机缓冲。
 * @return DM_OK 成功；DM_INVALID pcOut 为 NULL；DM_OVERFLOW uCap < 37；DM_IO 系统熵源失败。
 */
int dm_uuid_v4(dm_out char *pcOut, dm_in size_t uCap);

/**
 * @brief 校验字符串是否为规范 36 字符 UUID 格式（8-4-4-4-12 十六进制，兼容大小写）。
 *        仅校验语法结构与分隔符位置，不限制具体版本号位。
 * @return DM_TRUE 合法；DM_FALSE 非法或为 NULL。
 */
bool_t dm_uuid_is_valid(dm_in const char *pcStr);

#ifdef __cplusplus
}
#endif

#endif /* DM_UUID_H */
