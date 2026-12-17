// open, read, write, mmap, fchmod, utimensat
#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <stdarg.h>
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

// snprintf를 그냥 사용시 문자열 버퍼 크기를 넘어서는 문자열이 들어갈 위험이 있음
// 이를 걸러내는 안전한 snprintf의 선언
int csync_safe_snprintf(char *dst, size_t cap, const char *fmt, ...) {
	// 완성할 문자열이 없거나
	// 크기 제한이 0 이거나
	// 지정된 형식이 없다면
	// 에러 번호를 바꾸고 -1 반환
    if (!dst || cap == 0 || !fmt) {
        errno = EINVAL;
        return -1;
    }

	// 가변 인자들을 추적할 변수 선언
    va_list args;
	// 가변 인자들을 받아옴
    va_start(args, fmt);
	// dst에 문자열을 넣어주고
    int written = vsnprintf(dst, cap, fmt, args);
	// 가변 인자 추적 중단
    va_end(args);

	// 내용물을 넣는데 실패했다면
    if (written < 0) {
		// 아직 에러가 없다면
        if (errno == 0) {
            errno = EIO; // 에러 번호 변경
        }
		// 끝자리 NULL 삽입, -1 반환
        dst[0] = '\0';
        return -1;
    }

	// 내용물의 크기가 제한을 넘었다면
    if ((size_t)written >= cap) {
        errno = ENAMETOOLONG; // 에러 번호 변경, -1 반환
        return -1;
    }

	// 정상 종료
    return 0;
}

// safe_snprintf를 이용한 경로 결합
int csync_join_path(char *out, size_t out_cap, const char *base, const char *rel) {
	// base에 내용물이 비어있다면
    if (!base || base[0] == '\0') {
		// 상대 경로를 그대로 safe_snprintf에 넣음
        return csync_safe_snprintf(out, out_cap, "%s", rel ? rel : "");
    }
	// 이번에는 rel에 내용물이 비어있다면
    if (!rel || rel[0] == '\0') {
		// base를 그대로 safe_snprintf에 넣음
        return csync_safe_snprintf(out, out_cap, "%s", base);
    }

	// base의 길이를 얻어와
    size_t blen = strlen(base);
	// base의 끝자리가 '/' 라면
    if (base[blen - 1] == '/') {
		// rel과 그대로 합쳐 경로를 얻고
        return csync_safe_snprintf(out, out_cap, "%s%s", base, rel);
    }
	// 아니라면 사이에 '/'를 끼워 합쳐 경로를 얻는다
    return csync_safe_snprintf(out, out_cap, "%s/%s", base, rel);
}

// 경로와 접미사 결합(있는 그대로)
int csync_append_suffix(char *out, size_t out_cap, const char *src, const char *suffix) {
    return csync_safe_snprintf(out, out_cap, "%s%s",
                               src ? src : "",
                               suffix ? suffix : "");
}

