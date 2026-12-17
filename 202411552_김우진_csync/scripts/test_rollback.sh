#!/usr/bin/env bash
set -euo pipefail

# 중단 롤백(SIGINT / SIGTERM) 자동 검증 스크립트
CSYNC_BIN="${1:-./build/csync}"
TEST_DIR="/tmp/csync_rollback_test_$$"
SRC_DIR="$TEST_DIR/src"
DST_DIR="$TEST_DIR/dst"
WAL_FILE="$TEST_DIR/sync.wal"

cleanup() {
    if [[ -n "${CSYNC_PID:-}" ]] && kill -0 "$CSYNC_PID" 2>/dev/null; then
        kill -9 "$CSYNC_PID" 2>/dev/null || true
    fi
    rm -rf "$TEST_DIR"
}
trap cleanup EXIT

if [[ ! -x "$CSYNC_BIN" ]]; then
    echo "[ERROR] 실행 파일을 찾을 수 없습니다: $CSYNC_BIN"
    echo "사용법: $0 [./build/csync 경로]"
    exit 1
fi

echo "=== [1/5] 테스트 환경 및 파일 생성 ($TEST_DIR) ==="
mkdir -p "$SRC_DIR/nested" "$DST_DIR"

# 중단 신호를 보낼 시간을 확보하기 위해 1MB 파일 30개 생성
for i in $(seq -w 1 40); do
    dd if=/dev/urandom of="$SRC_DIR/nested/file_${i}.bin" bs=1M count=1 status=none
done

echo "=== [2/5] csync 백그라운드 실행 ==="
"$CSYNC_BIN" local \
    --src "$SRC_DIR" \
    --dst "$DST_DIR" \
    --workers 2 \
    --mmap-threshold 1048576 \
    --journal "$WAL_FILE" &
CSYNC_PID=$!

# 복사 작업이 진행 중(IN_PROGRESS)일 타이밍 대기
sleep 0.05

echo "=== [3/5] SIGINT 전송 및 프로세스 종료 대기 (PID=$CSYNC_PID) ==="
if kill -0 "$CSYNC_PID" 2>/dev/null; then
    kill -INT "$CSYNC_PID"
    wait "$CSYNC_PID" || true
else
    echo "[WARN] SIGINT 전송 전에 이미 완료되었습니다. 파일 수나 sleep 시간을 조절해 보세요."
fi

# 자식 프로세스 정리 대기
sleep 0.3

echo "=== [4/5] 검증 결과 확인 ==="
echo "1) 잔여 프로세스 확인:"
if pgrep -af "$CSYNC_BIN" | grep -v "$$" >/dev/null 2>&1; then
    echo "  [FAIL] 아직 살아있는 csync 프로세스가 있습니다:"
    pgrep -af "$CSYNC_BIN"
else
    echo "  [PASS] 잔여 csync 프로세스 없음"
fi

echo "2) 잔여 임시 파일(.csync.tmp.*) 확인:"
LEFTOVER_TMP=$(find "$DST_DIR" -name "*.csync.tmp*" 2>/dev/null || true)
if [[ -n "$LEFTOVER_TMP" ]]; then
    echo "  [FAIL] 임시 파일이 남아 있습니다:"
    echo "$LEFTOVER_TMP"
else
    echo "  [PASS] 임시 파일 모두 정리됨"
fi

echo "3) WAL 로그($WAL_FILE) 롤백 기록 확인:"
if [[ -f "$WAL_FILE" ]]; then
    cat "$WAL_FILE"
    echo "----------------------------------------"
    if grep -q "op=ROLLBACK" "$WAL_FILE"; then
        echo "  [PASS] op=ROLLBACK 기록 확인됨"
    else
        echo "  [INFO] op=ROLLBACK 미기록 (진행 중 노드가 없었거나 시그널 도달 전 완료됨)"
    fi
else
    echo "  [FAIL] WAL 파일이 생성되지 않았습니다."
fi

echo "=== [5/5] 테스트 완료 ==="
