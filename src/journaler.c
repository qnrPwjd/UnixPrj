// Journaler processf, WAL log
#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "config.h"
#include "ipc.h"
#include "journal.h"

// 문제 발생 여부를 기록할 변수
static volatile sig_atomic_t g_j_stop = 0;

// signo 캐스팅, 문제 발생 여부 기록 
static void on_j_signal(int signo) {
    (void)signo;
    g_j_stop = 1;
}

// Write-Ahead Log 작성
static void write_wal_line(FILE *fp,
                           uint64_t tx_id,
                           uint64_t job_id,
                           csync_wal_op_t op,
                           int err_code,
                           const char *rel_path,
                           const char *tmp_path,
                           const char *note) {
	// 파일이 없다면 종료
    if (!fp) {
        return;
    }

	// 파일에 넣을 문자열 지정
    const char *op_str = "INFO";
    switch (op) {
        case CSYNC_WAL_BEGIN:       op_str = "BEGIN"; break;
        case CSYNC_WAL_PREPARE_TMP: op_str = "PREPARE_TMP"; break;
        case CSYNC_WAL_COMMIT:      op_str = "COMMIT"; break;
        case CSYNC_WAL_CONFLICT:    op_str = "CONFLICT"; break;
        case CSYNC_WAL_ROLLBACK:    op_str = "ROLLBACK"; break;
        case CSYNC_WAL_ABORT:       op_str = "ABORT"; break;
    }

	// 파일에 내용을 작성
    fprintf(fp, "tx=%llu job=%llu ts=%lld op=%s err=%d path=\"%s\" tmp=\"%s\" msg=\"%s\"\n",
            (unsigned long long)tx_id,
            (unsigned long long)job_id,
            (long long)time(NULL),
            op_str,
            err_code,
            rel_path ? rel_path : "",
            tmp_path ? tmp_path : "",
            note ? note : "");

	// 출력 스트림 버퍼 비우기
    fflush(fp);
}

// 작업을 진행중인 노드 롤백
static void rollback_inflight_nodes(const csync_config_t *cfg,
                                    csync_ipc_ctx_t *ipc,
                                    FILE *wal_fp,
                                    uint64_t *tx_id) {
	// ipc 구조체 비정상 혹은
	// 공유 메모리 비정상 혹은
	// 세마포어 비정상이면 종료
    if (!ipc || !ipc->shm || !ipc->sem) {
        return;
    }

	// 세마포어를 받아와서
    if (sem_wait(ipc->sem) == 0) {
		// 공유 메모리 상태 구조체를 ipc 구조체에서 가져와
        csync_shm_state_t *s = ipc->shm;
		// 공유 메모리상에서 노드를 순회하면서
        for (uint32_t i = 0; i < s->node_count; i++) {
            csync_tree_node_t *node = &s->nodes[i];
			// 노드의 상태가 작업이 진행중인 상태라면
            if (node->state == CSYNC_NODE_IN_PROGRESS) {
				// 완성형 임시 경로 위치의 끝자리가 NULL이라면 링크 해제
                char full_tmp[CSYNC_MAX_PATH * 2];
                if (node->tmp_path[0] != '\0') {
                    unlink(node->tmp_path);
				// 아니라면
                } else {
					// 설정된 목표 경로 + 노드의 상대 경로 출력
                    snprintf(full_tmp, sizeof(full_tmp), "%s/%s", cfg->dst_path, node->rel_path);
					// 후보 임시 경로 지정 후 링크 해제
                    char candidate_tmp[CSYNC_MAX_PATH * 2];
                    snprintf(candidate_tmp, sizeof(candidate_tmp), "%s.csync.tmp", full_tmp);
                    unlink(candidate_tmp);
                }
				// 노드의 상태를 롤백으로 전환, 롤백 횟수 +1
                node->state = CSYNC_NODE_ROLLBACK;
                s->rollback_count++;
				// wal작성
                write_wal_line(wal_fp, (*tx_id)++, i + 1ULL, CSYNC_WAL_ROLLBACK,
                               0, node->rel_path, node->tmp_path,
                               "cleaned in-flight temp artifact on stop");
            }
        }
		// 세마포어 반환
        sem_post(ipc->sem);
    }
}

