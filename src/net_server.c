// Recieve remote server socket, validate and reaction
#define _POSIX_C_SOURCE 200809L

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "checksum.h"
#include "config.h"
#include "protocol.h"
#include "sync_job.h"

// 서버 정지 여부를 결정할 변수 선언
static volatile sig_atomic_t g_srv_stop = 0;

// 서버가 시그널을 받으면 할 일
static void on_srv_signal(int signo) {
    (void)signo;
    g_srv_stop = 1;
}

// 서버가 데이터를 받는데 사용할 함수
static int recv_all(int fd, void *buf, size_t len) {
	// 버퍼의 내용을 받아오고, offset을 0으로 초기화
    uint8_t *p = (uint8_t *)buf;
    size_t off = 0;

	// 파일 전체를 순회하면서
    while (off < len) {
		// 버퍼의 내용을 가져옴
        ssize_t r = recv(fd, p + off, len - off, 0);
		// 성공적으로 가져왔다면 offset 증가
        if (r > 0) {
            off += (size_t)r;
		// EOF를 만난다면 1을 반환
        } else if (r == 0) {
            return 1;
		// 시그널 핸들러에 의해 정지된다면 
        } else if (errno == EINTR) {
			// 정지 플래그가 켜져 있다면 종료
            if (g_srv_stop) {
                return -1;
            }
			// 아니라면 루프 진행
            continue;
		// 셋 다 아니라면 종료
        } else {
            return -1;
        }
    }
	// 정상 종료
    return 0;
}

// 서버가 데이터를 보내는데 사용할 함수
static int send_all(int fd, const void *buf, size_t len) {
	// 버퍼의 내용을 가져오고, offset을 0으로 초기화
    const uint8_t *p = (const uint8_t *)buf;
    size_t off = 0;

	// 파일을 순회하면서
    while (off < len) {
		// 버퍼의 내용을 전송
        ssize_t s = send(fd, p + off, len - off, 0);
		// 성공적으로 전송했다면 offset 증가
        if (s > 0) {
            off += (size_t)s;
		// 전송에 실패했고, 시그널 핸들러에 의한 정지라면 루프 진행
        } else if (s < 0 && errno == EINTR) {
            continue;
		// 둘 다 아니라면 종료(비정상)
        } else {
            return -1;
        }
    }
	// 버퍼 내용을 전부 전송 완료했다면 종료 (정상)
    return 0;
}

// host to network long long unsigned 64bit
// 데이터를 전송에 적합한 형태(빅 엔디안, 혹은 필요시 리틀 엔디안)으로 가공
// 호스트 -> 네트워크
static uint64_t htonll_u64(uint64_t v) {
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    return ((uint64_t)htonl((uint32_t)(v & 0xFFFFFFFFULL)) << 32) |
           (uint64_t)htonl((uint32_t)(v >> 32));
#else
    return v;
#endif
}

// network to host long long unsigned 64bit
// 네트워크 -> 호스트
static uint64_t ntohll_u64(uint64_t v) {
    return htonll_u64(v);
}

// 상대 경로가 안전한가?
static int is_safe_rel_path(const char *rel_path) {
	// 입력이 존재하거나
	// 끝자리가 NULL 이거나
	// 첫자리가 '/'이라면 0을 반환
    if (!rel_path || rel_path[0] == '\0' || rel_path[0] == '/') {
        return 0;
    }
	// 상대 경로 내에 '..'이 없다면 0을 반환
    if (strstr(rel_path, "..") != NULL) {
        return 0;
    }
	// 다 아니라면 정상 상대 경로
    return 1;
}

// 부모 디렉터리가 있는 상황을 보장한다
static int ensure_parent_dirs(const char *file_path) {
    // 버퍼를 만들어서
    char buf[CSYNC_MAX_PATH * 2];
    // 버퍼에 경로를 넣는다. 실패시 -1 반환 후 종료
    if (snprintf(buf, sizeof(buf), "%s", file_path) >= (int)sizeof(buf)) {
        return -1;
    }

    // 맨 앞 '/' 이후부터 경로 구분자 '/'를 만나면 상위 디렉터리를 차례로 생성
    for (char *p = buf + 1; *p != '\0'; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(buf, 0755) < 0 && errno != EEXIST) {
                return -1;
            }
            *p = '/';
        }
    }
    return 0;
}

