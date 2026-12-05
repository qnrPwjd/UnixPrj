// worker process, pthread pool
#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <mqueue.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "checksum.h"
#include "config.h"
#include "ipc.h"
#include "sync_job.h"

// 작업 풀 구조체
typedef struct {
	// 설정 구조체(config.h)
    const csync_config_t *cfg;
	// 프로세스간 통신 구조체
    csync_ipc_ctx_t *ipc;
	// 작업자 아이디
    int worker_id;
	// 쓰레드 개수
    int thread_count;
	// 뮤텍스
    pthread_mutex_t mq_mtx;
	// 작업자 종료 여부
    volatile int shutdown;
} worker_pool_ctx_t;

// 이후 fs_ops.c에서 구현할 헬퍼 선언
// 파일의 속성을 동기화
int csync_apply_attrs(const char *path, const csync_file_meta_t *meta,
                      const csync_config_t *cfg);
// 파일을 원자적 복사
int csync_copy_file_atomic(const csync_config_t *cfg,
                           const csync_file_meta_t *src_full,
                           const csync_file_meta_t *dst_full,
                           const csync_file_meta_t *meta,
                           char *tmp_path_out,
                           size_t tmp_cap,
                           uint8_t *out_digest,
                           size_t *out_digest_len);

// 기록 이벤트 발생시키기
static void emit_journal_event(csync_ipc_ctx_t *ipc,
                               const csync_mq_job_msg_t *job,
                               csync_node_state_t state,
                               int err_code,
                               const char *tmp_path,
                               const char *detail) {
	// ipc가 잘못되었거나 작업자-> 기록 파이프에 문제가 있다면 종료
    if (!ipc || ipc->worker_to_journal_pipe[1] < 0) {
        return;
    }

	// 기록 이벤트 구조체 생성
    csync_journal_event_t ev;
	// 초기화(지우기)
    memset(&ev, 0, sizeof(ev));
	// 기록 이벤트 구조체 초기화
    ev.job_id = job->job_id;
    ev.tree_node_idx = job->tree_node_idx;
    ev.result_state = state;
    ev.err_code = err_code;
	// 출발 엔트리 상대 경로 출력
    snprintf(ev.rel_path, sizeof(ev.rel_path), "%s", job->src_meta.rel_path);
	// 기록을 작성할 임시 경로가 있다면 출력
    if (tmp_path) {
        snprintf(ev.tmp_path, sizeof(ev.tmp_path), "%s", tmp_path);
    }
	// 기록 이벤트 내 세부 사항이 있다면 출력
    if (detail) {
        snprintf(ev.detail, sizeof(ev.detail), "%s", detail);
    }

	// offset
    size_t off = 0;
	// 버퍼에 기록 이벤트 구조체 연결
    const uint8_t *buf = (const uint8_t *)&ev;
	// 현재 offset보다 지금 기록 이벤트 구조체 크기보다 큰 동안
    while (off < sizeof(ev)) {
		// 작업자-> 기록 파이프에 버퍼 + offset 부터 기록
        ssize_t w = write(ipc->worker_to_journal_pipe[1], buf + off, sizeof(ev) - off);
		// 처음 기록이 정상적으로 되었거나 이미 기록이 있다면
        if (w > 0) {
			// offset 증가
            off += (size_t)w;
		// 기록에 문제가 있었고 시그널 핸들러에 의해 중단되었다면
        } else if (w < 0 && errno == EINTR) {
            continue; // 루프 진행
		// 둘 다 아니라면 루프 탈출
        } else {
            break;
        }
    }
}

