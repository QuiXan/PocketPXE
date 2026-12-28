#!/bin/sh
# Host-side smoke test for one built pocketpxe binary.
#
# It only uses loopback and a high HTTP port, so it does not need root and
# does not touch the machine's network configuration.
set -eu

PROJ=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
BIN=${1:?usage: $0 path/to/pocketpxe-linux-x86_64}
case "$BIN" in
    /*) ;;
    *) BIN=$(CDPATH= cd -- "$(dirname -- "$BIN")" && pwd)/$(basename -- "$BIN") ;;
esac
if [ ! -x "$BIN" ]; then
    echo "not executable: $BIN" >&2
    exit 1
fi

PORT=${SMOKE_PORT:-18080}
TMP=$(mktemp -d "${TMPDIR:-/tmp}/pocketpxe-smoke.XXXXXX")
PID=
cleanup() {
    if [ -n "${PID:-}" ]; then
        kill "$PID" 2>/dev/null || true
        wait "$PID" 2>/dev/null || true
    fi
    rm -rf "$TMP"
}
trap cleanup EXIT HUP INT TERM

fail() {
    echo "FAIL: $*" >&2
    if [ -f "$TMP/server.log" ]; then
        echo "--- server.log ---" >&2
        sed -n '1,80p' "$TMP/server.log" >&2
    fi
    exit 1
}

echo "== version =="
VERSION=$("$BIN" --version)
echo "$VERSION"
case "$VERSION" in
    *"libc musl"*) ;;
    *) fail "--version does not report libc musl" ;;
esac

cd "$TMP"
mkdir -p boot

echo "== prepare =="
"$BIN" -i lo -s 127.0.0.1 -m proxy \
    --no-dhcp --no-tftp --http \
    -p "$PORT" -B 127.0.0.1 -b boot \
    --no-download --no-dns-service --no-nat --no-ip-forward \
    --prepare > prepare.log 2>&1 || {
        cat prepare.log >&2
        fail "--prepare failed"
    }
test -s boot/autoexec.ipxe || fail "autoexec.ipxe was not created"
cmp -s boot/autoexec.ipxe "$PROJ/autoexec.ipxe" ||
    fail "runtime autoexec.ipxe differs from the embedded source"

echo "== gen-config =="
"$BIN" -i lo -s 127.0.0.1 --gen-config "$TMP/generated.conf" \
    > gen-config.log 2>&1 || {
        cat gen-config.log >&2
        fail "--gen-config failed"
    }
test -s generated.conf || fail "generated.conf is empty"
grep -q '^interface=lo$' generated.conf || fail "generated config has no interface=lo"
grep -q '^server-ip=127.0.0.1$' generated.conf ||
    fail "generated config has no server-ip=127.0.0.1"

echo "== start HTTP-only server on 127.0.0.1:$PORT =="
"$BIN" -i lo -s 127.0.0.1 -m proxy \
    --no-dhcp --no-tftp --http \
    -p "$PORT" -B 127.0.0.1 -b boot \
    --no-download --no-dns-service --no-nat --no-ip-forward \
    > server.log 2>&1 &
PID=$!

i=0
while ! curl -fsS --max-time 2 "http://127.0.0.1:$PORT/autoexec.ipxe" \
        -o downloaded.ipxe 2>/dev/null; do
    i=$((i + 1))
    if [ "$i" -ge 50 ]; then
        fail "HTTP server did not become ready"
    fi
    if ! kill -0 "$PID" 2>/dev/null; then
        fail "server exited during startup"
    fi
    sleep 0.2
done
cmp -s downloaded.ipxe "$PROJ/autoexec.ipxe" ||
    fail "GET /autoexec.ipxe content mismatch"

CODE=$(curl -sS --max-time 5 -r 0-4 -o range.bin \
    -w '%{http_code}' "http://127.0.0.1:$PORT/autoexec.ipxe")
[ "$CODE" = 206 ] || fail "Range request returned HTTP $CODE"
[ "$(cat range.bin)" = "#!ipx" ] || fail "Range response body is wrong"

CODE=$(curl -sS --max-time 5 -o /dev/null -w '%{http_code}' \
    "http://127.0.0.1:$PORT/does-not-exist")
[ "$CODE" = 404 ] || fail "missing file returned HTTP $CODE"

CODE=$(curl -sS --max-time 5 -I -o head.txt -w '%{http_code}' \
    "http://127.0.0.1:$PORT/autoexec.ipxe")
[ "$CODE" = 200 ] || fail "HEAD request returned HTTP $CODE"
grep -qi '^Content-Length: ' head.txt || fail "HEAD response has no Content-Length"

echo "PASS: prepare, gen-config, HTTP 200/206/404, HEAD"
