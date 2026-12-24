#!/usr/bin/env bash
# Starts the server on a temporary port and verifies its behavior.
cd "$(dirname "$0")/.." || exit 1
PORT=${PORT:-8099}
URL="http://127.0.0.1:$PORT"
fail=0

cleanup() {
    kill "$PID" 2>/dev/null || true
    wait "$PID" 2>/dev/null || true
    rm -f www/escape_link www/escape_dir www/large_test.bin
}
trap cleanup EXIT

./server "$PORT" >/dev/null &
PID=$!
sleep 0.5
kill -0 "$PID" 2>/dev/null || { echo "Server failed to start (port $PORT may be in use)"; exit 1; }

check() { # name, expected status code, curl args...
    local name=$1 want=$2 got
    shift 2
    got=$(curl -m 3 -s -o /dev/null -w '%{http_code}' "$@")
    if [ "$got" = "$want" ]; then
        echo "OK   $name ($got)"
    else
        echo "FAIL $name: expected $want, got $got"
        fail=1
    fi
}

check "home page"       200 "$URL/"
check "css file"        200 "$URL/style.css"
check "query string"    200 "$URL/?a=1"
check "missing file"    404 "$URL/nonexistent"
check "path traversal"  403 --path-as-is "$URL/../Makefile"
check "POST"            405 -X POST "$URL/"
check "malformed req"   400 --request-target malformed "$URL/"
check "missing Host"    400 -H "Host:" "$URL/"

check_raw() { # name, expected status code, raw HTTP request
    local name=$1 want=$2 raw=$3 got
    exec 4<>"/dev/tcp/127.0.0.1/$PORT"
    printf '%b' "$raw" >&4
    got=$(head -n 1 <&4 | awk '{print $2}')
    exec 4>&-
    if [ "$got" = "$want" ]; then
        echo "OK   $name ($got)"
    else
        echo "FAIL $name: expected $want, got $got"
        fail=1
    fi
}

check_raw "invalid HTTP version" 400 "GET / HTTP/1.9\r\nHost: localhost\r\n\r\n"
check_raw "malformed header"     400 "GET / HTTP/1.1\r\nHost: localhost\r\nBadHeader\r\n\r\n"
check_raw "extra request token"  400 "GET / HTTP/1.1 EXTRA\r\nHost: localhost\r\n\r\n"
check_raw "duplicate Host"       400 "GET / HTTP/1.1\r\nHost: a\r\nHost: b\r\n\r\n"

# Symlink escaping document root must be rejected with 403
ln -s ../Makefile www/escape_link
check "symlink escape"  403 "$URL/escape_link"

# Intermediate directory symlink must also be rejected with 403
ln -s .. www/escape_dir
check "symlink dir"     403 "$URL/escape_dir/Makefile"

# Large file transfer (> 64KB)
dd if=/dev/zero of=www/large_test.bin bs=1024 count=128 status=none
got_bytes=$(curl -m 5 -s "$URL/large_test.bin" | wc -c)
if [ "$got_bytes" -eq 131072 ]; then
    echo "OK   large file (131072 bytes)"
else
    echo "FAIL large file: expected 131072 bytes, got $got_bytes"
    fail=1
fi

# A silent connection must not block other clients
exec 3<>"/dev/tcp/127.0.0.1/$PORT"
check "with silent client" 200 "$URL/"
exec 3>&-

ok=$(seq 100 | xargs -P 20 -I{} curl -m 3 -s -o /dev/null -w '%{http_code}\n' "$URL/" | grep -c '^200$')
if [ "$ok" -eq 100 ]; then
    echo "OK   100 requests (20 parallel)"
else
    echo "FAIL parallel requests: $ok/100"
    fail=1
fi

exit "$fail"
