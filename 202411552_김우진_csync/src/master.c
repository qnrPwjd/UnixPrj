// File to make master process and fork from it

#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/sysinfo.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "config.h"
#include "ipc.h"

// scanner에서 구현할 프로세스 진입점 선언
int csync_run_scanner(const csync_config_t *cfg, csync_ipc_ctx_t *ipc);
// worker에서 구현할 프로세스 진입점 선언
int csync_run_worker(const csync_config_t *cfg, csync_ipc_ctx_t *ipc, int worker_id);
// journaler에서 구현할 프로세스 진입점 선언
int csync_run_journaler(const csync_config_t *cfg, csync_ipc_ctx_t *ipc);

// ipc.c에서 구현할 초기화 헬퍼 선언
int csync_ipc_init(csync_ipc_ctx_t *ipc, const csync_config_t *cfg);
// ipc.c에서 구현할 정리 헬퍼 선언
void csync_ipc_destroy(csync_ipc_ctx_t *ipc, const csync_config_t *cfg);

// 시그널 핸들러용 전역 상태 (async-signal-safe)
static volatile sig_atomic_t g_stop_signal = 0;
static volatile sig_atomic_t g_status_requested = 0;
static volatile sig_atomic_t g_child_exited = 0;

// 정지 시그널 on
static void on_stop_signal(int signo) {
    g_stop_signal = signo;
}

// 사용자 시그널 on
static void on_usr1_signal(int signo) {
    (void)signo;
    g_status_requested = 1;
}

// 자식 프로세스 시그널 on
static void on_chld_signal(int signo) {
    (void)signo;
    g_child_exited = 1;
}

// 시그널 핸들러 설치
static int install_signal_handlers(void) {
    struct sigaction sa_stop;
    struct sigaction sa_usr1;
    struct sigaction sa_chld;

    // sa_stop 초기화
    memset(&sa_stop, 0, sizeof(sa_stop));
    sa_stop.sa_handler = on_stop_signal;
    // 시그널 집합 비우기
    sigemptyset(&sa_stop.sa_mask);
    sa_stop.sa_flags = 0; // 블로킹 호출을 깨워 즉시 종료 처리로 넘어가도록 설정
    // sigaction이 잘못 실행되면 에러 출력 후 -1 반환
    if (sigaction(SIGINT, &sa_stop, NULL) < 0 ||
        sigaction(SIGTERM, &sa_stop, NULL) < 0) {
        perror("sigaction(SIGINT/SIGTERM)");
        return -1;
    }

    // sa_usr1 초기화
    memset(&sa_usr1, 0, sizeof(sa_usr1));
    sa_usr1.sa_handler = on_usr1_signal;
    // 시그널 집합 비우기
    sigemptyset(&sa_usr1.sa_mask);
    sa_usr1.sa_flags = SA_RESTART;
    // sigaction이 잘못 실행되면 에러 출력 후 -1 반환
    if (sigaction(SIGUSR1, &sa_usr1, NULL) < 0) {
        perror("sigaction(SIGUSR1)");
        return -1;
    }

    // sa_chld 초기화
    memset(&sa_chld, 0, sizeof(sa_chld));
    sa_chld.sa_handler = on_chld_signal;
    // 시그널 집합 비우기
    sigemptyset(&sa_chld.sa_mask);
    sa_chld.sa_flags = SA_RESTART | SA_NOCLDSTOP;
    // sigaction이 잘못 실행되면 에러 출력 후 -1 반환
    if (sigaction(SIGCHLD, &sa_chld, NULL) < 0) {
        perror("sigaction(SIGCHLD)");
        return -1;
    }

    return 0;
}

// 시스템 스냅샷 로그 작성
static void log_system_snapshot(void) {
    struct sysinfo si;
    struct rusage ru;

    // sysinfo 정보를 성공적으로 받아왔다면
    if (sysinfo(&si) == 0) {
	// 가용 ram 용량 계산
        unsigned long free_mb = (unsigned long)(si.freeram * si.mem_unit) / (1024UL * 1024UL);
	// 전체 ram 용량 계산
        unsigned long total_mb = (unsigned long)(si.totalram * si.mem_unit) / (1024UL * 1024UL);
	// 출력
        fprintf(stderr, "[master] sysinfo: free=%luMB / total=%luMB, procs=%u, load1=%.2f\n",
                free_mb, total_mb, (unsigned)si.procs,
                (double)si.loads[0] / (1 << SI_LOAD_SHIFT));
    }

    // 리소스 사용 정보를 성공적으로 받아왔다면 출력
    if (getrusage(RUSAGE_SELF, &ru) == 0) {
        fprintf(stderr, "[master] rusage self: maxrss=%ldKB\n", ru.ru_maxrss);
    }
}

