#!/usr/bin/env bash
# Starts the server on a temporary port and verifies its behavior.
cd "$(dirname "$0")/.." || exit 1
PORT=${PORT:-8099}
URL="http://127.0.0.1:$PORT"
fail=0

./server "$PORT" >/dev/null &
PID=$!
trap 'kill "$PID" 2>/dev/null' EXIT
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
