// OpenSSL EVP, xxHash
##define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <openssl/evp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "checksum.h"
#include "config.h"

#if defined(CSYNC_HAVE_XXHASH)
#include <xxhash.h>
#endif

#define CSYNC_HASH_IO_BUF_SIZE (64U * 1024U)

/*
 * 실제 해시 계산 상태를 들고 다니는 내부 구조체.
 * 파일을 한 번에 다 읽지 않고 조각(청크) 단위로 넣어가며 계산할 수 있게 해줍니다.
 * 어떤 해시 알고리즘(SHA-256 또는 XXHASH64)을 쓰느냐에 따라 필요한 상태 객체만 사용합니다.
 */
struct csync_hash_ctx {
    csync_hash_alg_t alg;
    EVP_MD_CTX *evp_ctx;        // OpenSSL SHA-256 계산용 컨텍스트
#if defined(CSYNC_HAVE_XXHASH)
    XXH64_state_t *xxh_state;   // 외부 xxHash 라이브러리 상태
#else
    uint64_t fnv_state;         // xxHash 라이브러리가 없을 때 쓰는 대체 해시(FNV-1a 64비트) 누적값
#endif
    int finalized;              // 최종 해시 값을 이미 뽑아냈는지 여부 (중복 마무리 방지)
};

// FNV-1a 64비트 해시의 초기 기준값(offset basis)을 반환
static uint64_t fnv1a_64_init(void) {
    return 14695981039346656037ULL;
}


// 데이터 조각(len 바이트)을 순회하며 FNV-1a 해시 값을 갱신
// 각 바이트를 기존 해시와 XOR 한 뒤, 소수(1099511628211)를 곱해 비트들을 고르게 섞는다.
static uint64_t fnv1a_64_update(uint64_t h, const uint8_t *data, size_t len) {
    for (size_t i = 0; i < len; i++) {
        h ^= (uint64_t)data[i];
        h *= 1099511628211ULL;
    }
    return h;
}


// 64비트 정수(uint64_t)를 빅엔디안(가장 큰 바이트가 앞쪽) 순서의 8바이트 배열로 변환
// 시스템의 바이트 순서(리틀/빅 엔디안)와 무관하게 일관된 바이트 배열을 만든다.
static void store_u64_be(uint8_t out[8], uint64_t val) {
    for (int i = 7; i >= 0; i--) {
        out[i] = (uint8_t)(val & 0xFFU);
        val >>= 8;
    }
}

// 해시 계산 컨텍스트를 새로 만들고 초기화
csync_hash_ctx_t *csync_hash_ctx_new(csync_hash_alg_t alg) {
    csync_hash_ctx_t *ctx = calloc(1, sizeof(*ctx));
    if (!ctx) {
        return NULL;
    }
    ctx->alg = alg;

	// 선택한 알고리즘에 맞는 엔진(OpenSSL EVP)을 준비
    if (alg == CSYNC_HASH_SHA256) {
        ctx->evp_ctx = EVP_MD_CTX_new();
        if (!ctx->evp_ctx) {
            free(ctx);
            return NULL;
        }
	// 선택한 알고리즘에 맞는 엔진(xxHash/FNV)을 준비
    } else if (alg == CSYNC_HASH_XXHASH64) {
// CSYNC_HAVE_XXSH 가 정의 되어야 사용 
#if defined(CSYNC_HAVE_XXHASH)
        ctx->xxh_state = XXH64_createState();
        if (!ctx->xxh_state) {
            free(ctx);
            return NULL;
        }
#endif
// 전부 아니라면 해시 컨텍스트 메모리 해제, NULL 반환
    } else {
        free(ctx);
        return NULL;
    }
	// csync_hash_reset()으로 처음 상태로, 실패시 메모리 해제
    if (csync_hash_reset(ctx) < 0) {
        csync_hash_ctx_free(ctx);
        return NULL;
    }

    return ctx;
}

// 할당된 해시 엔진 리소스와 컨텍스트 메모리 자체를 해제합니다.
void csync_hash_ctx_free(csync_hash_ctx_t *ctx) {
	// 컨텍스트가 없으면 그대로 끝
    if (!ctx) {
        return;
    }
	// OpenSSL EVP일 경우 해제
    if (ctx->evp_ctx) {
        EVP_MD_CTX_free(ctx->evp_ctx);
    }
// xxHASH/FNV 일 경우 해제
#if defined(CSYNC_HAVE_XXHASH)
    if (ctx->xxh_state) {
        XXH64_freeState(ctx->xxh_state);
    }
#endif
    free(ctx);
}

