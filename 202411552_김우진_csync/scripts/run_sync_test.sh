# Generate test tree, local/remote synchronization, validate innocence
#!/usr/bin/env bash
set -euo pipefail

BIN="${1:-./build/csync}"
WORK_DIR="/tmp/csync_smoke_$$"
SRC_DIR="$WORK_DIR/src"
DST_LOCAL="$WORK_DIR/dst_local"
DST_REMOTE="$WORK_DIR/dst_remote"
WAL_FILE="$WORK_DIR/sync.wal"
PORT=19400

cleanup() {
    if [[ -n "${SRV_PID:-}" ]] && kill -0 "$SRV_PID" 2>/dev/null; then
        kill -TERM "$SRV_PID" 2>/dev/null || true
        wait "$SRV_PID" 2>/dev/null || true
    fi
    rm -rf "$WORK_DIR"
}
trap cleanup EXIT

if [[ ! -x "$BIN" ]]; then
    echo "[ERROR] binary not found or not executable: $BIN" >&2
    exit 1
fi

mkdir -p "$SRC_DIR/nested" "$DST_LOCAL" "$DST_REMOTE"

printf "alpha content\n" > "$SRC_DIR/a.txt"
printf "beta executable\n" > "$SRC_DIR/nested/b.sh"
chmod 750 "$SRC_DIR/nested/b.sh"
dd if=/dev/urandom of="$SRC_DIR/large.bin" bs=1M count=2 status=none
ln -s a.txt "$SRC_DIR/a_link"

echo "[1/3] Running local sync..."
"$BIN" local \
    --src "$SRC_DIR" \
    --dst "$DST_LOCAL" \
    --workers 2 \
    --mmap-threshold 1048576 \
    --journal "$WAL_FILE"

echo "[2/3] Verifying local SHA-256 checksums..."
sha256sum "$SRC_DIR/a.txt" "$SRC_DIR/nested/b.sh" "$SRC_DIR/large.bin" \
    | sed "s|$SRC_DIR|$DST_LOCAL|g" \
    | sha256sum -c -

echo "[3/3] Running remote server + push sync..."
"$BIN" server --dst "$DST_REMOTE" --listen "127.0.0.1:$PORT" &
SRV_PID=$!
sleep 0.5

"$BIN" push --src "$SRC_DIR" --remote "127.0.0.1:$PORT"

sha256sum "$SRC_DIR/a.txt" "$SRC_DIR/nested/b.sh" "$SRC_DIR/large.bin" \
    | sed "s|$SRC_DIR|$DST_REMOTE|g" \
    | sha256sum -c -

echo "WAL tail:"
tail -n 10 "$WAL_FILE" || true
echo "[PASS] Smoke test succeeded."