// Shared Memory open, mmap, semaphore, Message Q, Initiate Pipe
#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <mqueue.h>
#include <semaphore.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "config.h"
#include "ipc.h"
#include "sync_job.h"

#define CSYNC_MQ_MAXMSG 256L

// ipc 구조체 파괴
void csync_ipc_destroy(csync_ipc_ctx_t *ipc, const csync_config_t *cfg) {
    (void)cfg;

	// 처음부터 ipc 구조체가 없었다면 그대로 return
    if (!ipc) {
        return;
    }

	// journaler이벤트 파이프가 있다면 둘 다 비움
    if (ipc->worker_to_journal_pipe[0] >= 0) {
        close(ipc->worker_to_journal_pipe[0]);
        ipc->worker_to_journal_pipe[0] = -1;
    }
    if (ipc->worker_to_journal_pipe[1] >= 0) {
        close(ipc->worker_to_journal_pipe[1]);
        ipc->worker_to_journal_pipe[1] = -1;
    }

	// 메세지 큐가 있다면
    if (ipc->mq_fd >= 0) {
		// 메세지 큐 파일 디스크립터를 닫고
        mq_close((mqd_t)ipc->mq_fd);
		// 파일 디스크립터 정리
        ipc->mq_fd = -1;
    }
	// 메시지 큐 연결 해제
    mq_unlink(CSYNC_MQ_NAME);

	// 세마포어가 남아있고, 멀쩡하다면
    if (ipc->sem && ipc->sem != SEM_FAILED) {
		// 세마포어를 닫고
        sem_close(ipc->sem);
		// 세마포어 상태 정리
        ipc->sem = SEM_FAILED;
    }
	// 세마포어 연결 해제
    sem_unlink(CSYNC_SEM_NAME);

	// 공유 메모리가 있고, 멀쩡하다면
    if (ipc->shm && ipc->shm != MAP_FAILED) {
		// 공유메모리 언매핑
        munmap(ipc->shm, ipc->shm_size);
		// 공유 메모리 포인터 정리
        ipc->shm = NULL;
    }

	// 공유메모리 파일 디스크립터가 있다면
    if (ipc->shm_fd >= 0) {
		// 파일을 닫고
        close(ipc->shm_fd);
		// 공유 메모리 포인터 정리
        ipc->shm_fd = -1;
    }
	// 공유 메모리 연결 해제
    shm_unlink(CSYNC_SHM_NAME);
}

// 프로세스간 통신 구조체 초기화
int csync_ipc_init(csync_ipc_ctx_t *ipc, const csync_config_t *cfg) {
    (void)cfg; // 설정 구초체 캐스팅

	// ipc 구조체가 잘못 되었다면 -1 반환 후 종료
    if (!ipc) {
        return -1;
    }

	// ipc 구조체 초기화(0으로 채우기)
    memset(ipc, 0, sizeof(*ipc));
	// ipc 구조체 채우기
    ipc->shm_fd = -1;
    ipc->sem = SEM_FAILED;
    ipc->mq_fd = -1;
    ipc->worker_to_journal_pipe[0] = -1;
    ipc->worker_to_journal_pipe[1] = -1;
    ipc->shm_size = sizeof(csync_shm_state_t);

    // 이전 비정상 종료로 남아 있을 수 있는 이름형 IPC 오브젝트 선제 정리
    shm_unlink(CSYNC_SHM_NAME); // 공유 메모리 연결 해제
    sem_unlink(CSYNC_SEM_NAME); // 세마포어 연결 해제
    mq_unlink(CSYNC_MQ_NAME);   // 메세지 큐 연결 해제

    // 1) 공유 메모리 생성 및 매핑
	// 공유메모리 파일 디스크립터 초기화. 권한 설정. 실패시 fail로 이동
    ipc->shm_fd = shm_open(CSYNC_SHM_NAME, O_CREAT | O_RDWR, 0666);
    if (ipc->shm_fd < 0) {
        perror("shm_open");
        goto fail;
    }

	// 공유 메모리 파일 디스크립터 크기 조정. 실패시 fail로 이동 
    if (ftruncate(ipc->shm_fd, (off_t)ipc->shm_size) < 0) {
        perror("ftruncate(shm)");
        goto fail;
    }

	// 공유 메모리 내용을 메모리 매핑. 실패시 fail로 이동
    void *mapped = mmap(NULL, ipc->shm_size, PROT_READ | PROT_WRITE,
                        MAP_SHARED, ipc->shm_fd, 0);
    if (mapped == MAP_FAILED) {
        perror("mmap(shm)");
        goto fail;
    }

	// 매핑된 메모리를 ipc 구조체에 사상. 매핑된 메모리 0으로 초기화
    ipc->shm = (csync_shm_state_t *)mapped;
    memset(ipc->shm, 0, ipc->shm_size);

    // 2) POSIX 세마포어 생성 (초기값 1: 공유 메모리 임계 구역 보호)
	// 세마포어 생성. 권한 설정. 실패시 fail로 이동 
    ipc->sem = sem_open(CSYNC_SEM_NAME, O_CREAT | O_EXCL, 0666, 1U);
    if (ipc->sem == SEM_FAILED) {
        perror("sem_open");
        goto fail;
    }

    // 3) POSIX 메시지 큐 생성
	// 메세지 큐 attribute 구조체 생성
    struct mq_attr attr;
	// 메모리 초기화 (0으로 채우기)
    memset(&attr, 0, sizeof(attr));
	// 메세지 큐 attribute 구조체 채우기
    attr.mq_flags = 0;
    attr.mq_maxmsg = CSYNC_MQ_MAXMSG;
    attr.mq_msgsize = (long)sizeof(csync_mq_job_msg_t);

	// 메세지 큐 생성. 권한 설정. 실패시 fail로 이동 
    mqd_t mqd = mq_open(CSYNC_MQ_NAME, O_CREAT | O_RDWR, 0666, &attr);
    if (mqd == (mqd_t)-1) {
        perror("mq_open");
        goto fail;
    }
	// 생성한 메세지 큐의 파일 디스크립터를 ipc 구조체에 연결
    ipc->mq_fd = (int)mqd;

    // 4) Worker -> Journaler 이벤트 파이프 생성
    if (pipe(ipc->worker_to_journal_pipe) < 0) {
        perror("pipe(worker_to_journal)");
        goto fail;
    }

    return 0;

fail:
	// 어떠한 이유에서든 ipc 구조체를 완성하지 못했다면
	// 구조체를 파괴 후 -1 반환
    csync_ipc_destroy(ipc, cfg);
    return -1;
}