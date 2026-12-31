/**
 ******************************************************************************
 * @file    af_mob_crypto.c
 * @brief   Pure-C11 FIPS 180-4 SHA-256, HMAC-SHA256, RFC 5869 HKDF-SHA256,
 *          and Monocypher RFC 8439 IETF ChaCha20-Poly1305 AEAD (Apache-2.0).
 ******************************************************************************
 */

#include "af_mob_internal.h"
#include "monocypher.h"

#include <string.h>

/* ---- FIPS 180-4 SHA-256 ---- */

static const uint32_t k_sha256_k[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u,
    0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu,
    0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu,
    0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu,
    0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
    0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u,
    0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u,
    0xc67178f2u};

typedef struct af_sha256_ctx
{
  uint32_t h[8];
  uint64_t total_len;
  uint8_t buf[64];
  size_t buf_len;
} af_sha256_ctx_st;

static inline uint32_t rotr32(uint32_t x, uint32_t n)
{
  return (x >> n) | (x << (32u - n));
}

static inline uint32_t load_be32(const uint8_t p[4])
{
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static inline void store_be32(uint8_t p[4], uint32_t v)
{
  p[0] = (uint8_t)(v >> 24);
  p[1] = (uint8_t)(v >> 16);
  p[2] = (uint8_t)(v >> 8);
  p[3] = (uint8_t)v;
}

static void sha256_compress(uint32_t state[8], const uint8_t block[64])
{
  uint32_t w[64];
  uint32_t a, b, c, d, e, f, g, h;
  size_t i = 0u;

  for (i = 0u; i < 16u; i++)
    w[i] = load_be32(block + (i * 4u));
  for (i = 16u; i < 64u; i++)
  {
    uint32_t s0 = rotr32(w[i - 15u], 7u) ^ rotr32(w[i - 15u], 18u) ^ (w[i - 15u] >> 3u);
    uint32_t s1 = rotr32(w[i - 2u], 17u) ^ rotr32(w[i - 2u], 19u) ^ (w[i - 2u] >> 10u);
    w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
  }

  a = state[0];
  b = state[1];
  c = state[2];
  d = state[3];
  e = state[4];
  f = state[5];
  g = state[6];
  h = state[7];

  for (i = 0u; i < 64u; i++)
  {
    uint32_t s1 = rotr32(e, 6u) ^ rotr32(e, 11u) ^ rotr32(e, 25u);
    uint32_t ch = (e & f) ^ ((~e) & g);
    uint32_t t1 = h + s1 + ch + k_sha256_k[i] + w[i];
    uint32_t s0 = rotr32(a, 2u) ^ rotr32(a, 13u) ^ rotr32(a, 22u);
    uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
    uint32_t t2 = s0 + maj;

    h = g;
    g = f;
    f = e;
    e = d + t1;
    d = c;
    c = b;
    b = a;
    a = t1 + t2;
  }

  state[0] += a;
  state[1] += b;
  state[2] += c;
  state[3] += d;
  state[4] += e;
  state[5] += f;
  state[6] += g;
  state[7] += h;
  crypto_wipe(w, sizeof(w));
}

static void sha256_init(af_sha256_ctx_st *ctx)
{
  ctx->h[0] = 0x6a09e667u;
  ctx->h[1] = 0xbb67ae85u;
  ctx->h[2] = 0x3c6ef372u;
  ctx->h[3] = 0xa54ff53au;
  ctx->h[4] = 0x510e527fu;
  ctx->h[5] = 0x9b05688cu;
  ctx->h[6] = 0x1f83d9abu;
  ctx->h[7] = 0x5be0cd19u;
  ctx->total_len = 0u;
  ctx->buf_len = 0u;
}

static void sha256_update(af_sha256_ctx_st *ctx, const uint8_t *data, size_t len)
{
  size_t off = 0u;
  if ((NULL == data) || (0u == len))
    return;
  ctx->total_len += (uint64_t)len;
  if (ctx->buf_len > 0u)
  {
    size_t take = 64u - ctx->buf_len;
    if (len < take)
      take = len;
    memcpy(ctx->buf + ctx->buf_len, data, take);
    ctx->buf_len += take;
    off += take;
    if (64u == ctx->buf_len)
    {
      sha256_compress(ctx->h, ctx->buf);
      ctx->buf_len = 0u;
    }
  }
  while ((len - off) >= 64u)
  {
    sha256_compress(ctx->h, data + off);
    off += 64u;
  }
  if (off < len)
  {
    ctx->buf_len = len - off;
    memcpy(ctx->buf, data + off, ctx->buf_len);
  }
}

static void sha256_final(af_sha256_ctx_st *ctx, uint8_t out[32])
{
  uint64_t bit_len = ctx->total_len * 8u;
  size_t i = 0u;

  ctx->buf[ctx->buf_len++] = 0x80u;
  if (ctx->buf_len > 56u)
  {
    memset(ctx->buf + ctx->buf_len, 0, 64u - ctx->buf_len);
    sha256_compress(ctx->h, ctx->buf);
    ctx->buf_len = 0u;
  }
  memset(ctx->buf + ctx->buf_len, 0, 56u - ctx->buf_len);
  for (i = 0u; i < 8u; i++)
    ctx->buf[56u + i] = (uint8_t)(bit_len >> (56u - (i * 8u)));
  sha256_compress(ctx->h, ctx->buf);
  for (i = 0u; i < 8u; i++)
    store_be32(out + (i * 4u), ctx->h[i]);
  crypto_wipe(ctx, sizeof(*ctx));
}

void af_mob_wipe(void *ptr, size_t len)
{
  if ((NULL != ptr) && (len > 0u))
    crypto_wipe(ptr, len);
}

void af_mob_sha256(const uint8_t *data, size_t len, uint8_t out[32])
{
  af_sha256_ctx_st ctx;
  sha256_init(&ctx);
  sha256_update(&ctx, data, len);
  sha256_final(&ctx, out);
}

void af_mob_hmac_sha256(const uint8_t *key, size_t key_len, const uint8_t *msg, size_t msg_len,
                        uint8_t out[32])
{
  uint8_t kblock[64];
  uint8_t ipad[64];
  uint8_t opad[64];
  uint8_t inner[32];
  af_sha256_ctx_st ctx;
  size_t i = 0u;

  memset(kblock, 0, sizeof(kblock));
  if ((NULL != key) && (key_len > 64u))
    af_mob_sha256(key, key_len, kblock);
  else if ((NULL != key) && (key_len > 0u))
    memcpy(kblock, key, key_len);

  for (i = 0u; i < 64u; i++)
  {
    ipad[i] = (uint8_t)(kblock[i] ^ 0x36u);
    opad[i] = (uint8_t)(kblock[i] ^ 0x5cu);
  }

  sha256_init(&ctx);
  sha256_update(&ctx, ipad, sizeof(ipad));
  sha256_update(&ctx, msg, msg_len);
  sha256_final(&ctx, inner);

  sha256_init(&ctx);
  sha256_update(&ctx, opad, sizeof(opad));
  sha256_update(&ctx, inner, sizeof(inner));
  sha256_final(&ctx, out);

  crypto_wipe(kblock, sizeof(kblock));
  crypto_wipe(ipad, sizeof(ipad));
  crypto_wipe(opad, sizeof(opad));
  crypto_wipe(inner, sizeof(inner));
}

int af_mob_hkdf_sha256(const uint8_t *ikm, size_t ikm_len, const uint8_t *salt, size_t salt_len,
                       const uint8_t *info, size_t info_len, uint8_t *okm, size_t okm_len)
{
  static const uint8_t k_zero_salt[32] = {0};
  uint8_t prk[32];
  uint8_t t_prev[32];
  uint8_t kblock[64];
  uint8_t ipad[64];
  uint8_t opad[64];
  size_t n_blocks = 0u;
  size_t off = 0u;
  size_t i = 0u;

  if ((NULL == okm) || (0u == okm_len) || (okm_len > (255u * 32u)))
    return AF_MOB_ERR_ARG;
  if ((NULL == ikm) && (ikm_len > 0u))
    return AF_MOB_ERR_ARG;
  if ((NULL == info) && (info_len > 0u))
    return AF_MOB_ERR_ARG;

  /* HKDF-Extract */
  if ((NULL == salt) || (0u == salt_len))
    af_mob_hmac_sha256(k_zero_salt, sizeof(k_zero_salt), ikm, ikm_len, prk);
  else
    af_mob_hmac_sha256(salt, salt_len, ikm, ikm_len, prk);

  /* Prepare HMAC pads once for HKDF-Expand */
  memset(kblock, 0, sizeof(kblock));
  memcpy(kblock, prk, 32u);
  for (i = 0u; i < 64u; i++)
  {
    ipad[i] = (uint8_t)(kblock[i] ^ 0x36u);
    opad[i] = (uint8_t)(kblock[i] ^ 0x5cu);
  }

  n_blocks = (okm_len + 31u) / 32u;
  for (i = 1u; i <= n_blocks; i++)
  {
    af_sha256_ctx_st ctx;
    uint8_t inner[32];
    uint8_t ctr = (uint8_t)i;
    size_t copy_len = okm_len - off;
    if (copy_len > 32u)
      copy_len = 32u;

    sha256_init(&ctx);
    sha256_update(&ctx, ipad, sizeof(ipad));
    if (i > 1u)
      sha256_update(&ctx, t_prev, sizeof(t_prev));
    if (info_len > 0u)
      sha256_update(&ctx, info, info_len);
    sha256_update(&ctx, &ctr, 1u);
    sha256_final(&ctx, inner);

    sha256_init(&ctx);
    sha256_update(&ctx, opad, sizeof(opad));
    sha256_update(&ctx, inner, sizeof(inner));
    sha256_final(&ctx, t_prev);

    memcpy(okm + off, t_prev, copy_len);
    off += copy_len;
    crypto_wipe(inner, sizeof(inner));
  }

  crypto_wipe(prk, sizeof(prk));
  crypto_wipe(t_prev, sizeof(t_prev));
  crypto_wipe(kblock, sizeof(kblock));
  crypto_wipe(ipad, sizeof(ipad));
  crypto_wipe(opad, sizeof(opad));
  return AF_MOB_OK;
}

int af_mob_derive_session_keys(const uint8_t master_key[32], const uint8_t sid_be8[8],
                               af_mob_session_keys_st *out_keys)
{
  static const char *const k_infos[5] = {AF_DP_HKDF_INFO_VID_AUTH, AF_DP_HKDF_INFO_IN_I2M,
                                         AF_DP_HKDF_INFO_CTL_M2I, AF_DP_HKDF_INFO_AUD_M2I,
                                         AF_DP_HKDF_INFO_AUD_I2M};
  uint8_t *dst[5];
  size_t i = 0u;

  if ((NULL == master_key) || (NULL == sid_be8) || (NULL == out_keys))
    return AF_MOB_ERR_ARG;

  dst[0] = out_keys->vid_auth;
  dst[1] = out_keys->in_i2m;
  dst[2] = out_keys->ctl_m2i;
  dst[3] = out_keys->aud_m2i;
  dst[4] = out_keys->aud_i2m;

  for (i = 0u; i < 5u; i++)
  {
    int rc = af_mob_hkdf_sha256(master_key, 32u, sid_be8, 8u, (const uint8_t *)k_infos[i],
                                strlen(k_infos[i]), dst[i], 32u);
    if (AF_MOB_OK != rc)
    {
      crypto_wipe(out_keys, sizeof(*out_keys));
      return rc;
    }
  }
  return AF_MOB_OK;
}

int af_mob_aead_encrypt(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *aad,
                        size_t aad_len, const uint8_t *pt, size_t pt_len, uint8_t *ct,
                        uint8_t tag[16])
{
  crypto_aead_ctx ctx;
  if ((NULL == key) || (NULL == nonce) || (NULL == tag))
    return AF_MOB_ERR_ARG;
  if ((pt_len > 0u) && ((NULL == pt) || (NULL == ct)))
    return AF_MOB_ERR_ARG;
  if ((aad_len > 0u) && (NULL == aad))
    return AF_MOB_ERR_ARG;

  crypto_aead_init_ietf(&ctx, key, nonce);
  crypto_aead_write(&ctx, ct, tag, aad, aad_len, pt, pt_len);
  crypto_wipe(&ctx, sizeof(ctx));
  return AF_MOB_OK;
}

int af_mob_aead_decrypt(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *aad,
                        size_t aad_len, const uint8_t *ct, size_t ct_len, const uint8_t tag[16],
                        uint8_t *pt)
{
  crypto_aead_ctx ctx;
  int rc = -1;

  if ((NULL == key) || (NULL == nonce) || (NULL == tag))
    return AF_MOB_ERR_ARG;
  if ((ct_len > 0u) && ((NULL == ct) || (NULL == pt)))
    return AF_MOB_ERR_ARG;
  if ((aad_len > 0u) && (NULL == aad))
    return AF_MOB_ERR_ARG;

  crypto_aead_init_ietf(&ctx, key, nonce);
  rc = crypto_aead_read(&ctx, pt, tag, aad, aad_len, ct, ct_len);
  crypto_wipe(&ctx, sizeof(ctx));
  if (0 != rc)
  {
    if ((NULL != pt) && (ct_len > 0u))
      crypto_wipe(pt, ct_len);
    return AF_MOB_ERR_AEAD;
  }
  return AF_MOB_OK;
}
