// Definition of remote socket frame header and message type

#ifndef CSYNC_PROTOCOL_H
#define CSYNC_PROTOCOL_H

#include <stdint.h>

// 매직 넘버
#define	CSYNC_PROTO_MAGIC   0x4353594E55U
#define CSYNC_PROTO_MAGIC32 0x43535931U
#define CSYNC_PROTO_VERSION 1U

// 메세지 타입 정의
typedef enum{
    CSYNC_MSG_HELLO = 1,
    CSYNC_MSG_FILE_META,
    CSYNC_MSG_FILE_CHUNK,
    CSYNC_MSG_FILE_END,
    CSYNC_MSG_ATTR_SYNC,
    CSYNC_MSG_DELETE,
    CSYNC_MSG_ACK,
    CSYNC_MSG_NACK,
    CSYNC_MSG_BYE
} csync_msg_type_t;

// 메모리 정렬 단위 지정
#pragma pack(push, 1)

// 패킷 헤더 구조체
typedef struct{
    // 매직 넘버
    uint32_t magic;
    // 버전
    uint16_t version;
    // 메세지 종류
    uint16_t msg_type;
    // 작업 아이디
    uint64_t job_id;
    // 페이로드 길이
    uint32_t payload_len;
} csync_pkt_hdr_t;

// 통신에 보낼 파일 구조체
typedef struct{
    // 파일 크기
    uint64_t file_size;
    // 모드
    uint32_t mode;
    // 시간 (초 단위)
    int64_t mtime_sec;
    // 시간 (나노초 단위)
    int64_t mtime_nsec;
    // 경로 길이
    uint32_t path_len;
    // 요약 내용
    uint8_t digest[32];
} csync_wire_file_meta_t;

// ack구조체
typedef struct{
    // 상태 코드
    int32_t status_code;
    // 세부사항 길이
    uint32_t detail_len;
} csync_wire_ack_t;

// 메모리 정렬 단위 지정 해제
#pragma pack(pop)

#endif