// 서버 -> 클라이언트로 ack 프레임을 보낸다
static int send_ack_frame(int conn_fd,
                          uint16_t msg_type,
                          uint64_t job_id,
                          int32_t status_code,
                          const char *detail) {
	// 세부 내용 길이 지정. 있다면 길이를 계산, 없다면 0 입력
    size_t detail_len = detail ? strlen(detail) : 0;
	// ack 프레임 구조체 선언, 한 번 0으로 비우고 초기화
    csync_wire_ack_t ack;
    memset(&ack, 0, sizeof(ack));
    ack.status_code = htonl((uint32_t)status_code);
    ack.detail_len = htonl((uint32_t)detail_len);

	// 패킷 헤더 구조체 선언. 한 번 0으로 비우고 초기화
    csync_pkt_hdr_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic = htonl(CSYNC_PROTO_MAGIC32);
    hdr.version = htons(CSYNC_PROTO_VERSION);
    hdr.msg_type = htons(msg_type);
    hdr.job_id = htonll_u64(job_id);
    hdr.payload_len = htonl((uint32_t)(sizeof(ack) + detail_len));

	// ack건 패킷 헤더건 둘 중 하나라도 보내는데 실패했다면 -1 반환
    if (send_all(conn_fd, &hdr, sizeof(hdr)) != 0 ||
        send_all(conn_fd, &ack, sizeof(ack)) != 0) {
        return -1;
    }
	// 세부사항 길이가 정상이면서, 보내는데는 실패했다면 -1 반환
    if (detail_len > 0 && send_all(conn_fd, detail, detail_len) != 0) {
        return -1;
    }
	// 두 if를 통과했다면 패킷이 정상적으로 전송 되었으므로 0 반환
    return 0;
}

// 파일 컨텍스트 구조체
typedef struct {
    int active;						// 활성화 여부
    uint64_t job_id;				// 작업 id
    char dst_path[CSYNC_MAX_PATH];	// 목표 경로
    char tmp_path[CSYNC_MAX_PATH];	// wal을 작성할 임시 경로
    int tmp_fd;						// wal작성에 사용할 파일 디스크립터
    uint64_t expected_size;			// 예상 파일 크기
    uint64_t received_bytes;		// 수신한 바이트 수
    mode_t mode;					// 모드
    struct timespec mtime;			// 시간
	// 예상 최종 해시값(다이제스트)
    uint8_t expected_digest[CSYNC_HASH_RAW_LEN];
    csync_hash_ctx_t *hctx;			// 해시 컨텍스트 구조체
} recv_file_ctx_t;

// 수신 파일 컨텍스트 구조체 초기화
static void reset_recv_file_ctx(recv_file_ctx_t *rctx, int cleanup_tmp) {
	// 수신한 컨텍스트 구조체가 없다면 그대로 종료
    if (!rctx) {
        return;
    }
	// 컨텍스트 구조체에 정상 파일 디스크립터가 있다면
    if (rctx->tmp_fd >= 0) {
        close(rctx->tmp_fd); // 닫고
        rctx->tmp_fd = -1;	 // 포인터 정리
    }
	// 컨텍스트 구조체에 정상 해시 컨텍스트 구조체가 있다면
    if (rctx->hctx) {
        csync_hash_ctx_free(rctx->hctx); // 메모리 해제
        rctx->hctx = NULL;				 // 포인터 정리
    }
	// 임시 파일 경로가 정상이고, 존재한다면
    if (cleanup_tmp && rctx->tmp_path[0] != '\0') {
        unlink(rctx->tmp_path); // 임사파일 연결 해제
    }
	// 메모리 초기화(비우기)
    memset(rctx, 0, sizeof(*rctx));
    rctx->tmp_fd = -1; // 컨텍스트 구조체 임시 파일의 파일 디스크립터 포인터 정리
}

