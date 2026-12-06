// opendir, readdir, lstat tree searching and diff, working
#define _POSIX_C_SOURCE 200809L

// 디렉터리를 열어 읽거나 조작에 사용
#include <dirent.h>
#include <errno.h>
#include <mqueue.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "config.h"
#include "ipc.h"
#include "sync_job.h"

// 프로세스간 통신이 멈춰 있는지 확인
static int is_stopped(csync_ipc_ctx_t *ipc) {
    int stop = 0; // 반환값
    if (!ipc || !ipc->shm || !ipc->sem) {
        return 1; // 멈춰 있다면 1을 반환
    }
	// 세마포어를 가져왔다면
    if (sem_wait(ipc->sem) == 0) {
		// 세마포어 정지 요청이 있었는지 여부 확인
        stop = (ipc->shm->stop_requested != 0);
		// 세마포어 반환
        sem_post(ipc->sem);
    }
    return stop;
}

// 진입 모드별 상수 반환 
static csync_entry_type_t mode_to_entry_type(mode_t st_mode) {
	// 심볼릭 링크 모드라면 해당 상수 반환
    if (S_ISLNK(st_mode)) {
        return CSYNC_ENTRY_SYMLINK;
    }
	// 디렉터리 모드라면 해당 상수 반환
    if (S_ISDIR(st_mode)) {
        return CSYNC_ENTRY_DIR;
    }
	// 모드는 셋 중 하나이므로 파일 모드 반환
    return CSYNC_ENTRY_FILE;
}

// 메타데이터 채우기
static int fill_meta_from_lstat(const char *full_path,
                                const char *rel_path,
                                csync_file_meta_t *meta) {
	// stat 데이터 구조체 선언
    struct stat st;
	// 메타데이터 구조체 초기화
    memset(meta, 0, sizeof(*meta));

	// stat 데이터 받아오기
    if (lstat(full_path, &st) < 0) {
        return -1;
    }

	// 메타데이터 구조체에 데이터 채우기
    snprintf(meta->rel_path, sizeof(meta->rel_path), "%s", rel_path);
    meta->entry_type = mode_to_entry_type(st.st_mode);
    meta->mode = st.st_mode & 07777;
    meta->uid = st.st_uid;
    meta->gid = st.st_gid;
    meta->mtime = st.st_mtim;
    meta->size = (meta->entry_type == CSYNC_ENTRY_FILE && st.st_size > 0)
                     ? (uint64_t)st.st_size
                     : 0ULL;

	// 메타데이터의 엔트리 타입이 심볼릭 링크라면
    if (meta->entry_type == CSYNC_ENTRY_SYMLINK) {
		// 데이터를 읽어 오고
        ssize_t len = readlink(full_path, meta->link_target, sizeof(meta->link_target) - 1);
		// 정상이라면
        if (len >= 0) {
			// 목표 경로 문자열 끝자리 NULL 채우기
            meta->link_target[len] = '\0';
        }
    }
    return 0;
}

// 공유메모리에 상태 등록
static int register_shm_node(csync_ipc_ctx_t *ipc,
                             const csync_file_meta_t *src_meta,
                             uint32_t *out_idx) {
	// 정상 시행 여부 기록을 위한 변수
    int rc = -1;
	// 세마포어를 가져온다
    if (sem_wait(ipc->sem) < 0) {
        return -1;
    }

	// 공유 메모리 포인터를 받아와 
    csync_shm_state_t *s = ipc->shm;
	// 공유 메모리에 들어가 있는 파일 트리의 크기가 최대치를 넘는다면
    if (s->node_count >= CSYNC_MAX_TREE_NODES) {
		// 에러 반환 후 탈출
        fprintf(stderr, "[scanner] max tree nodes (%d) reached\n", CSYNC_MAX_TREE_NODES);
        goto out;
    }

	// 정상이라면 공유메모리 포인터에서 트리의 크기를 가져와 +1
    uint32_t idx = s->node_count++;
	// 트리 노드에 새 노드를 연결
    csync_tree_node_t *node = &s->nodes[idx];
	// 새 노드를 초기화 하고
    memset(node, 0, sizeof(*node));
	// 새 노드에 필요한 내용들을 작성
    snprintf(node->rel_path, sizeof(node->rel_path), "%s", src_meta->rel_path);
    node->entry_type = src_meta->entry_type;
    node->state = CSYNC_NODE_PENDING;
    node->size = src_meta->size;
    node->mode = src_meta->mode;

	// 전체 엔트리 수, 스캔된 엔트리 수를 늘리고
    s->total_entries++;
    s->scanned_entries++;
	// 엔트리가 파일이라면 총 사용 바이트 수에 파일의 용량 추가
    if (src_meta->entry_type == CSYNC_ENTRY_FILE) {
        s->total_bytes += src_meta->size;
    }

	// 매개변수로 받아온 인덱스 수정
    *out_idx = idx;
	// 정상 시행되었음
    rc = 0;

out:
	// 세마포어 반환
    sem_post(ipc->sem);
	// 정상 시행 여부 반환
    return rc;
}

