// OpenSSL EVP, xxHash
#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <openssl/evp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "checksum.h"
#include "config.h"

// 선택적 xxHash 지원: 빌드 시 -DCSYNC_HAVE_XXHASH -lxxhash 사용 가능
#if defined(CSYNC_HAVE_XXHASH)
#include <xxhash.h>
#endif

#define CSYNC_HASH_IO_BUF_SIZE (64U * 1024U)

// 해싱 컨텍스트 구조체
struct csync_hash_ctx {
	// 알고리즘
    csync_hash_alg_t alg;
	// OpenSSL 내부 선언된 구조체 타입 변수
    EVP_MD_CTX *evp_ctx;
	// xxHash 사용시 쓸 구조체 변수
#if defined(CSYNC_HAVE_XXHASH)
    XXH64_state_t *xxh_state;
	// 아니라면 다른 것을 선언
#else
    uint64_t fnv_state;
#endif
	// 해싱 연산 마무리 여부
    int finalized;
};

// 매직 넘버 반환(초기값)
static uint64_t fnv1a_64_init(void) {
    return 14695981039346656037ULL;
}

// 매직 넘버 연산
static uint64_t fnv1a_64_update(uint64_t h, const uint8_t *data, size_t len) {
    for (size_t i = 0; i < len; i++) {
        h ^= (uint64_t)data[i];
        h *= 1099511628211ULL;
    }
    return h;
}

// 
static void store_u64_be(uint8_t out[8], uint64_t val) {
    for (int i = 7; i >= 0; i--) {
        out[i] = (uint8_t)(val & 0xFFU);
        val >>= 8;
    }
}

csync_hash_ctx_t *csync_hash_ctx_new(csync_hash_alg_t alg) {
    csync_hash_ctx_t *ctx = calloc(1, sizeof(*ctx));
    if (!ctx) {
        return NULL;
    }
    ctx->alg = alg;

    if (alg == CSYNC_HASH_SHA256) {
        ctx->evp_ctx = EVP_MD_CTX_new();
        if (!ctx->evp_ctx) {
            free(ctx);
            return NULL;
        }
    } else if (alg == CSYNC_HASH_XXHASH64) {
#if defined(CSYNC_HAVE_XXHASH)
        ctx->xxh_state = XXH64_createState();
        if (!ctx->xxh_state) {
            free(ctx);
            return NULL;
        }
#endif
    } else {
        free(ctx);
        return NULL;
    }

    if (csync_hash_reset(ctx) < 0) {
        csync_hash_ctx_free(ctx);
        return NULL;
    }

    return ctx;
}

void csync_hash_ctx_free(csync_hash_ctx_t *ctx) {
    if (!ctx) {
        return;
    }
    if (ctx->evp_ctx) {
        EVP_MD_CTX_free(ctx->evp_ctx);
    }
#if defined(CSYNC_HAVE_XXHASH)
    if (ctx->xxh_state) {
        XXH64_freeState(ctx->xxh_state);
    }
#endif
    free(ctx);
}

int csync_hash_reset(csync_hash_ctx_t *ctx) {
    if (!ctx) {
        return -1;
    }
    ctx->finalized = 0;

    if (ctx->alg == CSYNC_HASH_SHA256) {
        if (!ctx->evp_ctx) {
            return -1;
        }
        if (EVP_DigestInit_ex(ctx->evp_ctx, EVP_sha256(), NULL) != 1) {
            return -1;
        }
        return 0;
    }

    if (ctx->alg == CSYNC_HASH_XXHASH64) {
#if defined(CSYNC_HAVE_XXHASH)
        if (!ctx->xxh_state || XXH64_reset(ctx->xxh_state, 0ULL) == XXH_ERROR) {
            return -1;
        }
#else
        ctx->fnv_state = fnv1a_64_init();
#endif
        return 0;
    }

    return -1;
}

int csync_hash_update(csync_hash_ctx_t *ctx, const void *data, size_t len) {
    if (!ctx || ctx->finalized) {
        return -1;
    }
    if (len == 0) {
        return 0;
    }
    if (!data) {
        return -1;
    }

    if (ctx->alg == CSYNC_HASH_SHA256) {
        return (EVP_DigestUpdate(ctx->evp_ctx, data, len) == 1) ? 0 : -1;
    }

    if (ctx->alg == CSYNC_HASH_XXHASH64) {
#if defined(CSYNC_HAVE_XXHASH)
        return (XXH64_update(ctx->xxh_state, data, len) != XXH_ERROR) ? 0 : -1;
#else
        ctx->fnv_state = fnv1a_64_update(ctx->fnv_state, (const uint8_t *)data, len);
        return 0;
#endif
    }

    return -1;
}

