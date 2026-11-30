#!/usr/bin/env bash
# End-to-end test: real hozon server + the engine built against the mock
# platform. Run inside the test container (tests/docker.sh) or any box with
# gcc, libcurl-dev and python3.
set -euo pipefail
cd "$(dirname "$0")/.."
make -s -C linux
T=$(mktemp -d)
trap 'kill $SRV 2>/dev/null || true; rm -rf "$T"' EXIT
mkdir -p "$T"/srv/{eden,ra} "$T"/nand "$T"/data "$T"/sw/ra
PORT=18765
HOZON_TOKEN=secret HOZON_ROOTS="eden=$T/srv/eden,ra=$T/srv/ra" HOZON_HISTORY="$T/hist" \
  HOZON_TMP="$T/srv/.hozon-tmp" HOZON_LISTEN=127.0.0.1 HOZON_PORT=$PORT \
  python3 server/hozon_server.py >"$T/server.log" 2>&1 &
SRV=$!
for _ in $(seq 50); do curl -sf -H 'X-Hozon-Token: secret' 127.0.0.1:$PORT/v1/ping >/dev/null && break; sleep 0.1; done

cat >"$T/data/hozon.ini" <<EOF
server = http://127.0.0.1:$PORT
token  = secret
[native]
remote = eden
[folder retroarch]
local  = $T/sw/ra
remote = ra
EOF
export HOZON_DATA=$T/data HOZON_NAND=$T/nand HOZON_JOURNAL=65536
A=0100F2C0115B6000 B=01006F8002326000
pass=0; fail=0
ok()   { echo "  PASS $1"; pass=$((pass+1)); }
bad()  { echo "  FAIL $1"; fail=$((fail+1)); }
same() { if diff -r "$1" "$2" >/dev/null; then ok "$3"; else bad "$3"; diff -r "$1" "$2" | head; fi; }
run()  { echo "--- sync $*"; ./linux/hozon-cli "$@" | sed 's/^/    /'; }

echo "### 1. new game on the Switch is sent to the PC (incl. a file bigger than the journal)"
mkdir -p "$T/nand/$A/sub"
echo progress-1 >"$T/nand/$A/save.dat"
head -c 300000 /dev/urandom >"$T/nand/$A/sub/big.bin"
run
same "$T/nand/$A" "$T/srv/eden/$A" "switch save now on the server"

echo "### 2. PC plays (Eden writes, plus its .yuzu_save_size) -> Switch pulls it"
echo progress-2-from-pc >"$T/srv/eden/$A/save.dat"
echo 1234 >"$T/srv/eden/$A/.yuzu_save_size"
run
[ -e "$T/nand/$A/.yuzu_save_size" ] && bad ".yuzu_save_size leaked into the console save" || ok "emulator helper file ignored"
[ "$(cat "$T/nand/$A/save.dat")" = progress-2-from-pc ] && ok "PC progress landed on the Switch" || bad "pull"
ls "$T/data/backups/native/$A/" | grep -q . && ok "console save backed up before overwrite" || bad "no backup"

echo "### 3. nothing changed -> nothing moves"
out=$(./linux/hozon-cli)
echo "$out" | grep -q "0 sent, 0 received" && ok "idempotent" || { bad "idempotent"; echo "$out"; }

echo "### 4. both sides changed -> conflict, skip leaves both alone"
echo switch-3 >"$T/nand/$A/save.dat"
echo pc-3 >"$T/srv/eden/$A/save.dat"
HOZON_CONFLICT=skip run
[ "$(cat "$T/nand/$A/save.dat")" = switch-3 ] && [ "$(cat "$T/srv/eden/$A/save.dat")" = pc-3 ] && ok "skip touched nothing" || bad "skip"
HOZON_CONFLICT=local run
[ "$(cat "$T/srv/eden/$A/save.dat")" = switch-3 ] && ok "keep-Switch wins" || bad "keep local"
ls "$T/hist/eden/$A/" | grep -q save.dat && ok "server kept the overwritten PC save in history" || bad "server history"

