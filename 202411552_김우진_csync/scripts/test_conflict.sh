#!/usr/bin/env bash
set -euo pipefail

# 충돌(CONFLICT) 감지 및 기록 자동 검증 스크립트
CSYNC_BIN="${1:-./build/csync}"
TEST_DIR="/tmp/csync_conflict_test_$$"
SRC_DIR="$TEST_DIR/src"
DST_DIR="$TEST_DIR/dst"
WAL_FILE="$TEST_DIR/sync.wal"
#WAL_FILE="/tmp/sync.wal"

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

echo "=== [1/5] 테스트 환경 및 파일 준비 ($TEST_DIR) ==="
mkdir -p "$SRC_DIR/nested" "$DST_DIR/nested"

# 1) 정상 동기화 대상 파일 (src에만 존재)
echo "normal file content" > "$SRC_DIR/normal.txt"

# 2) 양쪽 내용이 다른 일반 파일 충돌 후보 (src vs dst 서로 다른 내용 & mtime)
echo "source version v1" > "$SRC_DIR/nested/conflict_file.txt"
touch -d "2026-12-06 10:00:00" "$SRC_DIR/nested/conflict_file.txt"

echo "destination version modified locally" > "$DST_DIR/nested/conflict_file.txt"
touch -d "2026-12-06 10:05:00" "$DST_DIR/nested/conflict_file.txt"

# 3) 엔트리 타입 불일치 충돌 후보 (src는 일반 파일, dst는 디렉터리)
echo "file in src" > "$SRC_DIR/type_mismatch"
mkdir -p "$DST_DIR/type_mismatch"

echo "=== [2/5] csync 실행 ==="
"$CSYNC_BIN" local \
    --src "$SRC_DIR" \
    --dst "$DST_DIR" \
    --workers 2 \
    --journal "$WAL_FILE"

echo "=== [3/5] WAL 로그($WAL_FILE) 확인 ==="
if [[ -f "$WAL_FILE" ]]; then
    cat "$WAL_FILE"
    echo "----------------------------------------"
    if grep -q "op=CONFLICT" "$WAL_FILE"; then
        echo "  [PASS] op=CONFLICT 기록 확인됨"
    else
        echo "  [WARN] op=CONFLICT 기록이 없습니다. (현재 코드가 덮어쓰기 또는 ABORT로 처리했는지 확인 필요)"
    fi
else
    echo "  [FAIL] WAL 파일이 생성되지 않았습니다."
    exit 1
fi

echo "=== [4/5] 대상 디렉터리 상태 확인 ==="
echo "- normal.txt 존재 여부: $( [[ -f "$DST_DIR/normal.txt" ]] && echo "OK" || echo "MISSING" )"
echo "- conflict_file.txt 내용: $(cat "$DST_DIR/nested/conflict_file.txt")"
echo "- type_mismatch 타입: $( [[ -d "$DST_DIR/type_mismatch" ]] && echo "DIR" || echo "FILE" )"

echo "=== [5/5] 테스트 완료 ==="
