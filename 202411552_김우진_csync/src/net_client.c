// Send remote push socket and recieve ACK
#define _POSIX_C_SOURCE 200809L

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>

#include "checksum.h"
#include "config.h"
#include "protocol.h"
#include "sync_job.h"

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

// 서버에 데이터를 보내는데 사용할 함수
static int send_all(int fd, const void *buf, size_t len) {
	// 버퍼의 내용을 가져오고, offset을 0으로 초기화
    const uint8_t *p = (const uint8_t *)buf;
    size_t off = 0;

	// 파일을 순회하면서
    while (off < len) {
		// 버퍼의 내용을 전송
        ssize_t s = send(fd, p + off, len - off, 0);
		// 성공적으로 전송했다면 offset증가
        if (s > 0) {
            off += (size_t)s;
		// 시그널 핸들러의 개입으로 전송이 실패했다면 루프 재개
        } else if (s < 0 && errno == EINTR) {
            continue;
		// 아니라면 종료(비정상)
        } else {
            return -1;
        }
    }
	// 버퍼 내용을 전송 완료했다면 종료(정상)
    return 0;
}

// 서버로부터 데이터를 받는데 사용할 함수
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
            return -1;
		// 시그널 핸들러에 의해 정지된다면
        } else if (errno == EINTR) {
            continue;
		// 다 아니라면 비정상 종료
        } else {
            return -1;
        }
    }
	// 데이터 수신이 끝나면 정상 종료
    return 0;
}

// 서버에 프레임을 전송
static int send_frame(int fd,
                      uint16_t msg_type,
                      uint64_t job_id,
                      const void *payload,
                      uint32_t payload_len) {
	// 패킷 헤더 구조체 변수 선언, 메모리 0으로 채우기, 구조체 내용 초기화
    csync_pkt_hdr_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic = htonl(CSYNC_PROTO_MAGIC32);
    hdr.version = htons(CSYNC_PROTO_VERSION);
    hdr.msg_type = htons(msg_type);
    hdr.job_id = htonll_u64(job_id);
    hdr.payload_len = htonl(payload_len);

	// 헤더 구조체 송신 실패시 -1 반환 후 종료
    if (send_all(fd, &hdr, sizeof(hdr)) != 0) {
        return -1;
    }
	// 페이로드 길이가 정상이고 페이로드가 NULL이 아니라면
    if (payload_len > 0 && payload != NULL) {
		// 페이로드를 전송하고, 실패한다면 -1 반환 후 종료
        if (send_all(fd, payload, payload_len) != 0) {
            return -1;
        }
    }
	// 정상 송신이 완료됨
    return 0;
}