// dst_path의 상위 디렉토리들을 순차적으로 생성하는 헬퍼
static int ensure_parent_dirs(const char *file_path) {
    // 파일 경로가 없거나, 끝자리가 NULL이 아니라면 에러 값 수정 후 종료
    if (!file_path || file_path[0] == '\0') {
        errno = EINVAL;
        return -1;
    }

    // 버퍼 선언, 버퍼에 경로를 입력
    char buf[CSYNC_MAX_PATH * 2];
    if (csync_safe_snprintf(buf, sizeof(buf), "%s", file_path) < 0) {
        return -1;
    }

    // 마지막 '/' 뒤의 파일명 부분을 잘라 부모 디렉토리 경로만 남김
    // 첫번째 '/' 위치를 찾아서, 없거나 그 자체로 경로가 끝이라면 0을 반환
    char *slash = strrchr(buf, '/');
    if (!slash || slash == buf) {
        return 0;
    }
    // 경로가 있다면 NULL로 설정
    *slash = '\0';

    // 버퍼 내 문자열을 순회하면서 
    for (char *p = buf + 1; *p != '\0'; ++p) {
        if (*p == '/') { // 슬래시라면
            *p = '\0'; // 해당 문자를 NULL로 변경
            // 버퍼에 있는 문자열을 가지고 권한 0755 를 부여한 디렉터리를 만들고 
            // 이미 있다는 에러가 뜨지 않는다면 다시 해당 문자를 슬래시로 전환
            if (mkdir(buf, 0755) < 0 && errno != EEXIST) {
                return -1; // 둘 중 하나라도 문제가 발생한다면 -1 반환
            }
            *p = '/';
        }
    }

    // 버퍼 내 문자열 순회를 마치고
    // 다시 디렉터리를 만들고
    // 이미 있다는 에러가 뜨지 않는다면 그대로 종료
    if (mkdir(buf, 0755) < 0 && errno != EEXIST) {
        return -1; // 둘 중 하나라도 문제가 발생한다면 -1 반환
    }
    return 0;
}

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

	// 기록을 작성할 임시 경로 변수 선언
    char tmp_path[CSYNC_MAX_PATH];
	// 임시 파일에 기록 작성
    int n = snprintf(tmp_path, sizeof(tmp_path), "%s.csync.tmp.%ld",
                     dst_path, (long)getpid());
	// 실패했거나, 기록 양이 너무 많다면 에러 출력 후 -1 반환
    if (n < 0 || (size_t)n >= sizeof(tmp_path)) {
        errno = ENAMETOOLONG;
        return -1;
    }

	// 임시 파일 저장 경로, tmp_cap이 정상이라면 출력
    if (tmp_path_out && tmp_cap > 0) {
        snprintf(tmp_path_out, tmp_cap, "%s", tmp_path);
    }

	// 출발 파일을 읽기 전용으로 연다
    int src_fd = open(src_path, O_RDONLY);
    if (src_fd < 0) {
        perror("open(src)");
        return -1;
    }

    // 원본 파일 체크섬 계산 (csync_hash_fd 내부에서 threshold 이상 시 mmap 활용)
	// 요약 내용, 그 길이, mmap threshold 변수 선언, 초기화
    uint8_t src_digest[CSYNC_MAX_DIGEST_LEN];
    size_t src_digest_len = 0;
    size_t threshold = (cfg->mmap_threshold > 0) ? cfg->mmap_threshold : CSYNC_MMAP_THRESHOLD;

	// 파일 디스크립터 해싱, 실패시 에러 출력
    if (csync_hash_fd(cfg->hash_alg, src_fd, (size_t)meta->size, threshold,
                      src_digest, sizeof(src_digest), &src_digest_len) < 0) {
        fprintf(stderr, "[fs_ops] failed to hash source: %s\n", src_path);
        close(src_fd);
        return -1;
    }

	// 출발 파일 디스크립터 위치 지정. 실패시 파일을 닫고 -1 반환
    if (lseek(src_fd, 0, SEEK_SET) < 0) {
        perror("lseek(src)");
        close(src_fd);
        return -1;
    }

    // 부모 디렉터리의 존재를 보장
    if (ensure_parent_dirs(dst_path) < 0) {
        perror("ensure_parent_dirs");
        close(src_fd);
        return -1;
    }

	// 임시 파일 생성을 위한 모드 설정 후 파일 생성. 
	// 실패시 출발 파일을 닫고 에러 출력 후 -1 반환
    mode_t create_mode = (meta->mode & 07777) ? (meta->mode & 07777) : 0644;
    int tmp_fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, create_mode);
    if (tmp_fd < 0) {
        perror("open(tmp)");
        close(src_fd);
        return -1;
    }

	// 해싱 컨텍스트를 받아옴. 
	// 실패시 앞에서 연 것 전부 닫고 에러 출력 후 -1 반환 
    csync_hash_ctx_t *hctx = csync_hash_ctx_new(cfg->hash_alg);
    if (!hctx) {
        close(tmp_fd);
        close(src_fd);
        unlink(tmp_path);
        return -1;
    }

	// 청크 크기의 메모리 버퍼에 할당.
	// 실패시 앞에서 연 것 전부 닫고 에러 출력 후 -1 반환
    uint8_t *buf = malloc(CSYNC_CHUNK_SIZE);
    if (!buf) {
        csync_hash_ctx_free(hctx);
        close(tmp_fd);
        close(src_fd);
        unlink(tmp_path);
        return -1;
    }

	// 전부 성공시 이후 진행
    int rc = -1;
    for (;;) {
		// 청크 크기만큼 파일을 버퍼에 불러와
        ssize_t r = read(src_fd, buf, CSYNC_CHUNK_SIZE);
		// 잘 불러 왔다면
        if (r > 0) {
			// 버퍼의 내용을 임시 파일에 작성. 실패시 fail로 이동
            if (write_all(tmp_fd, buf, (size_t)r) < 0) {
                perror("write(tmp)");
                goto fail;
            }
			// 해시값 업데이트. 실패시 fail로 이동 
            if (csync_hash_update(hctx, buf, (size_t)r) < 0) {
                fprintf(stderr, "[fs_ops] hash update failed\n");
                goto fail;
            }
		// EOF라면 루프 탈출
        } else if (r == 0) {
            break;
		// 시그널 핸들러에 의해 정지되었다면 루프 계속 진행
        } else if (errno == EINTR) {
            continue;
		// 다 아니라면 에러 출력, fail로 이동
        } else {
            perror("read(src)");
            goto fail;
        }
    }

	// 요약 내용 변수, 길이 변수 선언
    uint8_t written_digest[CSYNC_MAX_DIGEST_LEN];
    size_t written_digest_len = 0;
	// 마지막으로 해싱. 실패시 fail로 이동
    if (csync_hash_final(hctx, written_digest, sizeof(written_digest), &written_digest_len) < 0) {
        fprintf(stderr, "[fs_ops] hash final failed\n");
        goto fail;
    }

    // 무결성 검증: 원본 다이제스트와 복사본 다이제스트 대조
    if (!csync_digest_equals(src_digest, src_digest_len,
                             written_digest, written_digest_len)) {
        fprintf(stderr, "[fs_ops] integrity mismatch for %s\n", src_path);
        errno = EIO;
        goto fail;
    }

	// 임시 파일 강제 기록. 실패시 fail로 이동 
    if (fsync(tmp_fd) < 0) {
        perror("fsync(tmp)");
        goto fail;
    }

	// 임시 파일을 닫음. 실패시 fail로 이동
    if (close(tmp_fd) < 0) {
        tmp_fd = -1;
        perror("close(tmp)");
        goto fail;
    }
	// 임시 파일 파일 디스크립터 설정
    tmp_fd = -1;

    // 검증 통과 후 대상 파일로 원자적 교체. 실패시 fail로 이동
    if (rename(tmp_path, dst_path) < 0) {
        perror("rename(tmp -> dst)");
        goto fail;
    }

	// 출력 다이제스트에 작성된 다이제스트 복사
    memcpy(out_digest, written_digest, written_digest_len);
    *out_digest_len = written_digest_len;
    rc = 0;
	// 정상 작업 완료. cleanup으로 이동
    goto cleanup;

fail:
	// 임시 경로 링크 해제
    unlink(tmp_path);

cleanup:
	// 마무리. 버퍼 비우고 해시 컨텍스트 해제.
	// 파일 디스크립터 전부 닫기
    free(buf);
    csync_hash_ctx_free(hctx);
    if (tmp_fd >= 0) {
        close(tmp_fd);
    }
    close(src_fd);
    return rc;
}