// 클라이언트 세션 처리
static void handle_client_session(int conn_fd, const csync_config_t *cfg) {
	// 수신 컨텍스트 파일 구조체 변수 선언, 메모리 비우고, 내부 파일 디스크립터 초기화
    recv_file_ctx_t rctx;
    memset(&rctx, 0, sizeof(rctx));
    rctx.tmp_fd = -1;

	// 청크 크기 + 4096바이트 크기의 페이로드 버퍼 메모리 할당. 실패시 종료
    uint8_t *payload_buf = malloc(CSYNC_CHUNK_SIZE + 4096U);
    if (!payload_buf) {
        close(conn_fd);
        return;
    }

	// 정지 플래그가 켜지지 않을 동안
    while (!g_srv_stop) {
		// 패킷 헤더를 받을 구조체 변수 선언
        csync_pkt_hdr_t net_hdr;
		// 클라이언트측의 요청을 받아옴
        int rstatus = recv_all(conn_fd, &net_hdr, sizeof(net_hdr));
		// 정상적으로 받아 왔다면 정상 종료
        if (rstatus == 1) {
            break;
        }
		// 받아오는데 실패했다면 종료
        if (rstatus != 0) {
            break;
        }
		// 둘 다 아니라면

        uint32_t magic = ntohl(net_hdr.magic);				// 매직 넘버를 받아옴
        uint16_t version = ntohs(net_hdr.version);			// 버전을 받아옴
        uint16_t msg_type = ntohs(net_hdr.msg_type);		// 메세지 종류를 받아옴
        uint64_t job_id = ntohll_u64(net_hdr.job_id);		// 작업 아이디를 받아옴
        uint32_t payload_len = ntohl(net_hdr.payload_len);	// 페이로드 길이를 받아옴

		// 매직 넘버나 버전이 사전 지정된 상수와 일치하지 않는다면
		// 클라이언트에 ack를 보냄(프로토콜 미스매치)
        if (magic != CSYNC_PROTO_MAGIC32 || version != CSYNC_PROTO_VERSION) {
            send_ack_frame(conn_fd, CSYNC_MSG_NACK, job_id, -1, "protocol mismatch");
            break;
        }

		// 페이로드 길이가 청크 크기 + 4096 바이트보다 크다면
		// 클라이언트에 ack를 보냄(페이로드가 너무 큼)
        if (payload_len > CSYNC_CHUNK_SIZE + 4096U) {
            send_ack_frame(conn_fd, CSYNC_MSG_NACK, job_id, -1, "payload too large");
            break;
        }

		// 페이로드가 존재하지만, 정상적으로는 받아오지 못했다면 루프 탈출
        if (payload_len > 0 && recv_all(conn_fd, payload_buf, payload_len) != 0) {
            break;
        }

		// 클라이언트측 메세지가 hello라면
		// 클라이언트에 ack를 보냄(hello, handshake)
        if (msg_type == CSYNC_MSG_HELLO) {
            send_ack_frame(conn_fd, CSYNC_MSG_ACK, job_id, 0, "hello ok");
		// 클라이언트측 메세지가 파일 메타 데이터라면
        } else if (msg_type == CSYNC_MSG_FILE_META) {
			// 수싵 파일 컨텍스트 리셋
            reset_recv_file_ctx(&rctx, 1);

			// 페이로드 길이가 지정된 메타 데이터 길이보다 짧다면
			// 클라이언트에 ack를 보냄(메타데이터가 짧음)
            if (payload_len < sizeof(csync_wire_file_meta_t)) {
                send_ack_frame(conn_fd, CSYNC_MSG_NACK, job_id, -1, "short meta");
                continue;
            }

			// 와이어 파일 메타데이터를 받을 구조체 변수 선언
            csync_wire_file_meta_t wmeta;
			// 페이로드 버퍼의 내용을 앞서 부른 구조체 변수에 복사
            memcpy(&wmeta, payload_buf, sizeof(wmeta));

            uint64_t fsize = ntohll_u64(wmeta.file_size);							// 파일 크기를 가져옴
            uint32_t mode = ntohl(wmeta.mode);										// 파일의 모드를 가져옴
            int64_t mtime_sec = (int64_t)ntohll_u64((uint64_t)wmeta.mtime_sec);		// 시간을 초단위로 가져옴
            int64_t mtime_nsec = (int64_t)ntohll_u64((uint64_t)wmeta.mtime_nsec);	// 시간을 나노초 단위로 가져옴
            uint32_t path_len = ntohl(wmeta.path_len);								// 경로 길이를 가져옴

			// 상대 경로를 가져올 변수 선언
            const char *rel_path_raw = (const char *)(payload_buf + sizeof(wmeta));
			// 메타데이터 크기 + 경로 길이 가 페이로드 크기보다 크거나,
			// 경로의 길이가 0이거나
			// 경로 길이가 경로 최대 길이 상수보다 크다면 
			// 클라이언트측에 ack를 보냄(타당하지 않은 경로)
            if (sizeof(wmeta) + path_len > payload_len || path_len == 0 ||
                path_len >= CSYNC_MAX_PATH) {
                send_ack_frame(conn_fd, CSYNC_MSG_NACK, job_id, -1, "invalid path_len");
                continue;
            }

			// 상대 경로 변수 선언, 메모리 복사로 받아오고, 끝자리 NULL로 정리
            char rel_path[CSYNC_MAX_PATH];
            memcpy(rel_path, rel_path_raw, path_len);
            rel_path[path_len] = '\0';

			// 상대 경로가 안전하지 못하다면
			// 클라이언트측에 ack를 보냄(안전하지 못한 상대 경로)
            if (!is_safe_rel_path(rel_path)) {
                send_ack_frame(conn_fd, CSYNC_MSG_NACK, job_id, -1, "unsafe relative path");
                continue;
            }

			// 목표 경로 출력, wal을 기록할 임시 경로 출력
            snprintf(rctx.dst_path, sizeof(rctx.dst_path), "%s/%s", cfg->dst_path, rel_path);
            snprintf(rctx.tmp_path, sizeof(rctx.tmp_path), "%s.csync.tmp.%ld.%llu",
                     rctx.dst_path, (long)getpid(), (unsigned long long)job_id);

            // 부모 디렉터리가 있는 상황을 보장
            if (ensure_parent_dirs(rctx.tmp_path) < 0) {
                send_ack_frame(conn_fd, CSYNC_MSG_NACK, job_id, errno, "mkdir parent failed");
                reset_recv_file_ctx(&rctx, 1);
                continue;
            }

			// 모드를 가져와 권한 조정
            mode_t cmode = (mode & 07777U) ? (mode & 07777U) : 0644U;
			// 임시 파일에 대한 권한을 조정해둔 대로 지정
            rctx.tmp_fd = open(rctx.tmp_path, O_WRONLY | O_CREAT | O_TRUNC, cmode);
			// 파일 디스크립터가 비정상이라면
			// 클라이언트측에 ack를 보냄(임시파일 생성 실패)
			// 수신 파일 컨텍스트 구조체 초기화 후 루프르 복귀
            if (rctx.tmp_fd < 0) {
                send_ack_frame(conn_fd, CSYNC_MSG_NACK, job_id, errno, "open tmp failed");
                reset_recv_file_ctx(&rctx, 1);
                continue;
            }

			// 해시 헤더 컨텍스트를 담을 변수 선언
			// 실패시 클라이언트측에 ack륿 보냄(해시 컨텍스트 할당 실패)
			// 수신 파일 컨텍스트 구조체 초기화 후 루프로 복귀
            rctx.hctx = csync_hash_ctx_new(cfg->hash_alg);
            if (!rctx.hctx) {
                send_ack_frame(conn_fd, CSYNC_MSG_NACK, job_id, -1, "hash ctx alloc failed");
                reset_recv_file_ctx(&rctx, 1);
                continue;
            }

			// 수신 파일 컨텍스트 구조체 초기화
            rctx.active = 1;
            rctx.job_id = job_id;
            rctx.expected_size = fsize;
            rctx.received_bytes = 0;
            rctx.mode = cmode;
            rctx.mtime.tv_sec = (time_t)mtime_sec;
            rctx.mtime.tv_nsec = (long)mtime_nsec;
            memcpy(rctx.expected_digest, wmeta.digest, sizeof(rctx.expected_digest));
		// 클라이언트측 메세지 타입이 메세지 파일 청크라면
        } else if (msg_type == CSYNC_MSG_FILE_CHUNK) {
			// 수신 파일 컨텍스트 활성화 여부, 임시파일 디스크립터 정상 여부가 거짓이라면
			// 클라이언트측에 ack를 보냄(활성화 된 파일이 없음)
            if (!rctx.active || rctx.tmp_fd < 0) {
                send_ack_frame(conn_fd, CSYNC_MSG_NACK, job_id, -1, "no active file");
                continue;
            }

			// offset 초기화, 작성해도 괜찮은지 여부 1로 초기롸 
            size_t off = 0;
            int write_ok = 1;
			// 페이로드 버퍼를 순회하면서
            while (off < payload_len) {
				// 임시파일에 버퍼 안 내용을 작성
                ssize_t w = write(rctx.tmp_fd, payload_buf + off, payload_len - off);
				// 정상 작성되었다면 offset 증가
                if (w > 0) {
                    off += (size_t)w;
				// 시그널 핸들러에 의한 비정상 종료라면 루프 재개
                } else if (w < 0 && errno == EINTR) {
                    continue;
				// 아니라면 더 쓰면 안되므로 루프 탈출
                } else {
                    write_ok = 0;
                    break;
                }
            }

			// 작성을 멈춰야 하거나 해시 업데이트에 실패했다면
			// 클라이언트측에 ack를 보냄(청크 작성 혹은 해싱 실패)
			// 수신 파일 컨텍스트 리셋
            if (!write_ok || csync_hash_update(rctx.hctx, payload_buf, payload_len) < 0) {
                send_ack_frame(conn_fd, CSYNC_MSG_NACK, job_id, errno, "chunk write/hash failed");
                reset_recv_file_ctx(&rctx, 1);
                continue;
            }

			// 모든게 정상이라면 수신한 바이트 수에 페이로드 길이 가산
            rctx.received_bytes += payload_len;
		// 클라이언트측 메세지 타입이 파일 끝이라면
        } else if (msg_type == CSYNC_MSG_FILE_END) {
			// 수신 파일 컨텍스트 활성화 여부, 임시파일 디스크립터 정상 여부가 거짓이라면
			// 클라이언트측에 ack를 보냄(끝이 활성화 된 파일이 없음)
            if (!rctx.active || rctx.tmp_fd < 0) {
                send_ack_frame(conn_fd, CSYNC_MSG_NACK, job_id, -1, "no active file on end");
                continue;
            }

			// 실제 해시 결과(다이제스트), 실제 해시 결과 길이 변수 초기화
            uint8_t actual_digest[CSYNC_MAX_DIGEST_LEN];
            size_t actual_len = 0;
			// 예상 해시 길이를 받아옴
            size_t expected_len = (cfg->hash_alg == CSYNC_HASH_SHA256)
                                      ? CSYNC_HASH_RAW_LEN
                                      : 8U;
			// 실제로 받아온 길이와 얘상 길이가 다르거나
			// 최종 해싱에 실패했거나
			// 예상 해싱 결과와 실제 해싱 결과가 다르다면
			// 클라이언트측에 ack를 보냄(무결성 검사 통과 실패)
			// 수신 파일 컨텍스트 리셋
            if (rctx.received_bytes != rctx.expected_size ||
                csync_hash_final(rctx.hctx, actual_digest, sizeof(actual_digest), &actual_len) < 0 ||
                !csync_digest_equals(rctx.expected_digest, expected_len,
                                     actual_digest, actual_len)) {
                send_ack_frame(conn_fd, CSYNC_MSG_NACK, job_id, EIO, "integrity check failed");
                reset_recv_file_ctx(&rctx, 1);
                continue;
            }

			// 임시 파일 기록, 파일 디스트립터를 닫고 포인터 정리
            fsync(rctx.tmp_fd);
            close(rctx.tmp_fd);
            rctx.tmp_fd = -1;

			// 임시 경로 이름->실제 경로 이름 변경
			// 실패시 클라이언트측에 ack를 보냄(이름 변경 실패)
			// 수신 파일 컨텍스트 리셋
            if (rename(rctx.tmp_path, rctx.dst_path) < 0) {
                send_ack_frame(conn_fd, CSYNC_MSG_NACK, job_id, errno, "rename failed");
                reset_recv_file_ctx(&rctx, 1);
                continue;
            }

			// 보존 모드라면 목표 경로를 지정한 모드로 변경
            if (cfg->preserve_mode) {
                chmod(rctx.dst_path, rctx.mode & 07777U);
            }
			// 보존 시간이 0이 아니라면
            if (cfg->preserve_times) {
				// 접근 시간 구조체 선언, 초기화, 수정
                struct timespec ts[2];
                ts[0].tv_sec = 0;
                ts[0].tv_nsec = UTIME_OMIT;
                ts[1] = rctx.mtime;
                utimensat(AT_FDCWD, rctx.dst_path, ts, AT_SYMLINK_NOFOLLOW);
            }

			// 다 아니라면 임시 파일이 갈 경로 끝자리 NULL로 초기화
			// 수신 파일 컨텍스트 리셋
			// 클라이언트측에 ack를 보냄(파일 커밋 성공)
            rctx.tmp_path[0] = '\0';
            reset_recv_file_ctx(&rctx, 0);
            send_ack_frame(conn_fd, CSYNC_MSG_ACK, job_id, 0, "file committed");
		// 클라이언트측에서 보낸 메세지의 타입이 삭제라면
        } else if (msg_type == CSYNC_MSG_DELETE) {
			// 페이로드의 길이가 정상인데, 최대 길이보다는 작다면
            if (payload_len > 0 && payload_len < CSYNC_MAX_PATH) {
				// 상대 경로 변수 선언, 페이로드 버퍼에서 경로를 가져오고 끝자리 NULL 지정 
                char rel_path[CSYNC_MAX_PATH];
                memcpy(rel_path, payload_buf, payload_len);
                rel_path[payload_len] = '\0';
				// 상대 경로가 안전하다면
                if (is_safe_rel_path(rel_path)) {
					// 목표 경로 출력
                    char target[CSYNC_MAX_PATH * 2];
                    snprintf(target, sizeof(target), "%s/%s", cfg->dst_path, rel_path);
					// 타겟 언링크에 성공 혹은 대상 파일이 없다면
					// 클라이언트측에 ack를 보냄(대상 파일 삭제됨)
                    if (unlink(target) == 0 || errno == ENOENT) {
                        send_ack_frame(conn_fd, CSYNC_MSG_ACK, job_id, 0, "deleted");
					// 아니라면 클라이언트측에 ack를 보냄(대상 파일 삭제 실패)
                    } else {
                        send_ack_frame(conn_fd, CSYNC_MSG_NACK, job_id, errno, "unlink failed");
                    }
				// 상대 경로가 안전하지 못하다면
				// 클라이언트측에 ack를 보냄(안전하지 못한 경로)
                } else {
                    send_ack_frame(conn_fd, CSYNC_MSG_NACK, job_id, -1, "unsafe delete path");
                }
            }
		// 클라이언트측에서 보낸 메세지의 타입이 종료라면
		// 클라이언트측에 메세지를 보냄(bye, handshake 종료)
        } else if (msg_type == CSYNC_MSG_BYE) {
            send_ack_frame(conn_fd, CSYNC_MSG_ACK, job_id, 0, "bye");
            break;
		// 전부 아니라면 클라이언트큭에 메세지를 보냄(메세지 타입이 이상함)
		} else {
            send_ack_frame(conn_fd, CSYNC_MSG_NACK, job_id, -1, "unknown msg_type");
        }
    }

	// 수신 파일 컨텍스트 리셋, 페이로드 버퍼 메모리 할당 해제, 파일 디스크립터 종료
    reset_recv_file_ctx(&rctx, 1);
    free(payload_buf);
    close(conn_fd);
}