// 스냅샷 진행도 출력
static void print_progress_snapshot(csync_ipc_ctx_t *ipc) {
    // ipc가 정상이 아니거나, 공유 메모리가 없거나, 
    // 세마포어가 없다면 void 반환
    if (!ipc || !ipc->shm || !ipc->sem) {
        return;
    }

    // 세마포어를 받아왔다면
    if (sem_wait(ipc->sem) == 0) {
        csync_shm_state_t *s = ipc->shm;
        double pct = 0.0;
	// 동기화 바이트 비율, 완료된 작업 비율 계산
        if (s->total_bytes > 0) {
            pct = ((double)s->synced_bytes / (double)s->total_bytes) * 100.0;
        } else if (s->total_entries > 0) {
            pct = ((double)s->done_jobs / (double)s->total_entries) * 100.0;
        }

	// 출력
        fprintf(stderr,
                "\n[SIGUSR1] progress: %.1f%% | files=%llu/%llu | bytes=%llu/%llu | "
                "conflicts=%llu | rollbacks=%llu | active_workers=%d\n",
                pct,
                (unsigned long long)s->done_jobs,
                (unsigned long long)s->total_entries,
                (unsigned long long)s->synced_bytes,
                (unsigned long long)s->total_bytes,
                (unsigned long long)s->conflict_count,
                (unsigned long long)s->rollback_count,
                s->active_workers);

	// 세마포어 반환
        sem_post(ipc->sem);
    }
}

// 사용 완료 프로세스를 거두기
static void reap_children(pid_t *pids, int count, int *alive_count, int blocking) {
    int status;
    pid_t pid;
    int flags = blocking ? 0 : WNOHANG;

    // 상태가 변한 자식 프로세스가 존재하는 동안
    while ((pid = waitpid(-1, &status, flags)) > 0) {
	// pids를 순회하면서
        for (int i = 0; i < count; i++) {
	    // pids[i] 가 상태가 변한 자식 프로세스라면
            if (pids[i] == pid) {
                pids[i] = -1; // pid 기록 제거, 길이 -1
                if (*alive_count > 0) {
                    (*alive_count)--;
                }
				// 자식 프로세스가 정상 종료되었다면 출력
                if (WIFEXITED(status)) {
                    fprintf(stderr, "[master] child pid=%d exited with code %d\n",
                            (int)pid, WEXITSTATUS(status));
				// 자식 프로세스가 시그널에 의해 종료된다면 출력
                } else if (WIFSIGNALED(status)) {
                    fprintf(stderr, "[master] child pid=%d terminated by signal %d\n",
                            (int)pid, WTERMSIG(status));
                }
                break;
            }
        }
    }
}