// 메세지 큐에 작업 등록
static int enqueue_job(csync_ipc_ctx_t *ipc,
                       uint64_t *next_job_id,
                       uint32_t node_idx,
                       csync_job_type_t type,
                       const csync_file_meta_t *src_meta,
                       const csync_file_meta_t *dst_meta,
                       int has_dst) {
	// 메세지 큐에 전달할 구조체 생성
    csync_mq_job_msg_t msg;
	// 구조체 초기화
    memset(&msg, 0, sizeof(msg));
	// 내용물 채우기
    msg.job_id = (*next_job_id)++;
    msg.tree_node_idx = node_idx;
    msg.job_type = type;
    msg.has_dst = has_dst;

	if(src_meta){
		snprintf(msg.rel_path, sizeof(msg.rel_path), "%s", src_meta->rel_path);
		msg.size = src_meta->size;
		msg.mode = src_meta->mode;
		msg.mtime = src_meta->mtime;
	}
	(void)dst_meta;

	// 프로세스간 통신이 멈추지 않는 동안
    while (!is_stopped(ipc)) {
		// 메세지 큐에 메세지를 잘 보냈다면 종료
        if (mq_send((mqd_t)ipc->mq_fd, (const char *)&msg, sizeof(msg), 0) == 0) {
            return 0;
        }
		// 시그널 핸들러에 의해 호줄이 중단되었다면
        if (errno == EINTR) {
            continue; // 루프 진행
        }
		// 메세지도 못보냈고, 시그널 핸들러에 의한 호출도 아니라면
		// 에러 출력 후 -1 반환
        perror("mq_send");
        return -1;
    }

	// 프로세스간 통신이 멈췄어도 -1 반환
    return -1;
}