// journaler(충돌 기록 작성, 롤백 수행) 실행
int csync_run_journaler(const csync_config_t *cfg, csync_ipc_ctx_t *ipc) {
	// 시그널이 들어오면 수행할 동작 구조체 선언
    struct sigaction sa;
	// 0으로 초기화
    memset(&sa, 0, sizeof(sa));
	// 시그널 동작 핸들러 신호 설정
    sa.sa_handler = on_j_signal;
	// 신호 집합 비우기
    sigemptyset(&sa.sa_mask);
	// 시그널 동작 지정(NULL -> sa)
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);

	// wal 파일 포인터 초기화
    FILE *wal_fp = NULL;
	// 경로를 정상적으로 받았다면
    if (cfg && cfg->journal_path[0] != '\0') {
		// 파일을 연다(실패시 에러 출력)
        wal_fp = fopen(cfg->journal_path, "a");
        if (!wal_fp) {
            perror("fopen(journal)");
        }
    }

	// wal 파일 작성
    uint64_t tx_id = 1ULL;
    write_wal_line(wal_fp, tx_id++, 0ULL, CSYNC_WAL_BEGIN, 0,
                   cfg ? cfg->src_path : "", cfg ? cfg->dst_path : "",
                   "journaler started");

	// ipc 구조체가 정상이라면 파일 디스크립터에 파이프 연결, 아니면 -1 대입
    int read_fd = ipc ? ipc->worker_to_journal_pipe[0] : -1;
	// 이벤트 구조체 변수 선언
    csync_journal_event_t ev;

	// 파이프가 정상으로 연결되었다면
    while (read_fd >= 0) {
		// offset, 버퍼, EOF여부 초기화
        size_t off = 0;
        uint8_t *buf = (uint8_t *)&ev;
        int eof_reached = 0;

		// offset보다 이벤트 구조체의 크기가 더 크다면
        while (off < sizeof(ev)) {
			// 내용을 읽어와
            ssize_t r = read(read_fd, buf + off, sizeof(ev) - off);
            int saved_errno = errno;
            if (r < 0) {
                fprintf(stderr, "[journaler] pid=%ld r=%zd saved_errno=%d\n",
                        (long)getpid(), r, saved_errno);
                fflush(stderr);
            }
			// 정상적으로 읽어왔다면 오프셋 증가
            if (r > 0) {
                off += (size_t)r;
			// 파일이 끝났다면(EOF)
            } else if (r == 0) {
				// EOF 여부 변경
                eof_reached = 1;
                break;
			// 시그널 핸들러에 의해 호출이 중단되었다면
            } else if (errno == EINTR) {
				// 문제가 발생했다면 정지, 아니라면 루프 진행
                if (g_j_stop) {
                    break;
                }
                continue;
			// 전부 아니라면(에러가 발생했다면)
            } else {
				// 에러 출력, EOF 여부 변경
                perror("read(journal pipe)");
                eof_reached = 1;
                break;
            }
        }

		// 문제가 발생했거나(1) 파일이 끝났고 offset이 0인 상황(2)이라면
        if (g_j_stop || (eof_reached && off == 0)) {
            break; // 루프 탈출
        }

		// offset이 이벤트 구조체의 크기와 같다면
        if (off == sizeof(ev)) {
			// wal 로그 구조체 모드를 커밋 모드로 전환
            csync_wal_op_t op = CSYNC_WAL_COMMIT;
			// 결과 상태가 충돌 상태라면
            if (ev.result_state == CSYNC_NODE_CONFLICT) {
                op = CSYNC_WAL_CONFLICT; //충돌 모드로 재전환
			// 결과 상태가 실패라면
            } else if (ev.result_state == CSYNC_NODE_FAILED) {
                op = CSYNC_WAL_ABORT; // 실패 모드로 재전환
			// 결과 상태가 롤백이라면
            } else if (ev.result_state == CSYNC_NODE_ROLLBACK) {
                op = CSYNC_WAL_ROLLBACK; // 롤백 모드로 재전환
            }
			// 현재 모드 기반으로 wal 기록 작성
            write_wal_line(wal_fp, tx_id++, ev.job_id, op, ev.err_code,
                           ev.rel_path, ev.tmp_path, ev.detail);
        }
    }

	// 문제가 발생해 정지해야 할 상황이라면
    if (g_j_stop) {
		// 롤백 후 기록
        rollback_inflight_nodes(cfg, ipc, wal_fp, &tx_id);
        write_wal_line(wal_fp, tx_id++, 0ULL, CSYNC_WAL_ABORT, 0,
                       "", "", "journaler stopped with rollback check");
	// 아니라면
    } else {
		// 저널러 정상 종료 기록
        write_wal_line(wal_fp, tx_id++, 0ULL, CSYNC_WAL_COMMIT, 0,
                       "", "", "journaler completed normally");
    }

	// 파일 포인터가 정상적으로 존재한다면 파일을 닫고 종료
    if (wal_fp) {
        fclose(wal_fp);
    }
    return 0;
}
