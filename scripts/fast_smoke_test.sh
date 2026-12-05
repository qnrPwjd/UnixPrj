# 1) 테스트 디렉토리 준비
rm -rf /tmp/csync_test && mkdir -p /tmp/csync_test/src/sub /tmp/csync_test/dst_local /tmp/csync_test/dst_remote
echo "hello unix" > /tmp/csync_test/src/hello.txt
echo "sub file"   > /tmp/csync_test/src/sub/item.log
chmod 755 /tmp/csync_test/src/sub/item.log
ln -s hello.txt /tmp/csync_test/src/link.txt

# 2) 로컬 동기화 실행 + 저널 확인
./build/csync local \
  --src /tmp/csync_test/src \
  --dst /tmp/csync_test/dst_local \
  --workers 2 \
  --journal /tmp/csync_test/local.wal
cat /tmp/csync_test/local.wal

# 3) 원격 서버 & 클라이언트(push) 테스트
./build/csync server --dst /tmp/csync_test/dst_remote --listen 127.0.0.1:9400 &
SRV_PID=$!
sleep 0.5
./build/csync push --src /tmp/csync_test/src --remote 127.0.0.1:9400
kill -TERM "$SRV_PID"
wait "$SRV_PID" 2>/dev/null || true