// 동기화 작업 본체
static int scan_recursive(const csync_config_t *cfg,
                          csync_ipc_ctx_t *ipc,
                          const char *rel_dir,
                          uint64_t *next_job_id) {
    // 출발 경로를 받아 올 문자열
	char src_dir[CSYNC_MAX_PATH * 2];
	// 상대 경로 끝자리가 NULL이 아니라면
    if (rel_dir[0] == '\0') {
		// cfg의 출발 경로를 출력
        snprintf(src_dir, sizeof(src_dir), "%s", cfg->src_path);
    } else {
		// 아니라면 cfg의 출발 경로 + 입력 상대 경로 출력
        snprintf(src_dir, sizeof(src_dir), "%s/%s", cfg->src_path, rel_dir);
    }

	// 디렉터리 열기
    DIR *dir = opendir(src_dir);
    if (!dir) {
        perror("opendir");
        return -1;
    }

	// 디렉터리 엔트리 구조체 선언
    struct dirent *ent;
	// 프로세스간 통신이 진행중인 동안
    while (!is_stopped(ipc)) {
		// 에러 번호를 기록할 변수
        errno = 0;
		// 엔트리 구조체에 디렉터리를 받아옴
        ent = readdir(dir);
        if (!ent) {
            if (errno != 0) {
                perror("readdir");
            }
            break;
        }

		// 상위 파일로 되돌아가는 경로라면 루프 번복
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
            continue;
        }

		// 상대 경로, 출발 경로, 목표 경로의 자손 경로를 받을 문자열
        char rel_child[CSYNC_MAX_PATH * 2];
        char src_child[CSYNC_MAX_PATH * 2];
        char dst_child[CSYNC_MAX_PATH * 2];

		// 상대 경로 첫자리가 NULL이라면
        if (rel_dir[0] == '\0') {
			// 엔트리의 d_name출력
            snprintf(rel_child, sizeof(rel_child), "%s", ent->d_name);
        } else {
			// 아니라면 상대 경로 + 엔트리의 d_name출력
            snprintf(rel_child, sizeof(rel_child), "%s/%s", rel_dir, ent->d_name);
        }
		// 출발 경로 + d_name, 목표 경로 + 상대 경로의 자손 경로 출력
        snprintf(src_child, sizeof(src_child), "%s/%s", src_dir, ent->d_name);
        snprintf(dst_child, sizeof(dst_child), "%s/%s", cfg->dst_path, rel_child);

		// 출발 경로, 목표 경로의 메타데이터를 받아올 변수 선언
        csync_file_meta_t src_meta, dst_meta;
		// 출발 경로 메타데이터를 받아온다
        if (fill_meta_from_lstat(src_child, rel_child, &src_meta) < 0) {
            perror("lstat(src)");
            continue;
        }

		// 목표 경로가 존재한다면 메타데이터를 받아오고 존재 여부를 기록한다.
        int has_dst = (fill_meta_from_lstat(dst_child, rel_child, &dst_meta) == 0);
		// 공유 메모리 트리 노드 인덱스 시작
        uint32_t node_idx = 0;
		// 공유 메모리 등록 실패시 루프 탈출
        if (register_shm_node(ipc, &src_meta, &node_idx) < 0) {
            break;
        }

        // 충돌 발생 여부 판단
        int is_conflict = 0;
        if (has_dst) {
            if (src_meta.entry_type != dst_meta.entry_type) {
                is_conflict = 1;
            } else if (src_meta.entry_type == CSYNC_ENTRY_FILE &&
                       (src_meta.size != dst_meta.size ||
                        src_meta.mtime.tv_sec != dst_meta.mtime.tv_sec ||
                        src_meta.mtime.tv_nsec != dst_meta.mtime.tv_nsec)) {
                is_conflict = 1;
            }
        }

        // 충돌이 발생했다면
        if (is_conflict) {
            // 충돌한 작업 아이디를 받아와
            uint64_t conflict_job_id = (*next_job_id)++;
            // 세마포어를 얻어와서 노드의 상태 변경
            if (ipc && ipc->shm && ipc->sem && sem_wait(ipc->sem) == 0) {
                ipc->shm->nodes[node_idx].state = CSYNC_NODE_CONFLICT;
                ipc->shm->conflict_count++;
                ipc->shm->done_jobs++;
                sem_post(ipc->sem);
            }
        
            // wal기록을 만들어 journaler에 전달
            if (ipc && ipc->worker_to_journal_pipe[1] >= 0) {
                csync_journal_event_t ev;
                memset(&ev, 0, sizeof(ev));
                ev.job_id = conflict_job_id;
                ev.tree_node_idx = node_idx;
                ev.result_state = CSYNC_NODE_CONFLICT;
                ev.err_code = 0;
                snprintf(ev.rel_path, sizeof(ev.rel_path), "%s", src_meta.rel_path);
                snprintf(ev.detail, sizeof(ev.detail), "conflict detected");
            
                size_t off = 0;
                const uint8_t *buf = (const uint8_t *)&ev;
                while (off < sizeof(ev)) {
                    ssize_t w = write(ipc->worker_to_journal_pipe[1], buf + off, sizeof(ev) - off);
                    if (w > 0) {
                        off += (size_t)w;
                    } else if (w < 0 && errno == EINTR) {
                        continue;
                    } else {
                        break;
                    }
                }
            }
            continue;
        }

		// 출발 엔트리가 디렉터리라면
        if (src_meta.entry_type == CSYNC_ENTRY_DIR) {
			// 목표 디렉터리가 없거나 목표 엔트리의 타입이 디렉터리가 아닐 경우
            if (!has_dst || dst_meta.entry_type != CSYNC_ENTRY_DIR) {
				// 메세지 큐에 작업 등록(동기화 요청)
                enqueue_job(ipc, next_job_id, node_idx, CSYNC_JOB_SYNC_DIR,
                            &src_meta, has_dst ? &dst_meta : NULL, has_dst);
            }
			// 자손 경로에 대해 재귀 실행
            scan_recursive(cfg, ipc, rel_child, next_job_id);
		// 출발 엔트리가 심볼릭 링크라면
        } else if (src_meta.entry_type == CSYNC_ENTRY_SYMLINK) {
			// 목표 엔트리가 존재하지 않거나 목표 엔트리가 심볼릭 링크가 아닐 경우
            if (!has_dst || dst_meta.entry_type != CSYNC_ENTRY_SYMLINK ||
				// 혹은 서로 링크 타겟이 다를 경우
                strcmp(src_meta.link_target, dst_meta.link_target) != 0) {
				// 메세지 큐에 작업 등록(동기화 요청)
                enqueue_job(ipc, next_job_id, node_idx, CSYNC_JOB_SYNC_SYMLINK,
                            &src_meta, has_dst ? &dst_meta : NULL, has_dst);
			// 세 경우 전부가 아니라면(동기화가 되어 있다면)
            } else {
				// 세마포어를 받아와
                if (sem_wait(ipc->sem) == 0) {
					// 노드의 상태 변경, 엔트리 스킵, 작업 완료
                    ipc->shm->nodes[node_idx].state = CSYNC_NODE_DONE;
                    ipc->shm->skipped_entries++;
                    ipc->shm->done_jobs++;
					// 세마포어 반환
                    sem_post(ipc->sem);
                }
            }
		// 디렉터리, 심볼릭 링크가 아니면 일반 파일
        } else {
            // 일반 파일의 경우, 크기 또는 mtime이 다르면 동기화 대상
			// 목표 엔트리가 존재하지 않거나
            int changed = !has_dst ||
			// 목표 엔트리의 타입이 파일이 아니거나
                          dst_meta.entry_type != CSYNC_ENTRY_FILE ||
			// 양 엔트리(파일)의 크기가 다르거나
                          src_meta.size != dst_meta.size ||
			// mtime이 초단위, 나노초 단위로 다르다면 동기화 작업 대상
                          src_meta.mtime.tv_sec != dst_meta.mtime.tv_sec ||
                          src_meta.mtime.tv_nsec != dst_meta.mtime.tv_nsec;

			// 동기화 작업의 대상이라면
            if (changed) {
				// 메세지 큐에 작업 등록(동기화 요청)
                enqueue_job(ipc, next_job_id, node_idx, CSYNC_JOB_SYNC_FILE,
                            &src_meta, has_dst ? &dst_meta : NULL, has_dst);
			// 보존 모드이고, 출발 엔트리의 종류와 목표 엔트리의 종류가 다르다면
			} else if (cfg->preserve_mode && src_meta.mode != dst_meta.mode) {
				// 메세지 큐에 작업 등록(동기화 요청)
                enqueue_job(ipc, next_job_id, node_idx, CSYNC_JOB_SYNC_ATTR,
                            &src_meta, &dst_meta, 1);
			// 다 아니라면(이미 동기화가 되어 있다면)
            } else {
				// 세마포어를 받아와
                if (sem_wait(ipc->sem) == 0) {
					// 노드 상태 변경, 엔트리 스킵, 동기화 바이트수 가산, 작업 완료
                    ipc->shm->nodes[node_idx].state = CSYNC_NODE_DONE;
                    ipc->shm->skipped_entries++;
                    ipc->shm->synced_bytes += src_meta.size;
                    ipc->shm->done_jobs++;
					// 세마포어 반환
                    sem_post(ipc->sem);
                }
            }
        }
    }

	// 디렉터리를 닫고 프로세스간 통신 종료 여부 반환
    closedir(dir);
    return is_stopped(ipc) ? -1 : 0;
}

