// The main program
#define _POSIX_C_SOURCE 200809L

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "config.h"
#include "sync_job.h"

// 다른 모듈들의 진입점 선언
int csync_run_master(const csync_config_t *cfg);
int csync_run_net_server(const csync_config_t *cfg);
int csync_net_connect(const csync_config_t *cfg);
int csync_net_send_file(int sock_fd,
                        const csync_config_t *cfg,
                        uint64_t job_id,
                        const char *src_full_path,
                        const csync_file_meta_t *meta);
void csync_net_close(int sock_fd, uint64_t job_id);

// 사용 방식을 알리는 문자열을 출력해주는 함수(like man csync)
static void print_usage(const char *prog) {
    fprintf(stderr,
            "Usage:\n"
            "  %s local  --src <dir> --dst <dir> [options]\n"
            "  %s server --dst <dir> [--listen <host:port | unix:path>] [options]\n"
            "  %s push   --src <dir> --remote <host:port | unix:path> [options]\n\n"
            "Options:\n"
            "  --workers <N>          Worker process count (default: %d)\n"
            "  --mmap-threshold <N>   mmap threshold in bytes (default: %u)\n"
            "  --journal <path>       WAL journal path (default: ./csync.wal)\n"
            "  --hash <sha256|xxhash> Checksum algorithm (default: sha256)\n"
            "  --dry-run              Simulate without modifying files\n"
            "  --no-mode              Do not preserve file mode bits\n"
            "  --no-times             Do not preserve mtime timestamps\n"
            "  -h, --help             Show this help\n",
            prog, prog, prog, CSYNC_DEFAULT_WORKERS, CSYNC_MMAP_THRESHOLD);
}

// 설정 구조체 기본값 초기화 함수
static void init_default_config(csync_config_t *cfg) {
    memset(cfg, 0, sizeof(*cfg));
    cfg->mode = CSYNC_MODE_LOCAL;
    cfg->hash_alg = CSYNC_HASH_SHA256;
    snprintf(cfg->journal_path, sizeof(cfg->journal_path), "./csync.wal");
    snprintf(cfg->remote_host, sizeof(cfg->remote_host), "127.0.0.1");
    cfg->remote_port = 9400U;
    cfg->num_workers = CSYNC_DEFAULT_WORKERS;
    cfg->mmap_threshold = CSYNC_MMAP_THRESHOLD;
    cfg->dry_run = 0;
    cfg->preserve_mode = 1;
    cfg->preserve_times = 1;
}

// 엔드포인트 파싱
static int parse_endpoint(const char *spec, char *host_out, size_t host_cap,
                          uint16_t *port_out, char *unix_out, size_t unix_cap) {
	// 명세가 정상적으로 기록되어 있지 않다면 -1 반환 후 종료
    if (!spec || spec[0] == '\0') {
        return -1;
    }

	// spec의 처음 n개 문자가 "unix:"라면
    if (strncmp(spec, "unix:", 5) == 0) {
		// 경로를 담을 위치는 spec 포인터 바로 5바이트 이후
        const char *upath = spec + 5;
		// 경로 끝자리가 NULL이거나 경로의 길이가 한계보다 크다면 -1 반환 후 종료
        if (upath[0] == '\0' || strlen(upath) >= unix_cap) {
            return -1;
        }
		// 경로 출력
        snprintf(unix_out, unix_cap, "%s", upath);
        return 0;
    }

	// spec에서 등장하는 첫번째 ':'을 찾는다
    const char *colon = strrchr(spec, ':');
	// 없거나, 가장 먼저 등장하거나, ':'바로 다음 자리가 NULL이라면 -1 반환 후 종료
    if (!colon || colon == spec || *(colon + 1) == '\0') {
        return -1;
    }

	// 호스트 길이를 계산. 이 길이가 호스트 제한보다 크다면 -1 반환 후 종료
    size_t hlen = (size_t)(colon - spec);
    if (hlen >= host_cap) {
        return -1;
    }
	// 아니라면 sped을 내보낼 호스트에 기록, 끝자리를 NULL로 치환
    memcpy(host_out, spec, hlen);
    host_out[hlen] = '\0';

	// ':'이후 문자열을 10진수 포트 번호로 전환
    char *endptr = NULL;
    errno = 0;
    long port = strtol(colon + 1, &endptr, 10);
	// 에러가 생겼거나, 포트 번호가 없거나, 끝자리가 NULL이 아니거나,
	// 포트번호가 잘못 되었다면(포트 번호는 0 ~ 65535 사이의 값) -1 반환 후 종료
    if (errno != 0 || endptr == (colon + 1) || *endptr != '\0' ||
        port <= 0 || port > 65535) {
        return -1;
    }
	// 포트 번호를 내보내고 정상 종료
    *port_out = (uint16_t)port;
    return 0;
}