// 공유 메모리상의 진행도 갱신
static void update_shm_progress(csync_ipc_ctx_t *ipc,
                                uint32_t node_idx,
                                csync_node_state_t state,
                                uint64_t bytes_done,
                                const char *tmp_path,
                                int err_code) {
	// 프로세스간 통신이 비정상 혹은 공유 메모리가 비정상 혹은 세마포어가 비정상이라면
    if (!ipc || !ipc->shm || !ipc->sem) {
        return; // 함수 이탈
    }
	// 세마포어를 받아와서
    if (sem_wait(ipc->sem) == 0) {
		// 노드의 인덱스가 공유 메모리의 노드 수보다 작다면
        if (node_idx < ipc->shm->node_count) {
			// 공유 메모리상에서 현재 노드 상태 갱신
            ipc->shm->nodes[node_idx].state = state;
			// 마지막 에러 코드 갱신
            ipc->shm->nodes[node_idx].last_errno = err_code;
			// 임시 경로가 정상이거나 존재한다면
            if (tmp_path) {
				// 임시 경로 출력
                snprintf(ipc->shm->nodes[node_idx].tmp_path,
                         sizeof(ipc->shm->nodes[node_idx].tmp_path),
                         "%s", tmp_path);
            }
        }
		// 노드에 대한 작업이 완료된 상태라면
        if (state == CSYNC_NODE_DONE) {
			// 완료된 작업 수를 올리고, 동기화된 바이트 크기를 올린다
            ipc->shm->done_jobs++;
            ipc->shm->synced_bytes += bytes_done;
		// 작업이 충돌이 난 상태라면
        } else if (state == CSYNC_NODE_CONFLICT) {
			// 작업 충돌 횟수를 올린다
            ipc->shm->conflict_count++;
		// 작업이 실패했다면
        } else if (state == CSYNC_NODE_FAILED) {
			// 에러 횟수 증가
            ipc->shm->error_count++;
        }
		// 세마포어 반환
        sem_post(ipc->sem);
    }
}

