// open, read, write, mmap, fchmod, utimensat
#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "checksum.h"
#include "config.h"
#include "sync_job.h"

// 버퍼에 있는 내용을 파일에 작성
static int write_all(int fd, const void *buf, size_t len) {
	// 버퍼의 내용을 가져옴
    const uint8_t *p = (const uint8_t *)buf;
	// offset 초기환
    size_t off = 0;

	// offset이 파일의 크기보다 작은 동안
    while (off < len) {
		// 버퍼의 내용을 파일에 작성
        ssize_t w = write(fd, p + off, len - off);
		// 파일이 정상적으로 작성되었다면
        if (w > 0) {
			// offset 증가
            off += (size_t)w;
		// 파일 작성에 문제가 생기고 시그널 핸들러에 의해 중단되었다면
        } else if (w < 0 && errno == EINTR) {
            continue; // 루프 진행
        } else {
		// 다 아니라면 -1 반환
            return -1;
        }
    }
	// 정상 종료 0 반환
    return 0;
}

// 파일의 속성 동기화
int csync_apply_attrs(const char *path,
                      const csync_file_meta_t *meta,
                      const csync_config_t *cfg) {
    // 파일 경로, 메타데이터 구조체, 설정 구조체 중
	// 하나라도 문제가 있다면 -1 반환
    if (!path || !meta || !cfg) {
        return -1;
    }

    // 심볼릭 링크 자체의 속성을 건드리지 않도록 방어
    if (meta->entry_type == CSYNC_ENTRY_SYMLINK) {
        return 0;
    }

	// 보존 모드라면
    if (cfg->preserve_mode) {
		// 모드 변경(07777), 실패시 에러 출력 후 반환
        if (chmod(path, meta->mode & 07777) < 0) {
            if (errno != EPERM && errno != EACCES) {
                perror("chmod");
                return -1;
            }
        }
    }

	// 시간을 보존해야 한다면
    if (cfg->preserve_times) {
		// 시간 구조체 변수 선언
        struct timespec times[2];
		// 채우기
        times[0].tv_sec = 0;
        times[0].tv_nsec = UTIME_OMIT; // atime은 유지
        times[1] = meta->mtime;        // mtime은 원본과 동일하게 맞춤

		// 접근 시간, 수정 시간 설정. 실패시 원인에 따른 에러 출력
        if (utimensat(AT_FDCWD, path, times, AT_SYMLINK_NOFOLLOW) < 0) {
            if (errno != EPERM && errno != EACCES) {
                perror("utimensat");
                return -1;
            }
        }
    }

    return 0;
}

