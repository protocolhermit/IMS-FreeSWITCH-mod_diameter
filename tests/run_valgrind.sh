#!/bin/bash
# One Sh round-trip under valgrind; fail if any loss record blames our code.
set -u
DIR="$(cd "$(dirname "$0")" && pwd)"
VLOG=/tmp/dm_fs/valgrind.log
FS_CLI=/usr/local/freeswitch/bin/fs_cli

mkdir -p /tmp/dm_fs/log /tmp/dm_fs/db /tmp/dm_fs/run /tmp/dm_fs/certs
[ -f /tmp/dm_fs/certs/cert.pem ] || "$DIR/fs_sandbox/gen_certs.sh" \
    || { echo "FAIL: cert generation failed"; exit 1; }
cp "$DIR/fs_sandbox/freeDiameter.conf" /tmp/dm_fs/ \
    || { echo "FAIL: freeDiameter.conf copy failed"; exit 1; }

"$DIR/peer/venv/bin/python" "$DIR/peer/test_peer.py" normal >/tmp/dm_fs/peer.log 2>&1 & PEER=$!
sleep 2

valgrind --leak-check=full --log-file="$VLOG" \
  /usr/local/freeswitch/bin/freeswitch -nf -nonat \
  -conf "$DIR/fs_sandbox/conf" -log /tmp/dm_fs/log -db /tmp/dm_fs/db -run /tmp/dm_fs/run &
FS=$!

# valgrind startup is very slow; poll fs_cli status up to 120s
echo "Waiting for FreeSWITCH under valgrind (up to 120s)..."
for i in $(seq 1 60); do
    $FS_CLI -x "status" 2>/dev/null | grep -q UP && break
    sleep 2
done

# Fix 3: guard against FS never coming up (avoids vacuous PASS from blind originate)
if ! $FS_CLI -x "status" 2>/dev/null | grep -q UP; then
    echo "FAIL: FreeSWITCH did not start under valgrind"
    kill "$FS" 2>/dev/null
    kill "$PEER" 2>/dev/null; sleep 2; kill -9 "$PEER" 2>/dev/null
    wait "$PEER" 2>/dev/null || true
    exit 1
fi

sleep 6  # extra time for the Diameter peer connection to establish

$FS_CLI -x "originate loopback/9001/default &park()"
sleep 5
$FS_CLI -x "hupall"; sleep 2
$FS_CLI -x "fsctl shutdown now"
wait $FS

# SIGTERM then SIGKILL: python-diameter's non-daemon threads ignore first TERM
kill "$PEER" 2>/dev/null; sleep 2; kill -9 "$PEER" 2>/dev/null
wait "$PEER" 2>/dev/null || true

# Fix 1: full 14-line window so helper-mediated allocations from our code stay visible
# (e.g. malloc ← switch_strdup ← switch_event_add_header_string ← dm_transaction.c
# puts our frame at depth 4+). Known freeDiameter global-dictionary allocator lines
# excluded by symbol name instead of truncating the window.
# ponytail: -A14 with symbol exclusion: our frames visible at any depth; fd_dict_new/
# os0dup_int lines filtered out because those dict entries are never freed by design.
if grep -E -A14 "(definitely|indirectly) lost" "$VLOG" \
	| grep -vE "os0dup_int|fd_dict_new" \
	| grep -qE "dm_config|dm_codec|dm_transaction|mod_diameter"; then
    echo "FAIL: leaks traced to mod_diameter frames — see $VLOG"
    exit 1
fi
echo "PASS: no mod_diameter leaks"
