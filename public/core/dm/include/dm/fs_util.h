/**
 ******************************************************************************
 * @file    fs_util.h
 * @author  MDZ
 * @version 0.1.0
 * @brief   dm 跨平台文件系统高层安全原语（mkdir_p / rm_rf / read_file / write_atomic /
 * append_line）。
 ******************************************************************************
 */
#ifndef DM_FS_UTIL_H
#define DM_FS_UTIL_H

#include <dm/errno.h>
#include <dm/type.h>

#ifdef __cplusplus
extern "C"
{
#endif

/**
 * @brief 递归创建目录（类似 mkdir -p）；目录已存在返回 DM_OK；
 *        目标路径已存在且为普通文件时返回 DM_EXISTS。
 *        Windows 下当 iMode 为私有权限（iMode > 0 且 (iMode & 0077) == 0，如 0700）时，
 *        自动对新建中间目录与末级目标目录施加当前用户 owner-only 受保护 DACL（不改已有父目录）。
 * @return DM_OK 成功；DM_INVALID/DM_EXISTS/DM_PERM/DM_OVERFLOW/DM_IO 失败。
 */
int dm_fs_mkdir_p(dm_in const char *pcDir, dm_in int iMode);

/**
 * @brief 安全递归删除目录或文件（类似 rm -rf）：
 *        1. 路径不存在返回 DM_OK（幂等）；
 *        2. 严禁删除 NULL、""、"."、".."、"/"、"\\" 或盘符根（如 "C:\\" / "C:/"），返回
 * DM_INVALID；
 *        3. 遇符号链接（lstat）仅删除链接本身，绝不递归穿透进入外部目录。
 * @return DM_OK 成功；DM_INVALID/DM_RANGE/DM_PERM/DM_IO 失败。
 */
int dm_fs_rm_rf(dm_in const char *pcPath);

/**
 * @brief 一次性读取整文件到 DM 分配器分配的 NUL 结尾缓冲区（多分配 1 字节放 '\0'）。
 *        uMaxBytes == 0 使用默认上限 64 MiB；超限返回 DM_RANGE 且 *ppData 置 NULL。
 *        调用方须使用 dm_free(*ppData) 释放。
 * @return DM_OK 成功；DM_INVALID/DM_NOT_FOUND/DM_RANGE/DM_ALLOC/DM_PERM/DM_IO 失败。
 */
int dm_fs_read_file(dm_in const char *pcPath, dm_in size_t uMaxBytes, dm_out char **ppData,
                    dm_out size_t *puLen);

/**
 * @brief 原子写替换文件（同目录临时文件 -> 写满 -> fsync -> chmod -> 原子 rename 覆盖）：
 *        1. 临时文件名含 pid + dm_random 随机数，防并发撞名；
 *        2. POSIX 按 iMode 设置权限（0 走默认 0644）；Windows 下私有模式（如 0600）在写入正文前
 *           立即施加当前用户 owner-only 受保护 DACL，全程 0 暴露窗口；
 *        3. 任一步失败必 unlink 清理临时文件，保证原文件完好无损。
 * @return DM_OK 成功；DM_INVALID/DM_OVERFLOW/DM_PERM/DM_IO 失败。
 */
int dm_fs_write_atomic(dm_in const char *pcPath, dm_in const void *pData, dm_in size_t uLen,
                       dm_in int iMode);

/**
 * @brief 只追加写一行记录并 fsync（专供 .jsonl 等行日志）：
 *        1. 文件非空且末尾非 '\n'（断电半行残留）时自动先补 '\n' 再写本行；
 *        2. pcLine 内部严禁包含 '\n' 或 '\r'（返回 DM_INVALID，防行注入），自动在末尾补 '\n'；
 *        3. 建议调用方外部持 dm_flock_t 排他锁以防多进程交错。
 * @return DM_OK 成功；DM_INVALID/DM_PERM/DM_IO 失败。
 */
int dm_fs_append_line(dm_in const char *pcPath, dm_in const char *pcLine, dm_in size_t uLen);

/* 跨平台文件系统高层原语统一内部路径上限（供 fs_util.c 与 fs_path.c 共用唯一事实源） */
#define DM_FS_PATH_MAX 1024u

/* dm_fs_is_under_root() 行为标志 */
/* 仅当目标及待建尾段明确不存在(DM_ENOENT)时回溯最长存在祖先目录 realpath
 * （悬空链接与非缺失错误一律拒收） */
#define DM_FS_PATH_ALLOW_NONEXISTENT 0x01u
/* 允许在字节精确匹配失败时尝试大小写无关前缀匹配，但仍强制经真实目录身份
 * (st_dev + 非零 st_ino + S_IFDIR)复核，无法证明同一性即拒收 */
#define DM_FS_PATH_CASE_INSENSITIVE 0x02u

/**
 * @brief 纯词法跨平台路径规范化（零文件系统 I/O，任意线程安全）：
 *        1. 统一将 '\\' 转为 '/'，折叠多余分隔符（保留 POSIX 根 "/"、盘符根 "X:/" 与 UNC 根
 *           "//srv/share"）；
 *        2. 消除 "." 段并折算合法内部 ".." 段；拒收试图越出起点根的 ".."（如 "/../a"、
 *           "C:/../a"、"../a"）、Windows 盘符相对路径（如 "C:foo"）、设备前缀（"\\?\" /
 *           "\\.\"）及残缺 UNC 根（"//srv"）；
 *        3. 去除尾部多余 '/'（保留 "/" 与 "X:/"），结果写入 pcOut 并保证 '\0' 结尾。
 * @return DM_OK 成功；DM_INVALID 路径非法或存在越根逃逸；
 *         DM_OVERFLOW 输出缓冲不足或超 DM_FS_PATH_MAX。
 */
int dm_fs_path_normalize(dm_in const char *pcPath, dm_out char *pcOut, dm_in size_t uCap);

/**
 * @brief 跨平台规范路径根目录越权校验（点时刻快照检查，非内核原子句柄锁）：
 *        1. 校验 pcRootDir 必须为真实存在目录，获取 dm_fs_realpath 规范根路径与真实目录身份
 *           (st_dev, st_ino)；
 *        2. 拒绝 pcCandidate 中的设备前缀（\\?\、\\.\）、盘符相对路径及任意原始 ".." 段；
 *           相对路径基于规范根拼接；
 *        3. 优先对目标执行 dm_fs_realpath：
 *           - 目标存在：直接取真实规范路径；
 *           - 遇非缺失错误（DM_EACCES / DM_EPERM / DM_ELOOP / DM_ENOTDIR / DM_EIO /
 *             DM_ENAMETOOLONG）：立即失败闭环，严禁向父目录回退；
 *           - 仅当返回 DM_ENOENT：未设 DM_FS_PATH_ALLOW_NONEXISTENT 返回 DM_NOT_FOUND；
 *             已设标志时先以 dm_fs_lstat 复核（若节点存在如悬空符号链接/重解析点立即返
 *             DM_PERM；非 DM_ENOENT 错误立即失败闭环），仅在明确 DM_ENOENT 时逐级向上回溯，
 *             直至找到最长存在祖先目录（须经 dm_fs_stat 核实 S_IFDIR，中间各级同样仅允许
 *             明确 DM_ENOENT 继续上溯），验证该祖先目录位于根内后再拼接净尾段；
 *        4. 根目录归属判定以完整目录段边界与真实目录身份为准：
 *           - 绝不因盘符或 UNC 语法盲目做 ASCII 大小写折叠（兼容 Windows 每目录大小写敏感
 *             NTFS 语义）；
 *           - 先对精确分支与大小写后备分支统一强制校验完整目录段边界前置条件：要求
 *             uCandLen >= uRootLen，且（uCandLen == uRootLen，或 acCandReal[uRootLen] == '/'，
 *             或规范根本身以 '/' 结尾如 "/"、"X:/"）；段边界不成立（如 "/a/b" 遇 "/a/b2" 或
 *             "/A/B2"）立即返 DM_PERM，严禁进入前缀或身份复核；
 *           - 完整段边界通过后优先做字节精确前缀匹配；
 *           - 若字节精确匹配失败且（已设 DM_FS_PATH_CASE_INSENSITIVE 或仅 Windows 盘符字母
 *             大小写不同）：在已通过完整段边界的候选路径上，先校验长度 uRootLen 的完整目录段
 *             前缀仅存在 ASCII 大小写差异，再对该完整段前缀调用 dm_fs_stat，仅当 S_IFDIR 且
 *             st_dev 相等且 st_ino 相等且 st_ino != 0 时放行；无法证明同一性（如 st_ino == 0
 *             或 stat 失败或不同目录）一律失败闭环返 DM_PERM；
 *        5. TOCTOU 快照说明：本函数仅校验调用时刻的文件系统状态快照，不持有内核目录描述符锁；
 *           在不可信并发写目录场景下，调用方仍须结合目录权限/文件锁或打开后 fstat 二次核验；
 *        6. 校验通过且 pcResolvedOut != NULL 时输出最终规范化真实路径（'/' 分隔）。
 * @return DM_OK 安全位于根内；DM_PERM 越出根目录、命中悬空链接、权限受阻或无法证明目录同一性；
 *         DM_NOT_FOUND 根或目标不存在；DM_INVALID 参数/路径语法/未知标志非法或祖先为非目录；
 *         DM_OVERFLOW 路径超 DM_FS_PATH_MAX 或 uOutCap 不足；DM_IO 其他底层 I/O 错误。
 */
int dm_fs_is_under_root(dm_in const char *pcRootDir, dm_in const char *pcCandidate,
                        dm_in uint32 u32Flags, dm_out char *pcResolvedOut, dm_in size_t uOutCap);

#ifdef __cplusplus
}
#endif

#endif /* DM_FS_UTIL_H */
