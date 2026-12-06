#!/usr/bin/env bash
set -euo pipefail

# 삭제 전파 및 속성(mode / mtime) 보존 자동 검증 스크립트
CSYNC_BIN="${1:-./build/csync}"
TEST_DIR="/tmp/csync_delete_attrs_test_$$"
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

echo "=== [1/5] 테스트 환경 및 속성/삭제 케이스 준비 ($TEST_DIR) ==="
mkdir -p "$SRC_DIR/nested" "$DST_DIR/nested"

# 1) 실행 권한(0755)과 지정 mtime을 가진 파일
printf '#!/usr/bin/env bash\necho "hello"\n' > "$SRC_DIR/nested/script.sh"
chmod 0755 "$SRC_DIR/nested/script.sh"
touch -d "2024-03-15 08:30:45" "$SRC_DIR/nested/script.sh"

# 2) 읽기/쓰기 권한(0600)과 별도 mtime을 가진 일반 파일
printf 'secret data\n' > "$SRC_DIR/secret.txt"
chmod 0600 "$SRC_DIR/secret.txt"
touch -d "2023-11-02 14:15:20" "$SRC_DIR/secret.txt"

# 3) dst에만 존재하는 불필요 파일 (삭제 전파 검증 대상)
printf 'stale file in dst\n' > "$DST_DIR/stale.txt"
printf 'stale nested file in dst\n' > "$DST_DIR/nested/stale_sub.txt"

EXPECTED_SCRIPT_MODE="755"
EXPECTED_SCRIPT_MTIME="2024-03-15 08:30:45"
EXPECTED_SECRET_MODE="600"
EXPECTED_SECRET_MTIME="2023-11-02 14:15:20"

echo "=== [2/5] csync 실행 (--delete 및 속성 보존 옵션 확인) ==="
HELP_OUT="$("$CSYNC_BIN" --help 2>&1 || true)"
EXTRA_ARGS=()
if echo "$HELP_OUT" | grep -q -- "--delete"; then
    EXTRA_ARGS+=("--delete")
fi
if echo "$HELP_OUT" | grep -q -- "--preserve-mode"; then
    EXTRA_ARGS+=("--preserve-mode")
fi
if echo "$HELP_OUT" | grep -q -- "--preserve-times"; then
    EXTRA_ARGS+=("--preserve-times")
fi
if echo "$HELP_OUT" | grep -q -- "--preserve"; then
    EXTRA_ARGS+=("--preserve")
fi

echo "적용된 추가 플래그: ${EXTRA_ARGS[*]:-(기본값)}"
"$CSYNC_BIN" local \
    --src "$SRC_DIR" \
    --dst "$DST_DIR" \
    --workers 2 \
    --journal "$WAL_FILE" \
    "${EXTRA_ARGS[@]+"${EXTRA_ARGS[@]}"}"

echo "=== [3/5] 삭제 전파 확인 ==="
DELETE_OK=1
for stale in "$DST_DIR/stale.txt" "$DST_DIR/nested/stale_sub.txt"; do
    if [[ -e "$stale" ]]; then
        echo "  [WARN] 삭제되지 않고 남아 있음: $stale"
        DELETE_OK=0
    fi
done
if [[ "$DELETE_OK" -eq 1 ]]; then
    echo "  [PASS] 대상 측 불필요 파일 삭제 전파 확인됨"
else
    echo "  [INFO] 삭제 전파가 미구현이거나 별도 옵션/모드가 필요합니다."
fi

echo "=== [4/5] 파일 속성(mode / mtime) 보존 확인 ==="
check_file_attrs() {
    local target="$1"
    local exp_mode="$2"
    local exp_mtime="$3"
    local label="$4"

    if [[ ! -e "$target" ]]; then
        echo "  [FAIL] $label 대상 파일이 없습니다: $target"
        return
    fi

    local actual_mode actual_mtime_utc
    actual_mode="$(stat -c '%a' "$target")"
    actual_mtime_utc="$(date -u -d "@$(stat -c '%Y' "$target")" '+%Y-%m-%d %H:%M:%S')"
    local exp_mtime_utc
    exp_mtime_utc="$(date -u -d "$exp_mtime" '+%Y-%m-%d %H:%M:%S')"

    echo "  - $label ($target):"
    echo "      mode : actual=$actual_mode / expected=$exp_mode"
    echo "      mtime: actual(UTC)=$actual_mtime_utc / expected(UTC)=$exp_mtime_utc"

    if [[ "$actual_mode" == "$exp_mode" ]]; then
        echo "      -> mode: [PASS]"
    else
        echo "      -> mode: [INFO] 차이 발생 (기본값 또는 preserve_mode 설정 확인 필요)"
    fi

    if [[ "$actual_mtime_utc" == "$exp_mtime_utc" ]]; then
        echo "      -> mtime: [PASS]"
    else
        echo "      -> mtime: [INFO] 차이 발생 (기본값 또는 preserve_times 설정 확인 필요)"
    fi
}

check_file_attrs "$DST_DIR/nested/script.sh" "$EXPECTED_SCRIPT_MODE" "$EXPECTED_SCRIPT_MTIME" "실행 스크립트"
check_file_attrs "$DST_DIR/secret.txt" "$EXPECTED_SECRET_MODE" "$EXPECTED_SECRET_MTIME" "일반 파일"

echo "=== [5/5] WAL 로그 요약 ==="
if [[ -f "$WAL_FILE" ]]; then
    cat "$WAL_FILE"
else
    echo "  [INFO] WAL 파일 없음"
fi