// 서버를 실제로 동작시킬 함수
int csync_run_net_server(const csync_config_t *cfg) {
	// 설정 구조체가 없다면 그대로 종료
    if (!cfg) {
        return -1;
    }

	// sigaction 구조체 변수 선언, 0으로 초기화, 내용 채우기
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_srv_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

	// 수신 파일 디스크립터 변수 선언
	// 유닉스 소켓 경로 지정
    int listen_fd = -1;
    int use_unix = (cfg->unix_sock_path[0] != '\0');

	// 소켓 경로가 정상이라면
    if (use_unix) {
		// 수신 파일 디스크립터에 소켓 연결
        listen_fd = socket(AF_UNIX, SOCK_STREAM, 0);
		// 연결 실패시 종료
        if (listen_fd < 0) {
            perror("socket(AF_UNIX)");
            return -1;
        }
		// 설정 구조체에 있는 소켓 경로 연결 해제(사명을 다함)
        unlink(cfg->unix_sock_path);

		// 소켓 주고 구조체 변수 선언, 0으로 초기화, 내용 채우기
        struct sockaddr_un addr;
        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", cfg->unix_sock_path);

		// 소켓 바인드. 실패시 소켓을 닫고 종료
        if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
            perror("bind(AF_UNIX)");
            close(listen_fd);
            return -1;
        }
	// 소켓 경로에 문제가 있다면
    } else {
		// 수신 파일 디스크립터에 기본 소켓 연결. 실패시 에러 출력, 종료
        listen_fd = socket(AF_INET, SOCK_STREAM, 0);
        if (listen_fd < 0) {
            perror("socket(AF_INET)");
            return -1;
        }

		// 소켓 옵션 설정
        int opt = 1;
        setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

		// 소켓 주소 구조체 변수 선언, 0으로 채우기, 초기화
        struct sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_port = htons(cfg->remote_port ? cfg->remote_port : 9400U);

		// 설정의 원격 호스트가 이상하거나 주소가 0.0.0.0으로 들어왔다면
		// 사전 지정된 주소를 구조체 변수에 할당
        if (cfg->remote_host[0] == '\0' || strcmp(cfg->remote_host, "0.0.0.0") == 0) {
            addr.sin_addr.s_addr = htonl(INADDR_ANY);
		// 아니고, 주소 변환에 실패했다면
		// 에러 출력, 파일 디스크립터를 닫고, -1 반환 후 종료
        } else if (inet_pton(AF_INET, cfg->remote_host, &addr.sin_addr) != 1) {
            perror("inet_pton");
            close(listen_fd);
            return -1;
        }

		// 소켓을 바인딩. 실패시 에러 출력 후 디스크립터를 닫고 -1 반환 후 종료
        if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
            perror("bind(AF_INET)");
            close(listen_fd);
            return -1;
        }
    }

	// 클라이언트측에서 메시지를 받을 준비가 됨
    if (listen(listen_fd, 16) < 0) {
		// 실패했다면, 에러 출력, 디스크립터 닫기
        perror("listen");
        close(listen_fd);
		// 유닉스 소켓 경로에 문제가 있다면 링크 해제
        if (use_unix) {
            unlink(cfg->unix_sock_path);
        }
        return -1;
    }

	// 수신중 메세지 출력
    fprintf(stderr, "[net_server] listening on %s (dst=%s)\n",
            use_unix ? cfg->unix_sock_path : cfg->remote_host,
            cfg->dst_path);

	// 서버 정지 플래그가 켜지지 않을 동안
    while (!g_srv_stop) {
		// 클라이언트측에서 메세지를 받아옴
        int conn_fd = accept(listen_fd, NULL, NULL);
		// 받아오는데 실패했다면
        if (conn_fd < 0) {
			// 시그널 핸들러에 의한 일이라면 루프 재개
            if (errno == EINTR) {
                continue;
            }
			// 아니라면 수신 에러 메세지 출력 후 루프 탈춮
            perror("accept");
            break;
        }
		// 정상적으로 받아왔다면, 클라이언트 세션 처리
        handle_client_session(conn_fd, cfg);
    }

	// 서버 정지 플래그가 켜졌다면, 소켓을 닫고 유닉스 소켓 링크 해제, 정상 종료
    close(listen_fd);
    if (use_unix) {
        unlink(cfg->unix_sock_path);
    }
    return 0;
}
