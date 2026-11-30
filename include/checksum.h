// Hash(SHA-256 or xxHash) abstraction interface

#ifndef CSYNC_CHECKSUM_H
#define CSYNC_CHECKSUM_H

#include <stddef.h>
#include <stdint.h>
#include "config.h"

// 알고리즘 별 최대 다이제스트 길이(32 byte)
#define CSYNC_MAX_DIGEST_LEN 32U

// 스트리밍 해시 컨텍스트
// 버퍼, 파일 청크 단위 누적 계산에 사용
typedef struct csync_hash_ctx csync_hash_ctx_t;

// 컨텍스트 생성
csync_hash_ctx_t *csync_hash_ctx_new(csync_hash_alg_t alg);
// 컨텍스트 해제
void csync_hash_ctx_free(csync_hash_ctx_t *ctx);
// 컨텍스트 초기화
int csync_hash_reset(csync_hash_ctx_t *ctx);

// 데이터 청크 업데이트
int csync_hash_update(csync_hash_ctx_t *ctx, const void *data, size_t len);
// 최종 다이제스트 추출
int csync_hash_final(csync_hash_ctx_t *ctx, uint8_t *out_digest, size_t out_cap, size_t *out_len);

// 단일 버퍼 직접 계산 헬퍼
int csync_hash_buffer(csync_hash_alg_t alg,
			const void *data,
			size_t len,
			uint8_t *out_digest,
			size_t out_cap,
			size_t *out_len);

// 파일 디스크립터 직접 계산 헬퍼
int csync_hash_fd(csync_hash_alg_t alg,
			int fd,
			size_t file_size,
			size_t mmap_threshold,
			uint8_t *out_digest,
			size_t out_cap,
			size_t *out_len);

// 다이제스트 -> 문자열(16진수)
int csync_digest_to_hec(const uint8_t *digest,
			size_t digest_len,
			char *hex_out,
			size_t hex_cap);

// 다이제스트 비교
int csync_digest_equals(const uint8_t *a,
	       		size_t a_len,
			const uint8_t *b,
			size_t b_len);

#endif