// 서버로부터 ack 수신 대기
static int wait_for_ack(int fd, uint64_t expected_job_id, int32_t *out_status) {
	// 패킷 헤더 구조체 변수 선언
    csync_pkt_hdr_t net_hdr;
	// 헤더 구조체를 수신. 실패시 -1 반환 후 종료
    if (recv_all(fd, &net_hdr, sizeof(net_hdr)) != 0) {
        return -1;
    }

    uint32_t magic = ntohl(net_hdr.magic);				// 매직 넘버를 가져옴
    uint16_t version = ntohs(net_hdr.version);			// 버전 번호를 가져옴
    uint16_t msg_type = ntohs(net_hdr.msg_type);		// 메세지 타입을 가져옴
    uint64_t job_id = ntohll_u64(net_hdr.job_id);		// 작업 아이디를 가져옴
    uint32_t payload_len = ntohl(net_hdr.payload_len);	// 페이로드 크기를 가져옴

	// 매직 넘버가 지정값과 다르거나
	// 버전 번호가 지정값과 다르거나
	// 작업 아이디가 예상한 아이디와 다르다면
	// -1 반환 후 종료
    if (magic != CSYNC_PROTO_MAGIC32 || version != CSYNC_PROTO_VERSION ||
        job_id != expected_job_id) {
        return -1;
    }

	// 페이로드 길이가 와이어 ack의 크기보다 작다면 -1 반환 후 종료
    if (payload_len < sizeof(csync_wire_ack_t)) {
        return -1;
    }

	// 페이로드 크기에 해당하는 버퍼 메모리 할당. 실패시 -1 반환 후 종료
    uint8_t *buf = malloc(payload_len);
    if (!buf) {
        return -1;
    }

	// 서버로부터 전송된 내용을 수신, 실패시 버퍼 메모리 해제, -1 반환 후 종료
    if (recv_all(fd, buf, payload_len) != 0) {
        free(buf);
        return -1;
    }

	// 수신 와이어 ack 구조체 변수 선언, 버퍼에서 내용 할당
    csync_wire_ack_t ack;
    memcpy(&ack, buf, sizeof(ack));
	// ack에서 상태, 세부 내용 길이를 가져옴
    int32_t status = (int32_t)ntohl((uint32_t)ack.status_code);
    uint32_t detail_len = ntohl(ack.detail_len);

	// 밖으로 ack 로부터 받아온 상태를 내보냄
    if (out_status) {
        *out_status = status;
    }

	// 세부 사항 길이가 정상이고, ack의 크기와 세부사항 길이의 합이 페이로드 크기보다 작다면
    if (detail_len > 0 && sizeof(ack) + detail_len <= payload_len) {
		// 세부 사항을 기록할 변수 선언
        char detail[256];
		// 복사할 길이는 최대 char 256자 까지
        size_t copy_len = detail_len < sizeof(detail) - 1 ? detail_len : sizeof(detail) - 1;
		// ack와 버퍼로부터 세부사항을 복사해 옴
        memcpy(detail, buf + sizeof(ack), copy_len);
		// 마지막 글자 NULL지정
        detail[copy_len] = '\0';
		// 메세지 종류가 부정 ack(수신 실패, 수신 거부)라면 에러 메세지 출력
        if (msg_type == CSYNC_MSG_NACK || status != 0) {
            fprintf(stderr, "[net_client] server NACK (job=%llu, status=%d): %s\n",
                    (unsigned long long)job_id, status, detail);
        }
    }

	// 버퍼 메모리 해제
    free(buf);
	// 메세지 타입이 ack 정상 수신이고, status도 정상이라면 0을, 둘 중 하나라도 문제라면 -1 반환 후 종료
    return (msg_type == CSYNC_MSG_ACK && status == 0) ? 0 : -1;
}

// 네트워크 연결
int csync_net_connect(const csync_config_t *cfg) {
	// 설정 구조체가 정상이라면 통과
    if (!cfg) {
        return -1;
    }

	// 파일 디스크립터 선언
    int fd = -1;
	// 유닉스 소켓 경로 끝자리 NULL 지정 후 소켓 연결. 실패시 에러 출력 후 -1 반환
    if (cfg->unix_sock_path[0] != '\0') {
        fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd < 0) {
            perror("socket(AF_UNIX)");
            return -1;
        }

		// 소켓 주소 구조체 변수 선언, 0으로 채우기, 초기화
        struct sockaddr_un addr;
        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", cfg->unix_sock_path);

		// 서버에 연결 요청. 실패시 에러 출력, 소켓을 닫고 -1 반환
        if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
            perror("connect(AF_UNIX)");
            close(fd);
            return -1;
        }
    } else {
		// 아니라면 지정해 둔 소켓 생성, 실패시 에러 출력, 소켓을 닫고 -1 반환
        fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) {
            perror("socket(AF_INET)");
            return -1;
        }

		// 소켓 주소 구조체 변수 선언, 0으로 채우기, 초기화
        struct sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_port = htons(cfg->remote_port ? cfg->remote_port : 9400U);

		// 호스트 주소를 받아오고, 잘못되었다면 기본값(127.0.0.1)로 지정
        const char *host = (cfg->remote_host[0] != '\0') ? cfg->remote_host : "127.0.0.1";
		// 주소 변환. 실패시 에러 출력, 소켓 연결 해제, -1 반환
        if (inet_pton(AF_INET, host, &addr.sin_addr) != 1) {
            perror("inet_pton");
            close(fd);
            return -1;
        }

		// 소켓 연결 요청. 실패시 에러 출력, 소켓을 닫고, -1 반환
        if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
            perror("connect(AF_INET)");
            close(fd);
            return -1;
        }
    }

	// 프레임 전송. 실패시 소켓을 닫고 -1 반환
    if (send_frame(fd, CSYNC_MSG_HELLO, 0ULL, NULL, 0) != 0) {
        close(fd);
        return -1;
    }

	// 서버로부터 ack응답을 대기. 
	// 실패시 handshake를 실패했음을 알리고, 디스크립터를 닫고 -1 반환.
    int32_t st = -1;
    if (wait_for_ack(fd, 0ULL, &st) != 0) {
        fprintf(stderr, "[net_client] HELLO handshake failed\n");
        close(fd);
        return -1;
    }

	// 연결된 소켓(파일 디스크립터)를 반환
    return fd;
}