// 기존 컨텍스트를 재사용할 수 있도록 해시 계산 상태를 처음부터 다시 시작하게 초기화
// finalized 플래그를 0으로 되돌리고, 각 알고리즘의 초기 상태로 리셋
int csync_hash_reset(csync_hash_ctx_t *ctx) {
	// 컨텍스트가 없으면 그대로 끝
    if (!ctx) {
        return -1;
    }
	// finalized 플래그 0 전환
    ctx->finalized = 0;

	// OpenSSL EVP 일 경우
    if (ctx->alg == CSYNC_HASH_SHA256) {
        if (!ctx->evp_ctx) {
            return -1;
        }
        if (EVP_DigestInit_ex(ctx->evp_ctx, EVP_sha256(), NULL) != 1) {
            return -1;
        }
        return 0;
    }

	// xxHASH/FNV 일 경우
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

// 입력 데이터의 일부(data, len 바이트)를 현재 해시 계산에 반영
// 대용량 파일을 여러 번 나누어 읽을 때 이 함수를 반복 호출해 누적 계산
int csync_hash_update(csync_hash_ctx_t *ctx, const void *data, size_t len) {
	// 컨텍스트가 없거나 finalized가 참이라면 종료
    if (!ctx || ctx->finalized) {
        return -1;
    }
	// 크기가 0이어도 종료
    if (len == 0) {
        return 0;
    }
	// 데이터가 없어도 종료
    if (!data) {
        return -1;
    }

	// OpenSSL EVP일 경우
    if (ctx->alg == CSYNC_HASH_SHA256) {
        return (EVP_DigestUpdate(ctx->evp_ctx, data, len) == 1) ? 0 : -1;
    }

	// xxHASH/FNV일 경우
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

// 지금까지 누적된 데이터의 최종 해시(다이제스트)를 out_digest에 기록하고 길이를 반환
// SHA-256은 32바이트, XXHASH64(및 대체 FNV-1a 64비트)는 8바이트 결과를 생성
// 완료 후 finalized를 1로 표시해 잘못된 추가 업데이트를 빙지
int csync_hash_final(csync_hash_ctx_t *ctx,
                     uint8_t *out_digest,
                     size_t out_cap,
                     size_t *out_len) {
	// 컨텍스트가 없거나
	// 출력 다이제스트가 없거나
	// 길이가 0 이거나
	// finalized 값이 0 이라면(False)라면 -1 반환
    if (!ctx || !out_digest || !out_len || ctx->finalized) {
        return -1;
    }

	// OpenSSL EVP의 경우
    if (ctx->alg == CSYNC_HASH_SHA256) {
		// out_cap이 지정된 길이보다 짧다면 -1 반환
        if (out_cap < CSYNC_HASH_RAW_LEN) {
            return -1;
        }
		// md_len(길이) 초기화
        unsigned int md_len = 0;
		// 다이제스트를 만들고 길이를 받아온다. 실패시 -1 반환
        if (EVP_DigestFinal_ex(ctx->evp_ctx, out_digest, &md_len) != 1) {
            return -1;
        }
		// 받아온 길이를 밖으로 내보낸다
        *out_len = (size_t)md_len;
		// finalized 1로 변경
        ctx->finalized = 1;
        return 0;
    }

	// xxHASH/FNV 의 경우도 OpenSSL과 유사한 과정을 거친다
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

// 이미 메모리에 있는 연속된 버퍼(data, len)의 해시를 한 번에 계산하는 편의 함수.
// 내부적으로 컨텍스트 생성 -> 업데이트 -> 마무리 -> 해제를 순서대로 수행
int csync_hash_buffer(csync_hash_alg_t alg,
                      const void *data,
                      size_t len,
                      uint8_t *out_digest,
                      size_t out_cap,
                      size_t *out_len) {
	// 입력으로 받아온 알고리즘을 사용하는 컨텍스트 생성
    csync_hash_ctx_t *ctx = csync_hash_ctx_new(alg);
    if (!ctx) {
        return -1;
    }

	// 컨텍스트 업데이트. 실패하거나 최종 해시 계산에 실패하면 컨텍스트 해제, -1 반환
    if (csync_hash_update(ctx, data, len) < 0 ||
        csync_hash_final(ctx, out_digest, out_cap, out_len) < 0) {
        csync_hash_ctx_free(ctx);
        return -1;
    }

	// 작업 완료 후 컨텍스트 해제
    csync_hash_ctx_free(ctx);
    return 0;
}

// 파일 디스크립터(fd)에서 read() 시스템 콜로 64KB씩 읽어오며 해시를 계산하는 내부 함수
// 파일 크기가 작거나, 빈 파일이거나, mmap()을 쓸 수 없는 상황에서 안전하게 동작
// 시그널로 read()가 중단(EINTR)되면 실패 처리하지 않고 다시 읽기를 시도
static int hash_fd_with_read(csync_hash_alg_t alg,
                             int fd,
                             uint8_t *out_digest,
                             size_t out_cap,
                             size_t *out_len) {
	// 해시 컨텍스트 생성, 실패시 종료
    csync_hash_ctx_t *ctx = csync_hash_ctx_new(alg);
    if (!ctx) {
        return -1;
    }

	// 버퍼에 메모리 할당. 실패시 컨텍스트 해제 후 종료
    uint8_t *buf = malloc(CSYNC_HASH_IO_BUF_SIZE);
    if (!buf) {
        csync_hash_ctx_free(ctx);
        return -1;
    }

    int rc = -1;
    for (;;) {
		// 파일을 정해진 버퍼 크기만큼 읽어와
        ssize_t r = read(fd, buf, CSYNC_HASH_IO_BUF_SIZE);
		// 잘 읽어 왔다면
        if (r > 0) {
			// 해시 업데이트 후 이동
            if (csync_hash_update(ctx, buf, (size_t)r) < 0) {
                goto cleanup;
            }
        } else if (r == 0) {
            break; // 파일 끝(EOF) 도달
        } else if (errno == EINTR) {
            continue; // 시그널 인터럽트 시 재시도
        } else {
            perror("read(hash_fd)"); // 전부 아니라면 에러 출력 후 이동
            goto cleanup;
        }
    }

	// 최종 해시 계산 실행. 실패시 이동
    if (csync_hash_final(ctx, out_digest, out_cap, out_len) < 0) {
        goto cleanup;
    }

	// 해시 계산이 정상적으로 이루어졌음
    rc = 0;

cleanup:
	// 마무리 작업
    free(buf);
    csync_hash_ctx_free(ctx);
    return rc;
}

// 열린 파일 디스크립터(fd)의 해시를 계산하되, 파일 크기(file_size)가 임계값(mmap_threshold)
// 이상이면 mmap()으로 파일 내용을 프로세스 가상 메모리에 직접 매핑해 한 번에 계산
// 빈 파일(0바이트)이거나 임계값 미만이거나 mmap()이 실패하면 read() 방식으로 대체
// 계산 후에는 반드시 munmap()으로 매핑을 해제
int csync_hash_fd(csync_hash_alg_t alg,
                  int fd,
                  size_t file_size,
                  size_t mmap_threshold,
                  uint8_t *out_digest,
                  size_t out_cap,
                  size_t *out_len) {
	// 파일 디스크립터가 문제가 있거나
	// 다이제스트 결과에 이상이 있거나
	// 길이에 이상이 있어도 그대로 종료, -1 반환
    if (fd < 0 || !out_digest || !out_len) {
        return -1;
    }
	
	// 파일의 크기가 0이거나 mmap threshold보다 작다면
    if (file_size == 0 || file_size < mmap_threshold) {
		//파일을 그대로 해싱
        return hash_fd_with_read(alg, fd, out_digest, out_cap, out_len);
    }

	// 메모리 매핑
    void *mapped = mmap(NULL, file_size, PROT_READ, MAP_PRIVATE, fd, 0);
	// 매핑이 실패했다면 일단은 그대로 해싱
    if (mapped == MAP_FAILED) {
        return hash_fd_with_read(alg, fd, out_digest, out_cap, out_len);
    }

	// 버퍼를 해싱
    int rc = csync_hash_buffer(alg, mapped, file_size, out_digest, out_cap, out_len);
	// 메모리 매핑 해제
    if (munmap(mapped, file_size) < 0) {
        perror("munmap(hash_fd)");
        rc = -1;
    }
    return rc;
}

// 바이너리 해시 값(digest)을 사람이 읽거나 로그에 남기기 쉬운
// 소문자 16진수 문자열(예: "9f86d081...")로 변환하고 끝에 널 문자('\0')를 붙입니다.
// 1바이트는 16진수 2글자이므로 (digest_len * 2 + 1) 크기의 출력 버퍼가 필요합니다.
int csync_digest_to_hex(const uint8_t *digest,
                        size_t digest_len,
                        char *hex_out,
                        size_t hex_cap) {
	// 초기값 지정
    static const char hex_chars[] = "0123456789abcdef";

	// 다이제스트에 문지가 있거나
	// 16진수 출력문에 문제가 있거나
	// 상한선이 작다면 에러 출력 후 -1 반환
    if (!digest || !hex_out || hex_cap < (digest_len * 2U + 1U)) {
        return -1;
    }

	// 상, 하위 4비트에 대해 각각 연산
    for (size_t i = 0; i < digest_len; i++) {
        hex_out[i * 2U]     = hex_chars[(digest[i] >> 4) & 0x0FU];  // 상위 4비트
        hex_out[i * 2U + 1U] = hex_chars[digest[i] & 0x0FU];        // 하위 4비트
    }
	// 출력문 마지막에 NULL을 붙이고 반환
    hex_out[digest_len * 2U] = '\0';
    return 0;
}

// 두 해시 값(a, b)이 완전히 같은지 비교해 같으면 1(참), 다르면 0(거짓)을 반환합니다.
// 중간에 다른 바이트를 만나도 바로 return 하지 않고 끝까지 XOR 누적(diff |= ...)을 수행해,
// 비교에 걸리는 실행 시간이 해시 값의 일치 위치에 따라 달라지지 않도록 구성했습니다.
int csync_digest_equals(const uint8_t *a,
                        size_t a_len,
                        const uint8_t *b,
                        size_t b_len) {
	// 두 다이제스트 중 하나라도 문제가 있거나
	// 둘의 길이가 다르면 0을 반환
    if (!a || !b || a_len != b_len) {
        return 0;
    }

	// 차이를 기록할 변수
    uint8_t diff = 0;
	// 다이제스트 각 원소마다 비트단위 XOR 누적
    for (size_t i = 0; i < a_len; i++) {
        diff |= (uint8_t)(a[i] ^ b[i]);
    }
	// 차이 여부 반환
    return diff == 0;
}        