// 파일 삭제에 사용 할 함수
static int scan_deletions_recursive(const csync_config_t *cfg,
                                    csync_ipc_ctx_t *ipc,
                                    const char *rel_dir,
                                    uint64_t *next_job_id) {
    // 목표 디렉터리 받아오기
    char dst_dir[CSYNC_MAX_PATH * 2];
    if (rel_dir[0] == '\0') {
        snprintf(dst_dir, sizeof(dst_dir), "%s", cfg->dst_path);
    } else {
        snprintf(dst_dir, sizeof(dst_dir), "%s/%s", cfg->dst_path, rel_dir);
    }

    // 목표 디렉터리 열기
    DIR *dir = opendir(dst_dir);
    if (!dir) {
        return (errno == ENOENT) ? 0 : -1;
    }

    // 엔트리 구조체 선언
    struct dirent *ent;
    // 프로세스간 통신이 살이있는 동안
    while (!is_stopped(ipc)) {
        errno = 0;
        // 디렉터리를 엔트리에 넣고
        ent = readdir(dir);
        if (!ent) {
            if (errno != 0) {
                perror("readdir(dst)");
            }
            break;
        }
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
            continue;
        }

        // 자손 경로를 가져옴
        char rel_child[CSYNC_MAX_PATH * 2];
        char src_child[CSYNC_MAX_PATH * 2];
        char dst_child[CSYNC_MAX_PATH * 2];

        // 출발 경로, 자손 경로 채우기
        if (rel_dir[0] == '\0') {
            snprintf(rel_child, sizeof(rel_child), "%s", ent->d_name);
        } else {
            snprintf(rel_child, sizeof(rel_child), "%s/%s", rel_dir, ent->d_name);
        }
        snprintf(src_child, sizeof(src_child), "%s/%s", cfg->src_path, rel_child);
        snprintf(dst_child, sizeof(dst_child), "%s/%s", dst_dir, ent->d_name);

        // 목표 파일 메타데이터 구조체 가져와 채우기
        csync_file_meta_t dst_meta;
        if (fill_meta_from_lstat(dst_child, rel_child, &dst_meta) < 0) {
            continue;
        }

        // 하위 항목을 먼저 정리하도록 디렉터리는 먼저 재귀 탐색
        if (dst_meta.entry_type == CSYNC_ENTRY_DIR) {
            scan_deletions_recursive(cfg, ipc, rel_child, next_job_id);
        }

        // src 측에 동일 경로가 없으면 삭제 대상
        struct stat src_st;
        if (lstat(src_child, &src_st) < 0 && errno == ENOENT) {
            uint32_t node_idx = 0;
            if (register_shm_node(ipc, &dst_meta, &node_idx) == 0) {
                enqueue_job(ipc, next_job_id, node_idx, CSYNC_JOB_DELETE,
                            &dst_meta, NULL, 1);
            }
        }
    }

    closedir(dir);
    return is_stopped(ipc) ? -1 : 0;
}