int csync_hash_final(csync_hash_ctx_t *ctx,
                     uint8_t *out_digest,
                     size_t out_cap,
                     size_t *out_len) {
    if (!ctx || !out_digest || !out_len || ctx->finalized) {
        return -1;
    }

    if (ctx->alg == CSYNC_HASH_SHA256) {
        if (out_cap < CSYNC_HASH_RAW_LEN) {
            return -1;
        }
        unsigned int md_len = 0;
        if (EVP_DigestFinal_ex(ctx->evp_ctx, out_digest, &md_len) != 1) {
            return -1;
        }
        *out_len = (size_t)md_len;
        ctx->finalized = 1;
        return 0;
    }

    if (ctx->alg == CSYNC_HASH_XXHASH64) {
        if (out_cap < 8U) {
            return -1;
        }
#if defined(CSYNC_HAVE_XXHASH)
        uint64_t h = XXH64_digest(ctx->xxh_state);
#else
        uint64_t h = ctx->fnv_state;
#endif
        store_u64_be(out_digest, h);
        *out_len = 8U;
        ctx->finalized = 1;
        return 0;
    }

    return -1;
}

int csync_hash_buffer(csync_hash_alg_t alg,
                      const void *data,
                      size_t len,
                      uint8_t *out_digest,
                      size_t out_cap,
                      size_t *out_len) {
    csync_hash_ctx_t *ctx = csync_hash_ctx_new(alg);
    if (!ctx) {
        return -1;
    }

    if (csync_hash_update(ctx, data, len) < 0 ||
        csync_hash_final(ctx, out_digest, out_cap, out_len) < 0) {
        csync_hash_ctx_free(ctx);
        return -1;
    }

    csync_hash_ctx_free(ctx);
    return 0;
}

static int hash_fd_with_read(csync_hash_alg_t alg,
                             int fd,
                             uint8_t *out_digest,
                             size_t out_cap,
                             size_t *out_len) {
    csync_hash_ctx_t *ctx = csync_hash_ctx_new(alg);
    if (!ctx) {
        return -1;
    }

    uint8_t *buf = malloc(CSYNC_HASH_IO_BUF_SIZE);
    if (!buf) {
        csync_hash_ctx_free(ctx);
        return -1;
    }

    int rc = -1;
    for (;;) {
        ssize_t r = read(fd, buf, CSYNC_HASH_IO_BUF_SIZE);
        if (r > 0) {
            if (csync_hash_update(ctx, buf, (size_t)r) < 0) {
                goto cleanup;
            }
        } else if (r == 0) {
            break;
        } else if (errno == EINTR) {
            continue;
        } else {
            perror("read(hash_fd)");
            goto cleanup;
        }
    }

    if (csync_hash_final(ctx, out_digest, out_cap, out_len) < 0) {
        goto cleanup;
    }

    rc = 0;

cleanup:
    free(buf);
    csync_hash_ctx_free(ctx);
    return rc;
}

int csync_hash_fd(csync_hash_alg_t alg,
                  int fd,
                  size_t file_size,
                  size_t mmap_threshold,
                  uint8_t *out_digest,
                  size_t out_cap,
                  size_t *out_len) {
    if (fd < 0 || !out_digest || !out_len) {
        return -1;
    }

    /* 빈 파일이거나 임계값 미만, 혹은 mmap 불가 시 read() 스트리밍으로 처리 */
    if (file_size == 0 || file_size < mmap_threshold) {
        return hash_fd_with_read(alg, fd, out_digest, out_cap, out_len);
    }

    void *mapped = mmap(NULL, file_size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (mapped == MAP_FAILED) {
        /* 특수 파일이나 mmap 제한 환경에서는 read()로 안전 폴백 */
        return hash_fd_with_read(alg, fd, out_digest, out_cap, out_len);
    }

    int rc = csync_hash_buffer(alg, mapped, file_size, out_digest, out_cap, out_len);
    if (munmap(mapped, file_size) < 0) {
        perror("munmap(hash_fd)");
        rc = -1;
    }
    return rc;
}

int csync_digest_to_hex(const uint8_t *digest,
                        size_t digest_len,
                        char *hex_out,
                        size_t hex_cap) {
    static const char hex_chars[] = "0123456789abcdef";

    if (!digest || !hex_out || hex_cap < (digest_len * 2U + 1U)) {
        return -1;
    }

    for (size_t i = 0; i < digest_len; i++) {
        hex_out[i * 2U]     = hex_chars[(digest[i] >> 4) & 0x0FU];
        hex_out[i * 2U + 1U] = hex_chars[digest[i] & 0x0FU];
    }
    hex_out[digest_len * 2U] = '\0';
    return 0;
}

int csync_digest_equals(const uint8_t *a,
                        size_t a_len,
                        const uint8_t *b,
                        size_t b_len) {
    if (!a || !b || a_len != b_len) {
        return 0;
    }

    uint8_t diff = 0;
    for (size_t i = 0; i < a_len; i++) {
        diff |= (uint8_t)(a[i] ^ b[i]);
    }
    return diff == 0;
}