// 메세지 큐에서 작업을 받아와 수행
static void process_single_job(worker_pool_ctx_t *pool, const csync_mq_job_msg_t *job) {
	// 완전한 출발 경로
    char src_full[CSYNC_MAX_PATH * 2];
	// 완전한 목표 경로
    char dst_full[CSYNC_MAX_PATH * 2];
	// 기록을 작성할 임시 경로
    char tmp_path[CSYNC_MAX_PATH * 2] = {0};

	// 작업 풀에서 설정된 출발 경로 + 출발 위치의 상대 경로 출력
    snprintf(src_full, sizeof(src_full), "%s/%s", pool->cfg->src_path, job->src_meta.rel_path);
	// 작업 풀에서 설정된 도착 경로 + 출발 위치의 상대 경로 출력
    snprintf(dst_full, sizeof(dst_full), "%s/%s", pool->cfg->dst_path, job->src_meta.rel_path);

	// 공유 메모리 진행도 업데이트
    update_shm_progress(pool->ipc, job->tree_node_idx, CSYNC_NODE_IN_PROGRESS, 0, NULL, 0);

	// 검증 모드라면
    if (pool->cfg->dry_run) {
		// 진행도 업데이트
        update_shm_progress(pool->ipc, job->tree_node_idx, CSYNC_NODE_DONE, job->src_meta.size, NULL, 0);
		// 기록 이벤트 실행 후 void 반환
        emit_journal_event(pool->ipc, job, CSYNC_NODE_DONE, 0, NULL, "dry-run");
        return;
    }

	// 작업의 종류가 디렉터리 동기화라면
    if (job->job_type == CSYNC_JOB_SYNC_DIR) {
		// 권한을 0755로 조정함
        mode_t dmode = job->src_meta.mode ? job->src_meta.mode : 0755;
		// 디렉터리를 만드는데 실패하고 존재도 하지 않는다면
        if (mkdir(dst_full, dmode) < 0 && errno != EEXIST) {
            int err = errno; // 에러 번호 기록
			// 공유 메모리 진행도 업데이트
            update_shm_progress(pool->ipc, job->tree_node_idx, CSYNC_NODE_FAILED, 0, NULL, err);
			// 실패 이벤트 기록 작성
            emit_journal_event(pool->ipc, job, CSYNC_NODE_FAILED, err, NULL, "mkdir failed");
            return;
        }
		// 파일의 속성 동기화
        csync_apply_attrs(dst_full, &job->src_meta, pool->cfg);
		// 진행도 업데이트
        update_shm_progress(pool->ipc, job->tree_node_idx, CSYNC_NODE_DONE, 0, NULL, 0);
		// 동기화 완료 기록
        emit_journal_event(pool->ipc, job, CSYNC_NODE_DONE, 0, NULL, "dir synced");
        return;
    }

	// 작업의 종류가 심볼릭 링크 동기화라면
    if (job->job_type == CSYNC_JOB_SYNC_SYMLINK) {
		// 먼저 현재 링크를 끊고
        unlink(dst_full);
		// 출발 엔트리 메타데이터에서 목표 링크를 가져와 링크 생성
        if (symlink(job->src_meta.link_target, dst_full) < 0) {
			// 실패시 에러 번호 기록
            int err = errno;
			// 진행도 업데이트
            update_shm_progress(pool->ipc, job->tree_node_idx, CSYNC_NODE_FAILED, 0, NULL, err);
			// 심볼릭 링크 생성 실패 기록 작성
            emit_journal_event(pool->ipc, job, CSYNC_NODE_FAILED, err, NULL, "symlink failed");
            return;
        }
		// 진행도 업데이트
        update_shm_progress(pool->ipc, job->tree_node_idx, CSYNC_NODE_DONE, 0, NULL, 0);
		// 심볼릭 링크 생성 성공 기록 작성
        emit_journal_event(pool->ipc, job, CSYNC_NODE_DONE, 0, NULL, "symlink synced");
        return;
    }

	// 작업의 종류가 파일의 속성 동기화라면
    if (job->job_type == CSYNC_JOB_SYNC_ATTR) {
		// 파일의 속성을 동기화
        if (csync_apply_attrs(dst_full, &job->src_meta, pool->cfg) < 0) {
            int err = errno; // 실패시 에러 번호 기록
			// 진행도 업데이트
            update_shm_progress(pool->ipc, job->tree_node_idx, CSYNC_NODE_FAILED, 0, NULL, err);
			// 파일 속성 동기화 실패 기록 작성
            emit_journal_event(pool->ipc, job, CSYNC_NODE_FAILED, err, NULL, "attr sync failed");
            return;
        }
		// 진행도 업데이트
        update_shm_progress(pool->ipc, job->tree_node_idx, CSYNC_NODE_DONE, job->src_meta.size, NULL, 0);
		// 파일 속성 동기화 성공 기록 작성
        emit_journal_event(pool->ipc, job, CSYNC_NODE_DONE, 0, NULL, "attr synced");
        return;
    }

    // 다 아니면 남는 작업은 일반 파일 동기화
    csync_file_meta_t src_path_meta = job->src_meta;
    csync_file_meta_t dst_path_meta = job->dst_meta;
    snprintf(src_path_meta.rel_path, sizeof(src_path_meta.rel_path), "%s", src_full);
    snprintf(dst_path_meta.rel_path, sizeof(dst_path_meta.rel_path), "%s", dst_full);

	// 요약 내용, 길이 변수 선언
    uint8_t digest[CSYNC_MAX_DIGEST_LEN];
    size_t digest_len = 0;

	// 파일을 원자적으로 복사(복사 + 검증)
    if (csync_copy_file_atomic(pool->cfg, &src_path_meta, &dst_path_meta,
                               &job->src_meta, tmp_path, sizeof(tmp_path),
                               digest, &digest_len) < 0) {
        int err = errno; // 실패시 에러 번호 기록
		// 진행도 업데이트
        update_shm_progress(pool->ipc, job->tree_node_idx, CSYNC_NODE_FAILED, 0, tmp_path, err);
		// 원자적 복사 실패 기록 작성
        emit_journal_event(pool->ipc, job, CSYNC_NODE_FAILED, err, tmp_path, "file copy/verify failed");
        return;
    }

	// 파일 속성 동기화
    csync_apply_attrs(dst_full, &job->src_meta, pool->cfg);
	// 진행도 업데이트
    update_shm_progress(pool->ipc, job->tree_node_idx, CSYNC_NODE_DONE, job->src_meta.size, NULL, 0);
	// 파일 동기화 + 검증 완료 기록 작성
    emit_journal_event(pool->ipc, job, CSYNC_NODE_DONE, 0, NULL, "file synced & verified");
}

