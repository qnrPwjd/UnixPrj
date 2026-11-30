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
    // 
    uint64_t tx_id;
    // 작업 아이디
    uint64_t job_id;
    // 모드(연산)
    csync_wal_op_t op;
    // timestamp
    int64_t timestamp_sec;
