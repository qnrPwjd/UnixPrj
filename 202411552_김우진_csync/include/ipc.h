// SHM struct, Semaphore, Message Q, Pipe interface

#ifndef CSYNC_IPC_H
#define CSYNC_IPC_H

// 헤더 파일 include
#include <semaphore.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include "config.h"
#include "sync_job.h"

// 최대 트리 노드 개수
#define CSYNC_MAX_TREE_NODES 4096
// 공유 메모리 이름 상수
#define CSYNC_SHM_NAME	     "/csync_shm_v1"
// 세마포어 이름 상수
#define CSYNC_SEM_NAME	     "/csync_sem_v1"
// 메모리 큐 이름 상수
#define CSYNC_MQ_NAME	     "/csync_mq_v1"

// 트리 노드 구조체
typedef struct{
    // 상대 경로
    char rel_path[CSYNC_MAX_PATH];
    // 진입 타입
    csync_entry_type_t entry_type;
    // 노드 상태
    csync_node_state_t state;
	// 노드의 크기
	uint64_t size;
    // 노드 모드
    mode_t mode;
    // 롤백,정리 대상 임시 파일 경로
    char tmp_path[CSYNC_MAX_PATH];
    // 에러 번호
    int last_errno;
} csync_tree_node_t;

// 공유메모리 상태 구조체
typedef struct{
    // 총 엔트리 수
    uint64_t total_entries;
    // 스캔된 엔트리 수
    uint64_t scanned_entries;
    // 총 바이트 수
    uint64_t total_bytes;
    // 동기화 된 바이트 수
    uint64_t synced_bytes;
    // 완료된 작업 수
    uint64_t done_jobs;
    // 건너뛴 엔트리의 수
    uint64_t skipped_entries;
    // 충돌 발생 횟수
    uint64_t conflict_count;
    // 에러 발생 횟수
    uint64_t error_count;
    // 롤백 횟수
    uint64_t rollback_count;
    // 활성화 된 worker 프로세스 수
    int active_workers;
    // 스캔을 완료한 횟수
    int scan_complete;
    // 정지 요청
    volatile sig_atomic_t stop_requested;
    // 노드 개수
    uint32_t node_count;
    // 노드 리스트(트리)
    csync_tree_node_t nodes[CSYNC_MAX_TREE_NODES];
} csync_shm_state_t;

// mq에 실어 보낼 경량 작업 메시지 구조체
typedef struct {
    // 작업 아이디
    uint64_t job_id;
    // 파일 트리상의 노드의 인덱스
    uint32_t tree_node_idx;
    // 작업 종류
    csync_job_type_t job_type;
    // 상대 경로
    char rel_path[CSYNC_MAX_PATH];
    // 파일 크기
    uint64_t size;
    // 엔트리 종류
    mode_t mode;
    // 동기화에 필요한 시간 구조체
    struct timespec mtime;
    // 도착 파일의 존재 여부
    int has_dst;
} csync_mq_job_msg_t;

// 실행 중 이벤트 기록 구조체
typedef struct{
    // 작업 아이디 
    uint64_t job_id;
    // 트리 노드의 인덱스
    uint32_t tree_node_idx;
    // 노드의 상태
    csync_node_state_t result_state;
    // 에러 코드
    int err_code;
    // 상대 경로
    char rel_path[CSYNC_MAX_PATH];
    // 로그를 기록할 경로
    char tmp_path[CSYNC_MAX_PATH];
    // 세부사항을 기록할 문자열
    char detail[256];
} csync_journal_event_t;

// 프로세스간 통신 구조체
typedef struct{
    // 공유메모리 포인터
    csync_shm_state_t *shm;
    // 공유메모리 크기
    size_t shm_size;
    // 공유메모리 파일 디스크립터
    int shm_fd;
    // 세마포어 (포인터)
    sem_t *sem;
    // 메세지 큐 파일 디스크립터
    int mq_fd;
    // worker에서 journal프로세스로 연결하는 파이프
    int worker_to_journal_pipe[2];
} csync_ipc_ctx_t;

#endif