echo "### 5. game only played on PC so far: Switch has an empty save -> pulls"
mkdir -p "$T/nand/$B" "$T/srv/eden/$B"
echo pc-only >"$T/srv/eden/$B/slot1"
run
[ "$(cat "$T/nand/$B/slot1")" = pc-only ] && ok "empty console save filled from PC" || bad "empty pull"

echo "### 6. PC deletes the whole title -> console save is NOT wiped"
rm -rf "${T:?}/srv/eden/$B"
run
[ -f "$T/nand/$B/slot1" ] && ok "console save kept" || bad "console save wiped!"

echo "### 7. RetroArch folder: odd names, two-way, deletes"
mkdir -p "$T/sw/ra/gpSP" "$T/srv/ra/mGBA"
echo s1 >"$T/sw/ra/gpSP/Pokémon Unbound (v2.1) & co.srm"
echo s2 >"$T/srv/ra/mGBA/Golden Sun.srm"
run
[ -f "$T/srv/ra/gpSP/Pokémon Unbound (v2.1) & co.srm" ] && ok "unicode/space name uploaded" || bad "upload odd name"
[ -f "$T/sw/ra/mGBA/Golden Sun.srm" ] && ok "PC save downloaded" || bad "download"
rm "$T/sw/ra/mGBA/Golden Sun.srm"
run
[ ! -e "$T/srv/ra/mGBA/Golden Sun.srm" ] && ok "local delete propagated" || bad "delete propagate"
ls -R "$T/hist/ra" | grep -q "Golden Sun" && ok "deleted file kept in server history" || bad "delete history"
echo pc-edit >"$T/srv/ra/gpSP/Pokémon Unbound (v2.1) & co.srm"
run
[ "$(cat "$T/sw/ra/gpSP/Pokémon Unbound (v2.1) & co.srm")" = pc-edit ] && ok "PC edit pulled" || bad "pc edit"

echo "### 8. Syncthing conflict copies never come down"
echo x >"$T/srv/ra/gpSP/game.sync-conflict-20261129-101010-ABCDEFG.srm"
run
ls "$T/sw/ra/gpSP" | grep -q sync-conflict && bad "conflict copy pulled" || ok "conflict copies ignored"

echo "### 9. folder mapping vanished -> refuses rather than mass-delete"
mv "$T/sw/ra" "$T/sw/ra.away"
run || true
[ -f "$T/srv/ra/gpSP/Pokémon Unbound (v2.1) & co.srm" ] && ok "no mass delete" || bad "mass delete!"
mv "$T/sw/ra.away" "$T/sw/ra"

echo "### 10. dry run changes nothing"
echo dry >"$T/nand/$A/save.dat"
run --dry-run
[ "$(cat "$T/srv/eden/$A/save.dat")" = switch-3 ] && ok "dry run is read-only" || bad "dry run wrote"

echo "### 11. a title turned off in settings is skipped"
echo console-a2 >"$T/nand/$A/save.dat"
mkdir -p "$T/nand/$B"
echo console-b2 >"$T/nand/$B/save.dat"
HOZON_TITLE_OFF=$B run
[ "$(cat "$T/srv/eden/$A/save.dat")" = console-a2 ] && ok "enabled title synced" || bad "enabled title not synced"
if [ ! -e "$T/srv/eden/$B/save.dat" ] && [ "$(cat "$T/nand/$B/save.dat")" = console-b2 ]; then
  ok "disabled title left alone on both sides"
else
  bad "disabled title was synced"
fi

echo "### 12. wrong token is refused"
sed -i 's/token  = secret/token = nope/' "$T/data/hozon.ini"
./linux/hozon-cli >/dev/null 2>&1 && bad "bad token accepted" || ok "bad token refused"

echo
echo "RESULT: $pass passed, $fail failed"
[ "$fail" = 0 ]
