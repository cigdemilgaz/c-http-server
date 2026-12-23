#!/usr/bin/env bash
# Sunucuyu geçici bir portta başlatır ve davranışını doğrular.
cd "$(dirname "$0")/.." || exit 1
PORT=${PORT:-8099}
URL="http://127.0.0.1:$PORT"
fail=0

./server "$PORT" >/dev/null &
PID=$!
trap 'kill "$PID" 2>/dev/null' EXIT
sleep 0.5
kill -0 "$PID" 2>/dev/null || { echo "Sunucu başlamadı (port $PORT dolu olabilir)"; exit 1; }

check() { # ad, beklenen kod, curl argümanları...
    local name=$1 want=$2 got
    shift 2
    got=$(curl -m 3 -s -o /dev/null -w '%{http_code}' "$@")
    if [ "$got" = "$want" ]; then
        echo "OK   $name ($got)"
    else
        echo "FAIL $name: beklenen $want, gelen $got"
        fail=1
    fi
}

check "ana sayfa"       200 "$URL/"
check "css dosyası"     200 "$URL/style.css"
check "query string"    200 "$URL/?a=1"
check "olmayan dosya"   404 "$URL/yok"
check "path traversal"  403 --path-as-is "$URL/../Makefile"
check "POST"            405 -X POST "$URL/"
check "bozuk istek"     400 --request-target bozuk "$URL/"

# Hiçbir şey göndermeyen bir bağlantı diğerlerini bekletmemeli
exec 3<>"/dev/tcp/127.0.0.1/$PORT"
check "sessiz istemci varken" 200 "$URL/"
exec 3>&-

ok=$(seq 100 | xargs -P 20 -I{} curl -m 3 -s -o /dev/null -w '%{http_code}\n' "$URL/" | grep -c '^200$')
if [ "$ok" -eq 100 ]; then
    echo "OK   100 istek (20 paralel)"
else
    echo "FAIL paralel istekler: $ok/100"
    fail=1
fi

exit "$fail"