// 재귀적으로 디렉터리를 push
static int push_dir_recursive(int sock_fd,
                              const csync_config_t *cfg,
                              const char *rel_dir,
                              uint64_t *next_job_id) {
	// 현재 디렉터리 경로를 기록할 문자열.
    char cur_dir[CSYNC_MAX_PATH];
	// 끝자리가 NULL이라면 상대 경로를 그대로, 아니라면 절대 경로를 사용
    if (rel_dir[0] == '\0') {
        snprintf(cur_dir, sizeof(cur_dir), "%s", cfg->src_path);
    } else {
        snprintf(cur_dir, sizeof(cur_dir), "%s/%s", cfg->src_path, rel_dir);
    }

	// 현재 경로의 디렉터리를 연다. 실패시 에러 출력, -1 반환 후 종료
    DIR *dir = opendir(cur_dir);
    if (!dir) {
        perror("opendir(push)");
        return -1;
    }

	// 엔트리 구조체, 정상 종료 여부 플래그 선언
    struct dirent *ent;
    int rc = 0;
	// 읽어올 디렉터리가 남아있는 동안
    while ((ent = readdir(dir)) != NULL) {
		// 디렉터리 내에 아무것도 없다면 루프 진행
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
            continue;
        }

		// 자손(상대 경로/절대 경로)경로를 받아온다. 
        char rel_child[CSYNC_MAX_PATH];
        char full_child[CSYNC_MAX_PATH];
        if (rel_dir[0] == '\0') {
            snprintf(rel_child, sizeof(rel_child), "%s", ent->d_name);
        } else {
            snprintf(rel_child, sizeof(rel_child), "%s/%s", rel_dir, ent->d_name);
        }
        snprintf(full_child, sizeof(full_child), "%s/%s", cur_dir, ent->d_name);

		// stat 구조체 변수에 절대 경로 자손 파일의 stat을 받아온다. 실패시 에러 출력 후 루프 재개
        struct stat st;
        if (lstat(full_child, &st) < 0) {
            perror("lstat(push)");
            continue;
        }

		// 현재 엔트리가 디렉터리라면
        if (S_ISDIR(st.st_mode)) {
			// 이 함수를 재귀적으로 재실행, 실패시 정상 종료 플래그를 바꾸고 루프 탈출
            if (push_dir_recursive(sock_fd, cfg, rel_child, next_job_id) < 0) {
                rc = -1;
                break;
            }
		// 현재 엔트리가 일반 파일이라면
        } else if (S_ISREG(st.st_mode)) {
			// 파일 메타데이터 구조체 선언, 0으로 채우기, 블러온 값으로 초기화
            csync_file_meta_t meta;
            memset(&meta, 0, sizeof(meta));
            snprintf(meta.rel_path, sizeof(meta.rel_path), "%s", rel_child);
            meta.entry_type = CSYNC_ENTRY_FILE;
            meta.size = (st.st_size > 0) ? (uint64_t)st.st_size : 0ULL;
            meta.mode = st.st_mode & 07777;
            meta.uid = st.st_uid;
            meta.gid = st.st_gid;
            meta.mtime = st.st_mtim;

			// 서버측으로 파일 전송. 실패시 에러 출력, 정상 종료 플래그를 바꾸고 루프 탈출
            if (csync_net_send_file(sock_fd, cfg, (*next_job_id)++,
                                    full_child, &meta) < 0) {
                fprintf(stderr, "[main] failed to push file: %s\n", rel_child);
                rc = -1;
                break;
            }
        }
    }

	// 디렉터리를 닫고 플래그를 반환
    closedir(dir);
    return rc;
}