// 서버에 파일 전송
int csync_net_send_file(int sock_fd,
                        const csync_config_t *cfg,
                        uint64_t job_id,
                        const char *src_full_path,
                        const csync_file_meta_t *meta) {
	// 소켓에 문제가 있거나
	// 설정 구조체에 문제가 있거나
	// 출발 경로에 문제가 있거나
	// 메타 데이터 구조체에 문제가 있다면 -1 반환 후 종료
    if (sock_fd < 0 || !cfg || !src_full_path || !meta) {
        return -1;
    }

	// 경로가 없거나 경로 길이가 최대치를 넘는다면 -1 반환 후 종료
    size_t path_len = strlen(meta->rel_path);
    if (path_len == 0 || path_len >= CSYNC_MAX_PATH) {
        return -1;
    }

	// 파일을 읽기 전용으로 열고, 문제가 있다면 에러 출력, -1 반환 후 종료
    int fd = open(src_full_path, O_RDONLY);
    if (fd < 0) {
        perror("open(net_client src)");
        return -1;
    }

	// 다이제스트 변수, 다이제스트 길이 변수, mmap크기 제한 선언
    uint8_t digest[CSYNC_MAX_DIGEST_LEN];
    size_t digest_len = 0;
    size_t threshold = (cfg->mmap_threshold > 0) ? cfg->mmap_threshold : CSYNC_MMAP_THRESHOLD;

	// 파일 디스크립터 해싱. 실패시 디스크립터를 닫고 -1 반환
    if (csync_hash_fd(cfg->hash_alg, fd, (size_t)meta->size, threshold,
                      digest, sizeof(digest), &digest_len) < 0) {
        close(fd);
        return -1;
    }

	// 파일 시작 위치 조정. 실패시 에러 출력, 파일 디스크립터를 닫고 -1 반환 후 종료
    if (lseek(fd, 0, SEEK_SET) < 0) {
        perror("lseek(net_client src)");
        close(fd);
        return -1;
    }

    // 1) FILE_META 전송
	// 메타데이터 페이로드 길이를 가져오고, 해당 크기의 메타데이터 버퍼 메모리를 할당
    size_t meta_payload_len = sizeof(csync_wire_file_meta_t) + path_len;
    uint8_t *meta_buf = malloc(meta_payload_len);
    if (!meta_buf) {
        close(fd);
        return -1;
    }

	// 와이어 파일 메타데이터 구조체 선언, 0으로 채우기, 초기화
    csync_wire_file_meta_t wmeta;
    memset(&wmeta, 0, sizeof(wmeta));
    wmeta.file_size = htonll_u64(meta->size);
    wmeta.mode = htonl((uint32_t)(meta->mode & 07777U));
    wmeta.mtime_sec = (int64_t)htonll_u64((uint64_t)meta->mtime.tv_sec);
    wmeta.mtime_nsec = (int64_t)htonll_u64((uint64_t)meta->mtime.tv_nsec);
    wmeta.path_len = htonl((uint32_t)path_len);

	// 다이제스트 길이 사본을 만듦. 지정된 길이를 넘어가지는 않음.
    size_t copy_digest_len = (digest_len < sizeof(wmeta.digest))
                                 ? digest_len
                                 : sizeof(wmeta.digest);
	// 메타데이터 구조체에 다이제스트를 저장
    memcpy(wmeta.digest, digest, copy_digest_len);
	// 메타데이터 버퍼에 구조체를 넣음
    memcpy(meta_buf, &wmeta, sizeof(wmeta));
	// 구조체 이후 자리에 상대 경로까지 추가
    memcpy(meta_buf + sizeof(wmeta), meta->rel_path, path_len);

	// 서버에 프레임 전송. 실패시 버퍼 메모리 할당 해제, 파일을 닫고 -1 반환 후 종료
    if (send_frame(sock_fd, CSYNC_MSG_FILE_META, job_id,
                   meta_buf, (uint32_t)meta_payload_len) != 0) {
        free(meta_buf);
        close(fd);
        return -1;
    }
	// 프레임이 전송되었으니 버퍼를 비움
    free(meta_buf);

    // 2) FILE_CHUNK 스트리밍 전송
	// 청크 버퍼 메모리 할당. 실패시 파일을 닫고 -1 반환
    uint8_t *chunk_buf = malloc(CSYNC_CHUNK_SIZE);
    if (!chunk_buf) {
        close(fd);
        return -1;
    }

    int rc = -1;
    for (;;) {
		// 파일의 내용을 읽어옴
        ssize_t r = read(fd, chunk_buf, CSYNC_CHUNK_SIZE);
		// 정상적으로 읽어 왔디면 프레임 전송, cleanup으로 이동
        if (r > 0) {
            if (send_frame(sock_fd, CSYNC_MSG_FILE_CHUNK, job_id,
                           chunk_buf, (uint32_t)r) != 0) {
                goto cleanup;
            }
		// 파일이 끝났다면 루프도 끝남
        } else if (r == 0) {
            break;
		// 시그널 핸들러에 의한 종료라면 루프 재개
		} else if (errno == EINTR) {
            continue;
		// 다른 요인에 의한 종료라면 에러 출력 후 cleanup으로 이동
        } else {
            perror("read(net_client)");
            goto cleanup;
        }
    }

    // 3) FILE_END 전송 및 서버 무결성 검증 ACK 대기
	// 파일이 끝났다는 것을 알리는 프레임 전송, 실패시 cleanup으로 이동
    if (send_frame(sock_fd, CSYNC_MSG_FILE_END, job_id, NULL, 0) != 0) {
        goto cleanup;
    }

	// ack의 상태를 받을 변수를 선언
    int32_t ack_status = -1;
	// ack 대기. 정상이 아니라면 cleanup으로 이동 
    if (wait_for_ack(sock_fd, job_id, &ack_status) != 0) {
        goto cleanup;
    }

	// 정상 종료 플래그
    rc = 0;

cleanup:
	// 청크 버퍼를 비우고, 파일을 닫고, 플래그를 반환
    free(chunk_buf);
    close(fd);
    return rc;
}

// 서버와 연결 해제
void csync_net_close(int sock_fd, uint64_t job_id) {
	// 소켓의 연결이 이미 끊어져 있다면 그대로 종료
    if (sock_fd < 0) {
        return;
    }
	// 서버에 연결을 끊는 프레임을 전송. 실패시 다시 ack 대기 
    if (send_frame(sock_fd, CSYNC_MSG_BYE, job_id, NULL, 0) == 0) {
        wait_for_ack(sock_fd, job_id, NULL);
    }
	// 소켓을 닫음
    close(sock_fd);
}