// 마스터 프로세스
int csync_run_master(const csync_config_t *cfg) {
    csync_ipc_ctx_t ipc;
    pid_t *pids = NULL;
    int total_children = 0;
    int alive_children = 0;
    int rc = 0;

    // cfg가 정상이 아니라면 -1 반환
    if (!cfg) {
        return -1;
    }

    // ipc 초기화(비우기), 시스템 스냅샷 로그 작성
    memset(&ipc, 0, sizeof(ipc));
    log_system_snapshot();

    // 시그널 핸들러 설치, 에러 발생시 -1 반환
    if (install_signal_handlers() < 0) {
        return -1;
    }

	signal(SIGPIPE, SIG_IGN);

    // ipc 초기화, 에러 발생시 출력 후 -1 반환
    if (csync_ipc_init(&ipc, cfg) < 0) {
        fprintf(stderr, "[master] failed to initialize IPC\n");
        return -1;
    }

    // 자식 구성: Journaler(1) + Scanner(1) + Workers(cfg->num_workers)
    int workers = (cfg->num_workers > 0) ? cfg->num_workers : CSYNC_DEFAULT_WORKERS;
    total_children = 2 + workers;
    pids = calloc((size_t)total_children, sizeof(pid_t));
    if (!pids) {
        perror("calloc(pids)");
        csync_ipc_destroy(&ipc, cfg);
        return -1;
    }
    for (int i = 0; i < total_children; i++) {
        pids[i] = -1;
    }

    int idx = 0;

    // Journaler process fork
    pid_t pid = fork();
    // 에러 발생시 프로세스 정리
    if (pid < 0) {
        perror("fork(journaler)");
        rc = -1;
        goto cleanup;
    }
    if (pid == 0) {
        if (ipc.worker_to_journal_pipe[1] >= 0) {
            close(ipc.worker_to_journal_pipe[1]);
            ipc.worker_to_journal_pipe[1] = -1;
        }
        _exit(csync_run_journaler(cfg, &ipc) == 0 ? EXIT_SUCCESS : EXIT_FAILURE);
    }
    // 프로세스를 pids에 추가
    pids[idx++] = pid;
    alive_children++;

    // Scanner process fork
    pid = fork();
    // 에러 발생시 프로세스 정리
    if (pid < 0) {
        perror("fork(scanner)");
        rc = -1;
        goto cleanup;
    }
    if (pid == 0) {
        if (ipc.worker_to_journal_pipe[0] >= 0) {
            close(ipc.worker_to_journal_pipe[0]);
            ipc.worker_to_journal_pipe[0] = -1;
        }
        _exit(csync_run_scanner(cfg, &ipc) == 0 ? EXIT_SUCCESS : EXIT_FAILURE);
    }
    // 프로세스를 pids에 추가
    pids[idx++] = pid;
    alive_children++;

    // Worker Pool fork
    for (int w = 0; w < workers; w++) {
        pid = fork();
	// 에러 발생시 프로세스 정리
        if (pid < 0) {
            perror("fork(worker)");
            rc = -1;
            goto cleanup;
        }
        if (pid == 0) {
            if (ipc.worker_to_journal_pipe[0] >= 0) {
                close(ipc.worker_to_journal_pipe[0]);
                ipc.worker_to_journal_pipe[0] = -1;
            }
            _exit(csync_run_worker(cfg, &ipc, w) == 0 ? EXIT_SUCCESS : EXIT_FAILURE);
        }
	// 프로세스를 pids에 추가
        pids[idx++] = pid;
        alive_children++;
    }

    if (ipc.worker_to_journal_pipe[0] >= 0) {
        close(ipc.worker_to_journal_pipe[0]);
        ipc.worker_to_journal_pipe[0] = -1;
    }
    if (ipc.worker_to_journal_pipe[1] >= 0) {
        close(ipc.worker_to_journal_pipe[1]);
        ipc.worker_to_journal_pipe[1] = -1;
    }

    // 메인 감시 루프
    while (alive_children > 0) {
	// 자식 프로세스가 종료되었다면 제거
        if (g_child_exited) {
            g_child_exited = 0;
            reap_children(pids, total_children, &alive_children, 0);
        }

	// 진행률 출력이 요구된다면 출력
        if (g_status_requested) {
            g_status_requested = 0;
            print_progress_snapshot(&ipc);
        }

	// 정지 신호를 받으면
        if (g_stop_signal != 0) {
            fprintf(stderr, "[master] stop signal (%d) received; propagating to children\n",
                    (int)g_stop_signal);
	    // 공유 메모리, 세마포어, 세마포어 대기가 전부 없다면
            if (ipc.shm && ipc.sem && sem_wait(ipc.sem) == 0) {
		// 종료를 알리고 세마포어 반환
                ipc.shm->stop_requested = 1;
                sem_post(ipc.sem);
            }

	    // pids상의 pid가 살아있는 프로세스 전부 제거
            for (int i = 0; i < total_children; i++) {
                if (pids[i] > 0) {
                    kill(pids[i], SIGTERM);
                }
            }
            rc = 1;
            break;
        }

        // 아직 살아있는 자식이 있으면 짧게 대기하거나 시그널을 받음
        if (alive_children > 0) {
            struct timespec ts = { .tv_sec = 0, .tv_nsec = 200 * 1000 * 1000L };
            if (nanosleep(&ts, NULL) < 0 && errno != EINTR) {
                break;
            }
        }
    }

cleanup:
    // 중단 시 또는 남은 자식 프로세스 일괄 회수
    for (int i = 0; i < total_children; i++) {
        if (pids[i] > 0 && rc != 0) {
            kill(pids[i], SIGTERM);
        }
    }
    reap_children(pids, total_children, &alive_children, 1);

    free(pids);
    csync_ipc_destroy(&ipc, cfg);
    return rc;
}
