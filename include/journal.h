// WAL record type, collision log, rollback API

#ifndef CSYNC_JOURNAL_H
#define CSYNC_JOURNAL_H

#include <stdint.h>
#include "config.h"
#include "sync_job.h"

// Write-Ahead Log작성을 위한 모드 전환
typedef enum{
    CSYNC_WAL_BEGIN = 1,
    CSYNC_WAL_PREPARE_TMP,
    CSYNC_WAL_COMMIT,
    CSYNC_WAL_CONFLICT,
    CSYNC_WAL_ROLLBACK,
    CSYNC_WAL_ABORT
} csync_wal_op_t;

// WAL작성을 위한 구조체
typedef struct{
    // 송신(transmit) 아이디
    uint64_t tx_id;
    // 작업 아이디
    uint64_t job_id;
    // 모드(연산)
    csync_wal_op_t op;
    // 초 단위 timestamp
    int64_t timestamp_sec;
    // 에러 코드
    int32_t err_code;
    // 상대 경로
    char rel_path[CSYNC_MAX_PATH];
    // 임시 파일 저장 경로
    char tmp_path[CSYNC_MAX_PATH];
    // 계산 이전, 예상 해시값
    char expected_hash[CSYNC_HASH_HEX_LEN];
    // 계산 이후, 실제 해시값
    char actual_hash[CSYNC_HASH_HEX_LEN];
    // 설명(최대 256자)
    char note[256];
} csync_wal_record_t;

#endif