// 클라이언트 측에서 서버로 세션 전달
static int run_push_mode(const csync_config_t *cfg) {
	// 출발 경로의 끝자리가 NULL이 아니라면 경로가 잘못 되었다고 오류 출력, -1 반환
    if (cfg->src_path[0] == '\0') {
        fprintf(stderr, "[main] push mode requires --src <dir>\n");
        return -1;
    }

	// 소켓 파일 디스크립터를 받아옴. 실패시 -1 반환
    int sock_fd = csync_net_connect(cfg);
    if (sock_fd < 0) {
        return -1;
    }

	// 작업 아이디 초기화(1, Unsigned Long Long)
    uint64_t job_id = 1ULL;
	// 디렉터리 경로를 따라 재귀 호출 시작
    int rc = push_dir_recursive(sock_fd, cfg, "", &job_id);
	// 작업 완료. 서버-클라이언트 연결 종료
    csync_net_close(sock_fd, job_id);
	// 정상 종료라면 플래그로 0을 반환, 아니라면 -1 반환
    return rc;
}

// 전체 프로그램 총괄, main
int main(int argc, char **argv) {
	// 명령행 인자 개수가 부족하다면 사용법 출력 후 실패 코드 반환
    if (argc < 2) {
        print_usage(argv[0]);
        return EXIT_FAILURE;
    }

	// 명령행 인자 1번이 "-h" 이거나 "--help" 라면 사용법 출력 후 성공 코드 반환
    if (strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0) {
        print_usage(argv[0]);
        return EXIT_SUCCESS;
    }

	// 상태 구조체 변수 선언, 초기화
    csync_config_t cfg;
    init_default_config(&cfg);

	// 명령행 인자 인덱스 선언
    int arg_idx = 1;
	// 1번 인자가 "local"이라면 로컬 환경에서 동작, 인덱스 이동
    if (strcmp(argv[1], "local") == 0) {
        cfg.mode = CSYNC_MODE_LOCAL;
        arg_idx = 2;
	// 1번 인자가 "server"라면 서버-클라이언트 환경에서 동작, 인덱스 이동
    } else if (strcmp(argv[1], "server") == 0) {
        cfg.mode = CSYNC_MODE_SERVER;
        arg_idx = 2;
	// 1번 인자가 "push"면 push모드로 동작, 인덱스 이동
    } else if (strcmp(argv[1], "push") == 0) {
        cfg.mode = CSYNC_MODE_PUSH;
        arg_idx = 2;
    }

	// 나머지 명령행 인자를 순회
    for (int i = arg_idx; i < argc; i++) {
		// 현재 옵션은 인자 i번
        const char *opt = argv[i];
		// 현재 인자가 "-h" 혹은 "--help"라면 사용법 출력 후 성공 코드 반환
        if (strcmp(opt, "-h") == 0 || strcmp(opt, "--help") == 0) {
            print_usage(argv[0]);
            return EXIT_SUCCESS;
		// 현재 인자가 "--src"이고, 아직 인자가 남아있다면 출발 경로 출력, 인덱스 +1
        } else if (strcmp(opt, "--src") == 0 && i + 1 < argc) {
            snprintf(cfg.src_path, sizeof(cfg.src_path), "%s", argv[++i]);
		// 현재 인자가 "--dst"이거나 "--root"이고, 아직 인자가 남아있다면 도착 경로 출력, 인덱스 +1
        } else if ((strcmp(opt, "--dst") == 0 || strcmp(opt, "--root") == 0) &&
                   i + 1 < argc) {
            snprintf(cfg.dst_path, sizeof(cfg.dst_path), "%s", argv[++i]);
		// 현재 인자가 "--journal"이고, 아직 인자가 남아있다면 wal 작성 경로 출력, 인덱스 +1
        } else if (strcmp(opt, "--journal") == 0 && i + 1 < argc) {
            snprintf(cfg.journal_path, sizeof(cfg.journal_path), "%s", argv[++i]);
		// 현재 인자가 "--listen"이거나 "--remote"이고, 아직 인자가 남아있다면
        } else if ((strcmp(opt, "--listen") == 0 || strcmp(opt, "--remote") == 0) &&
                   i + 1 < argc) {
			// 엔드포인트 파싱. 실패시 에러 출력 후 그대로 종료, 성공시 넘어가고 인덱스 +1
            if (parse_endpoint(argv[++i], cfg.remote_host, sizeof(cfg.remote_host),
                               &cfg.remote_port, cfg.unix_sock_path,
                               sizeof(cfg.unix_sock_path)) < 0) {
                fprintf(stderr, "[main] invalid endpoint format: %s\n", argv[i]);
                return EXIT_FAILURE;
            }
		// 현재 인자가 "--workers" 이고, 아직 인자가 남아있다면
        } else if (strcmp(opt, "--workers") == 0 && i + 1 < argc) {
			// 다음 인자에 들어온 workers 수를 기록하고
            cfg.num_workers = atoi(argv[++i]);
			// 인자로 0보다 작은 값이 들어왔다면 기본값으로 실행
            if (cfg.num_workers <= 0) {
                cfg.num_workers = CSYNC_DEFAULT_WORKERS;
            }
		// 현재 인자가 "--mmap-threshold"이고, 아직 인자가 남아있다면
        } else if (strcmp(opt, "--mmap-threshold") == 0 && i + 1 < argc) {
			// 다음 인자에 들어온 mmap-threshold를 long long 타입 숫자로 변환해
            long long th = atoll(argv[++i]);
			// 설정 구조체에 대입
            if (th >= 0) {
                cfg.mmap_threshold = (size_t)th;
            }
		// 현재 인자가 "--hash"이고, 아직 인자가 남아있다면
        } else if (strcmp(opt, "--hash") == 0 && i + 1 < argc) {
			// 다음 인자값으로 선택한 해싱 알고리즘을 받아오고
            const char *alg = argv[++i];
			// 선택한 알고리즘이 "sha256"(OpenSSL)이라면 설정 구조체에 대입
            if (strcmp(alg, "sha256") == 0) {
                cfg.hash_alg = CSYNC_HASH_SHA256;
			// 선택한 알고리즘이 "xxhash" 혹은 "xxhash64"라면 설정 구조체에 대입
            } else if (strcmp(alg, "xxhash") == 0 || strcmp(alg, "xxhash64") == 0) {
                cfg.hash_alg = CSYNC_HASH_XXHASH64;
			// 전부 아니라면 오류 출력, 실패 코드 반환
            } else {
                fprintf(stderr, "[main] unknown hash algorithm: %s\n", alg);
                return EXIT_FAILURE;
            }
		// 현재 인자가 "--dry-run"이라면 설정 구조체의 변수 수정
        } else if (strcmp(opt, "--dry-run") == 0) {
            cfg.dry_run = 1;
		// 현재 인자가 "--no-mode"라면 설정 구조체의 변수 수정
        } else if (strcmp(opt, "--no-mode") == 0) {
            cfg.preserve_mode = 0;
		// 현재 인자가 "--no-times"라면 설정 구조체의 변수 수정
        } else if (strcmp(opt, "--no-times") == 0) {
            cfg.preserve_times = 0;
		// 현재 인자가 아무것도 아니라면 에러 출력, 사용 방법 출려, 실패 코드 반환
        } else {
            fprintf(stderr, "[main] unknown or incomplete option: %s\n", opt);
            print_usage(argv[0]);
            return EXIT_FAILURE;
        }
    }

	// 정상 종료 여부 플래그 선언
    int rc = 0;
	// 로컬 모드에서 동작한다면
    if (cfg.mode == CSYNC_MODE_LOCAL) {
		// 출발 경로 혹은 도착 경로 중 하나라도 끝자리가 NULL이 아니라면
		// 에러 출력 후 실패 코드 반환
        if (cfg.src_path[0] == '\0' || cfg.dst_path[0] == '\0') {
            fprintf(stderr, "[main] local mode requires both --src and --dst\n");
            return EXIT_FAILURE;
        }
		// 정상이라면 마스터 프로세스 실행
        rc = csync_run_master(&cfg);
	// 서버 모드에서 동작한다면
	} else if (cfg.mode == CSYNC_MODE_SERVER) {
		// 도착 경로의 끝자리가 NULL이 아니라면
		// 에러 출력 후 실패 코드 반환
        if (cfg.dst_path[0] == '\0') {
            fprintf(stderr, "[main] server mode requires --dst <dir>\n");
            return EXIT_FAILURE;
        }
		// 정상이라면 서버 모드로 실행
        rc = csync_run_net_server(&cfg);
	// 로컬 모드, 서버 모드도 아니라면 push 모드
    } else {
		// push 모드로 실행
        rc = run_push_mode(&cfg);
    }
	// 실행 완료시 정상 종료라면 실행 성공 코드를, 아니라면 실패 코드를 반환
    return (rc == 0) ? EXIT_SUCCESS : EXIT_FAILURE;
}