// 실제 작업을 실행할 함수 포인터
static void *worker_thread_main(void *arg) {
	// 작업 풀을 가져옴(원본)
    worker_pool_ctx_t *pool = (worker_pool_ctx_t *)arg;
	// 작업을 담을 구조체 변수 선언
    csync_mq_job_msg_t job;

	// 작업이 진행되는 동안
    while (!pool->shutdown) {
		// 메세지 큐에서 작업을 받아와
        ssize_t n = mq_receive((mqd_t)pool->ipc->mq_fd, (char *)&job, sizeof(job), NULL);
		// 작업 번호와 작업이 맞다면 작업을 수행
        if (n == (ssize_t)sizeof(job)) {
            process_single_job(pool, &job);
            continue;
        }
		// 작업을 가져오는데 실패하고 시그널 핸들러에 의해 호출이 중단되었다면
        if (n < 0 && errno == EINTR) {
            continue; // 루프 복귀
        }
		// 작업이 끝나면 루프 탈출
        break;
    }
    return NULL;
}

// 작업을 실행할 worker
int csync_run_worker(const csync_config_t *cfg, csync_ipc_ctx_t *ipc, int worker_id) {
    worker_pool_ctx_t pool; // 작업 풀 구조체 생성
    memset(&pool, 0, sizeof(pool)); // 초기화(비우기)
	// 작업 풀 초기화
    pool.cfg = cfg;
    pool.ipc = ipc;
    pool.worker_id = worker_id;
    pool.thread_count = 2; // 해싱/복사 병렬 처리를 위한 워커 내부 쓰레드 수
    pthread_mutex_init(&pool.mq_mtx, NULL); // 뮤텍스 초기화

	// 프로세스간 통신 구조체가 정상이고
	// 공유 메모리가 정상이고
	// 세마포어가 정상이고
	// 세마포어를 받아온다면
    if (ipc && ipc->shm && ipc->sem && sem_wait(ipc->sem) == 0) {
		// 실행중인 worker 쓰레드 수 +1, 세마포어 반환
        ipc->shm->active_workers++;
        sem_post(ipc->sem);
    }

	// 쓰레드 생성을 위한 메모리 할당, 에러 처리
    pthread_t *threads = calloc((size_t)pool.thread_count, sizeof(pthread_t));
    if (!threads) {
        perror("calloc(threads)");
        return -1;
    }

	// 쓰레드 생성, 실패시 종료
    for (int i = 0; i < pool.thread_count; i++) {
        if (pthread_create(&threads[i], NULL, worker_thread_main, &pool) != 0) {
            perror("pthread_create");
            pool.shutdown = 1;
            break;
        }
    }

	// 각 쓰레드를 순회하면서 동기화 연결
    for (int i = 0; i < pool.thread_count; i++) {
        if (threads[i] != 0) {
            pthread_join(threads[i], NULL);
        }
    }

	// 변수 종료로 변경 후 쓰레드가 차지하던 메모리 할당 해제, 뮤텍스 파괴
    pool.shutdown = 1;
    free(threads);
    pthread_mutex_destroy(&pool.mq_mtx);

	// 프로세스간 통신 구조체가 정상이고
	// 공유 메모리가 정상이고
	// 세마포어가 정상이고
    // 세마포어를 받아온다면
    if (ipc && ipc->shm && ipc->sem && sem_wait(ipc->sem) == 0) {
		// 활성화된 작업자 숫자가 남아있다면 -1
        if (ipc->shm->active_workers > 0) {
            ipc->shm->active_workers--;
        }
		// 세마포어 반환
        sem_post(ipc->sem);
    }

    return 0;
}
