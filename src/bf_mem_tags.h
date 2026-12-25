/**
 ******************************************************************************
 * @file    bf_mem_tags.h
 * @brief   BotFlow 应用业务内存标签表（位于 DM 应用标签段 401..415，零污染 DM 核心）。
 ******************************************************************************
 */
#ifndef BF_MEM_TAGS_H
#define BF_MEM_TAGS_H

#include <dm/mem.h>

#ifdef __cplusplus
extern "C"
{
#endif

#define BF_MEM_TAG_PROC 401
#define BF_MEM_TAG_CRYPTO 402
#define BF_MEM_TAG_JSON_SENS 403
#define BF_MEM_TAG_HTTP 404

static inline void bf_mem_tags_init(void)
{
  dm_mem_tag_name(BF_MEM_TAG_PROC, "bf.proc");
  dm_mem_tag_name(BF_MEM_TAG_CRYPTO, "bf.crypto");
  dm_mem_tag_name(BF_MEM_TAG_JSON_SENS, "bf.json_sens");
  dm_mem_tag_name(BF_MEM_TAG_HTTP, "bf.http");
}

#ifdef __cplusplus
}
#endif

#endif /* BF_MEM_TAGS_H */
