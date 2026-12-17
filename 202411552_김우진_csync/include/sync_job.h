// Job type(JOB_SYNC_FILE or else), file metadata struct definition

// 상수가 없으면 정의
# ifndef CSYNC_SYNC_JOB_H
# define CSYNC_SYNC_JOB_H

// 표준 라이브러리 헤더. 포인터 연산, 메모리 크기, 정렬 등의 매크로  
# include <stddef.h>
// 정수형 타입의 비트 크기, 부호 여부를 지정해 사용하기 위한 헤더
# include <stdint.h>
# include <sys/types.h>
# include <time.h>
# include "config.h"

// 진입할 대상의 종류(파일, 디렉터리, 심볼릭 링크)
typedef enum{
    CSYNC_ENTRY_FILE = 1,
    CSYNC_ENTRY_DIR,
    CSYNC_ENTRY_SYMLINK
} csync_entry_type_t;

// 실행할 작업의 종류
typedef enum{
    CSYNC_JOB_SYNC_FILE = 1,
    CSYNC_JOB_SYNC_ATTR,
    CSYNC_JOB_SYNC_DIR,
    CSYNC_JOB_SYNC_SYMLINK,
    CSYNC_JOB_DELETE,
	CSYNC_JOB_SHUTDOWN
} csync_job_type_t;

// 노드 상태
typedef enum{
    CSYNC_NODE_PENDING = 0,
    CSYNC_NODE_IN_PROGRESS,
    CSYNC_NODE_DONE,
    CSYNC_NODE_CONFLICT,
    CSYNC_NODE_ROLLBACK,
    CSYNC_NODE_FAILED
} csync_node_state_t;

// 작업 구조체
typedef struct{
    // 상대 경로
    char rel_path[CSYNC_MAX_PATH];
    // 심볼릭 링크 대상 경로
    char link_target[CSYNC_MAX_PATH];
    // 진입 대상 종류
    csync_entry_type_t entry_type;
    // 파일 크기
    uint64_t size;
    // 작업 종류
    mode_t mode;
    uid_t uid;
    gid_t gid;
    // 시간
    struct timespec mtime;
    // 해싱에 사용할 변수 2개
    uint8_t digest[CSYNC_HASH_RAW_LEN];
    int has_digest;
} csync_file_meta_t;

// 메타데이터 구조체
typedef struct{
    // 작업 id
    uint64_t job_id;
    // 노드의 인덱스
    uint32_t tree_node_idx;
    // 작업의 종류
    csync_job_type_t job_type;
    // 소스 위치 메타 파일
    csync_file_meta_t src_meta;
    // 목표 위치 메타 파일
    csync_file_meta_t dst_meta;
    // 목표 위치의 존재 여부
    int has_dst;
} csync_job_t;

#endif
