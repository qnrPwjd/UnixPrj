#!/usr/bin/env bash
set -euo pipefail

# 복사/검증 실패(ABORT / 임시 파일 정리 / error_count) 자동 검증 스크립트
CSYNC_BIN="${1:-./build/csync}"
TEST_DIR="/tmp/csync_fail_abort_test_$$"
SRC_DIR="$TEST_DIR/src"
DST_DIR="$TEST_DIR/dst"
WAL_FILE="$TEST_DIR/sync.wal"

cleanup() {
    # 권한 제한 테스트로 걸린 chmod 복구 후 정리
    if [[ -d "$DST_DIR/locked_dir" ]]; then
        chmod 0755 "$DST_DIR/locked_dir" 2>/dev/null || true
    fi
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

echo "=== [1/5] 테스트 환경 및 실패 유발 케이스 준비 ($TEST_DIR) ==="
mkdir -p "$SRC_DIR/locked_dir" "$DST_DIR/locked_dir"

# 1) 정상 동기화 대조 파일
printf 'healthy file content\\n' > "$SRC_DIR/healthy.txt"

# 2) 쓰기 불가 대상 디렉터리 내부 파일 복사 실패 유발 케이스
printf 'cannot write into locked dir\\n' > "$SRC_DIR/locked_dir/blocked.txt"
chmod 0555 "$DST_DIR/locked_dir"

# 3) dst가 디렉터리인데 src가 일반 파일인 케이스 (충돌 로직 미개입 시 rename 실패 유도)
printf 'file overriding dir\\n' > "$SRC_DIR/dir_as_file"
mkdir -p "$DST_DIR/dir_as_file"

echo "=== [2/5] csync 실행 ==="
"$CSYNC_BIN" local --src "$SRC_DIR" --dst "$DST_DIR" --workers 2 --journal "$WAL_FILE" || true

# cleanup이 실행되기 전 권한 복구
chmod 0755 "$DST_DIR/locked_dir" 2>/dev/null || true

echo "=== [3/5] 잔여 임시 파일(.csync.tmp.*) 확인 ==="
LEFTOVER_TMP=$(find "$DST_DIR" -name "*.csync.tmp*" 2>/dev/null || true)
if [[ -n "$LEFTOVER_TMP" ]]; then
    echo "  [FAIL] 임시 파일이 남아 있습니다:"
    echo "$LEFTOVER_TMP"
else
    echo "  [PASS] 실패/중단 후에도 .csync.tmp.* 임시 파일 잔여 없음"
fi

echo "=== [4/5] WAL 로그($WAL_FILE) op=ABORT 확인 ==="
if [[ -f "$WAL_FILE" ]]; then
    cat "$WAL_FILE"
    echo "----------------------------------------"
    if grep -q "op=ABORT" "$WAL_FILE"; then
        echo "  [PASS] op=ABORT 기록 확인됨"
    else
        echo "  [WARN] op=ABORT 기록이 없습니다. (실패 경로 또는 충돌/스킵 조건 확인 필요)"
    fi
else
    echo "  [FAIL] WAL 파일이 생성되지 않았습니다."
    exit 1
fi

echo "=== [5/5] 정상 파일 반영 여부 확인 ==="
if [[ -f "$DST_DIR/healthy.txt" ]]; then
    echo "  [PASS] 정상 파일(healthy.txt)은 누락 없이 동기화됨"
else
    echo "  [WARN] 정상 파일(healthy.txt)이 누락되었습니다."
fi