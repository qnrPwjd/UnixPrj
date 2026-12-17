#!/usr/bin/env bash
set -euo pipefail

# 대용량 파일 및 mmap 임계치 경계 자동 검증 스크립트
CSYNC_BIN="${1:-./build/csync}"
TEST_DIR="/tmp/csync_mmap_test_$$"
SRC_DIR="$TEST_DIR/src"
DST_DIR="$TEST_DIR/dst"
WAL_FILE="$TEST_DIR/sync.wal"
THRESHOLD=262144  # 256KB로 낮춰 테스트 속도와 경계 검증을 함께 확보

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

echo "=== [1/5] 대용량 및 mmap 임계치 경계 파일 생성 ($TEST_DIR, threshold=$THRESHOLD) ==="
mkdir -p "$SRC_DIR" "$DST_DIR"

# 1) 임계치 미만 (threshold - 1 byte): 262143B
dd if=/dev/urandom of="$SRC_DIR/below_threshold.bin" bs=1 count=$((THRESHOLD - 1)) status=none

# 2) 임계치 정확히 일치 (threshold): 262144B
dd if=/dev/urandom of="$SRC_DIR/exact_threshold.bin" bs=1 count="$THRESHOLD" status=none

# 3) 임계치 초과 (threshold + 1 byte): 262145B
dd if=/dev/urandom of="$SRC_DIR/above_threshold.bin" bs=1 count=$((THRESHOLD + 1)) status=none

# 4) 멀티 청크 대용량 파일 (2MB)
dd if=/dev/urandom of="$SRC_DIR/large_2mb.bin" bs=1M count=2 status=none

echo "=== [2/5] csync 실행 ==="
"$CSYNC_BIN" local --src "$SRC_DIR" --dst "$DST_DIR" --workers 2 --mmap-threshold "$THRESHOLD" --journal "$WAL_FILE"

echo "=== [3/5] 파일 크기 및 SHA-256 무결성 검증 ==="
ALL_OK=1
for f in below_threshold.bin exact_threshold.bin above_threshold.bin large_2mb.bin; do
    src_f="$SRC_DIR/$f"
    dst_f="$DST_DIR/$f"

    if [[ ! -f "$dst_f" ]]; then
        echo "  [FAIL] 대상 파일 누락: $f"
        ALL_OK=0
        continue
    fi

    src_size=$(stat -c '%s' "$src_f")
    dst_size=$(stat -c '%s' "$dst_f")
    src_hash=$(sha256sum "$src_f" | awk '{print $1}')
    dst_hash=$(sha256sum "$dst_f" | awk '{print $1}')

    if [[ "$src_size" -eq "$dst_size" && "$src_hash" == "$dst_hash" ]]; then
        echo "  [PASS] $f (${src_size}B) - 크기 및 SHA-256 일치"
    else
        echo "  [FAIL] $f - 크기(${src_size} vs ${dst_size}) 또는 해시 불일치"
        ALL_OK=0
    fi
done

echo "=== [4/5] 잔여 임시 파일(.csync.tmp.*) 확인 ==="
LEFTOVER_TMP=$(find "$DST_DIR" -name "*.csync.tmp*" 2>/dev/null || true)
if [[ -n "$LEFTOVER_TMP" ]]; then
    echo "  [FAIL] 임시 파일 잔여: $LEFTOVER_TMP"
    ALL_OK=0
else
    echo "  [PASS] 임시 파일 잔여 없음"
fi

echo "=== [5/5] WAL 로그($WAL_FILE) 확인 ==="
if [[ -f "$WAL_FILE" ]]; then
    cat "$WAL_FILE"
    if grep -q "op=ABORT" "$WAL_FILE"; then
        echo "  [WARN] WAL에 op=ABORT가 포함되어 있습니다."
        ALL_OK=0
    fi
else
    echo "  [FAIL] WAL 파일 없음"
    ALL_OK=0
fi

if [[ "$ALL_OK" -eq 1 ]]; then
    echo "=== 최종 결과: [PASS] 대용량 및 mmap 임계치 경계 검증 완료 ==="
else
    echo "=== 최종 결과: [FAIL] 일부 항목 확인 필요 ==="
    exit 1
fi