// 파일의 원자적 복사
int csync_copy_file_atomic(const csync_config_t *cfg,
                           const csync_file_meta_t *src_full,
                           const csync_file_meta_t *dst_full,
                           const csync_file_meta_t *meta,
                           char *tmp_path_out,
                           size_t tmp_cap,
                           uint8_t *out_digest,
                           size_t *out_digest_len) {
	// 완전 경로 void 타입으로 캐스팅
    (void)dst_full;

	// 설정 구조체, 출발 경로, 메타데이터 구조체, 요약 내용, 요약 길이
	// 이 중 하나라도 비정상이면 -1 반환
    if (!cfg || !src_full || !meta || !out_digest || !out_digest_len) {
        return -1;
    }

	// 출발 경로를 출발 경로의 전체 경로의 상대 경로로 지정
    const char *src_path = src_full->rel_path;
	// 목표 경로가 존재한다면 상대 경로로 지정하고 아니면 NULL로 설정
    const char *dst_path = dst_full ? dst_full->rel_path : NULL;
	// 둘 중 하나라도 문제가 있다면 -1 반환
    if (!dst_path || dst_path[0] == '\0') {
        return -1;
    }

	// 
    char tmp_path[CSYNC_MAX_PATH];
    int n = snprintf(tmp_path, sizeof(tmp_path), "%s.csync.tmp.%ld",
                     dst_path, (long)getpid());
    if (n < 0 || (size_t)n >= sizeof(tmp_path)) {
        errno = ENAMETOOLONG;
        return -1;
    }

    if (tmp_path_out && tmp_cap > 0) {
        snprintf(tmp_path_out, tmp_cap, "%s", tmp_path);
    }

    int src_fd = open(src_path, O_RDONLY);
    if (src_fd < 0) {
        perror("open(src)");
        return -1;
    }

    /* 원본 파일 체크섬 계산 (csync_hash_fd 내부에서 threshold 이상 시 mmap 활용) */
    uint8_t src_digest[CSYNC_MAX_DIGEST_LEN];
    size_t src_digest_len = 0;
    size_t threshold = (cfg->mmap_threshold > 0) ? cfg->mmap_threshold : CSYNC_MMAP_THRESHOLD;

    if (csync_hash_fd(cfg->hash_alg, src_fd, (size_t)meta->size, threshold,
                      src_digest, sizeof(src_digest), &src_digest_len) < 0) {
        fprintf(stderr, "[fs_ops] failed to hash source: %s\n", src_path);
        close(src_fd);
        return -1;
    }

    if (lseek(src_fd, 0, SEEK_SET) < 0) {
        perror("lseek(src)");
        close(src_fd);
        return -1;
    }

    mode_t create_mode = (meta->mode & 07777) ? (meta->mode & 07777) : 0644;
    int tmp_fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, create_mode);
    if (tmp_fd < 0) {
        perror("open(tmp)");
        close(src_fd);
        return -1;
    }

    csync_hash_ctx_t *hctx = csync_hash_ctx_new(cfg->hash_alg);
    if (!hctx) {
        close(tmp_fd);
        close(src_fd);
        unlink(tmp_path);
        return -1;
    }

    uint8_t *buf = malloc(CSYNC_CHUNK_SIZE);
    if (!buf) {
        csync_hash_ctx_free(hctx);
        close(tmp_fd);
        close(src_fd);
        unlink(tmp_path);
        return -1;
    }

    int rc = -1;
    for (;;) {
        ssize_t r = read(src_fd, buf, CSYNC_CHUNK_SIZE);
        if (r > 0) {
            if (write_all(tmp_fd, buf, (size_t)r) < 0) {
                perror("write(tmp)");
                goto fail;
            }
            if (csync_hash_update(hctx, buf, (size_t)r) < 0) {
                fprintf(stderr, "[fs_ops] hash update failed\n");
                goto fail;
            }
        } else if (r == 0) {
            break;
        } else if (errno == EINTR) {
            continue;
        } else {
            perror("read(src)");
            goto fail;
        }
    }

    uint8_t written_digest[CSYNC_MAX_DIGEST_LEN];
    size_t written_digest_len = 0;
    if (csync_hash_final(hctx, written_digest, sizeof(written_digest), &written_digest_len) < 0) {
        fprintf(stderr, "[fs_ops] hash final failed\n");
        goto fail;
    }

    /* 무결성 검증: 원본 다이제스트와 복사본 다이제스트 대조 */
    if (!csync_digest_equals(src_digest, src_digest_len,
                             written_digest, written_digest_len)) {
        fprintf(stderr, "[fs_ops] integrity mismatch for %s\n", src_path);
        errno = EIO;
        goto fail;
    }

    if (fsync(tmp_fd) < 0) {
        perror("fsync(tmp)");
        goto fail;
    }

    if (close(tmp_fd) < 0) {
        tmp_fd = -1;
        perror("close(tmp)");
        goto fail;
    }
    tmp_fd = -1;

    /* 검증 통과 후 대상 파일로 원자적 교체 */
    if (rename(tmp_path, dst_path) < 0) {
        perror("rename(tmp -> dst)");
        goto fail;
    }

    memcpy(out_digest, written_digest, written_digest_len);
    *out_digest_len = written_digest_len;
    rc = 0;
    goto cleanup;

fail:
    unlink(tmp_path);

cleanup:
    free(buf);
    csync_hash_ctx_free(hctx);
    if (tmp_fd >= 0) {
        close(tmp_fd);
    }
    close(src_fd);
    return rc;
}
