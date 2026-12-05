// CLI option, loot, boundary val const

# ifndef CSYNC_CONFIG_H // 상수가 정의되어 있지 않다면 정의한다. 
# define CSYNC_CONFIG_H

// 표준 라이브러리 헤더. 포인터 연산, 메모리 크기, 정렬 등의 매크로
# include <stddef.h>
// 정수형 타입의 비트 크기, 부호 여부를 지정해 사용하기 위한 헤더
# include <stdint.h>

# define CSYNC_MAX_PATH		4096

// SHA-256을 위한 상수 작성
# define CSYNC_HASH_HEX_LEN	65
# define CSYNC_HASH_RAW_LEN	32
# define CSYNC_DEFAULT_WORKERS	4

// 1 MiB 이상 mmap 활용
# define CSYNC_MMAP_THRESHOLD	(1024U * 1024U)

// 소켓, 복사 청크는 64KiB
# define CSYNC_CHUNK_SIZE		(64U * 1024U)

// csync모드 전환을 위한 enum
typedef enum{
    CSYNC_MODE_LOCAL = 0,
    CSYNC_MODE_PUSH,
    CSYNC_MODE_SERVER
} csync_mode_t;

// 해싱 종류 전환을 위한 enum
typedef enum{
    CSYNC_HASH_SHA256 = 0,
    CSYNC_HASH_XXHASH64
} csync_hash_alg_t;

// 주요 변수(CLI인자 등)들을 담을 구조체
typedef struct{
    // 동기화 모드
    csync_mode_t mode;
    // 해싱 모드
    csync_hash_alg_t hash_alg;
    // 원본 경로
    char src_path[CSYNC_MAX_PATH];
    // 타겟 경로
    char dst_path[CSYNC_MAX_PATH];
    // 트랜잭션 로그, 충돌, 무결성 기록 경로
    char journal_path[CSYNC_MAX_PATH];
    // 원격 호스트 주소
    char remote_host[256];
    // 포트 번호
    uint16_t remote_port;
    // 유닉스 소켓 경로
    char unix_sock_path[CSYNC_MAX_PATH];
    // worker 프로세스 수
    int num_workers;
    // mmap 크기 제한
    size_t mmap_threshold;
    // 프로그램 검증(시뮬레이션) 여부
    int dry_run;
    // 보존 모드
    int preserve_mode;
    // 보존 횟수
    int preserve_times;
} csync_config_t;

// snprintf를 그냥 사용시 문자열 버퍼 크기를 넘어서는 문자열이 들어갈 위험이 있음
// 사전에 이를 걸러낼 함수 선언
int csync_safe_snprintf(char *dst, size_t cap, const char *fmt, ...);
// safe_snprintf를 이용한 문자열(경로) 결합
int csync_join_path(char *out, size_t out_cap, const char *base, const char *rel);
// safe_snprintf를 이용한 접미사 결합
int csync_append_suffix(char *out, size_t out_cap, const char *src, const char *suffix);

#endif