// 스캐너 실행
int csync_run_scanner(const csync_config_t *cfg, csync_ipc_ctx_t *ipc) {
    uint64_t next_job_id = 1ULL;
	// 동기화 실행
	//fprintf(stderr, "[scanner] before scan_recursive\n");
    int rc = scan_recursive(cfg, ipc, "", &next_job_id);
	//fprintf(stderr, "[scanner] after scan_recursive\n");
    scan_deletions_recursive(cfg, ipc, "", &next_job_id);

	// 동기화를 마치고
	// 프로세스간 통신이 정상이고
	// 공유 메모리가 정상이며
	// 세마포어 상태가 정상이라면
    if (ipc && ipc->shm && ipc->sem) {
		// 세마포어를 받아와
		if(sem_wait(ipc->sem) == 0){
			// 공유 메모리에 스캔 완료를 알리고
        	ipc->shm->scan_complete = 1;
			// 세마포어 반환
			sem_post(ipc->sem);
		}

        // worker의 수를 세서
        int workers = (cfg && cfg->num_workers > 0) ? cfg->num_workers : 1;
        // worker들을 순회하면서 
        for (int i = 0; i < workers * 2; ++i) {
            // 작업 메세지 구조체를 비우고 작업 종료 상수 할당
            csync_mq_job_msg_t stop_msg;
            memset(&stop_msg, 0, sizeof(stop_msg));
            stop_msg.job_type = CSYNC_JOB_SHUTDOWN;
        
            // ipc구조체가 살아있는 동안
            while (!is_stopped(ipc)) {
                // 메세지 큐 파일 디스크립터에 정지 메세지를 보냄
                if (mq_send((mqd_t)ipc->mq_fd, (const char *)&stop_msg, sizeof(stop_msg), 0) == 0) {
                    break;
                }
                // 시그널 핸들러에 의해 정지되면 루프 재개
                if (errno == EINTR) {
                    continue;
                }
                break;
            }
        }
    }

	// 프로세스간 통신 종료 여부 반환
    return rc;
}
