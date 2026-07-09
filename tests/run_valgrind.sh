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

# Per-loss-record filtering: a record counts as ours only when our frames appear
# AND the allocation chain doesn't pass through freeDiameter's dictionary
# (fd_dict_new/os0dup_int — global dict never freed by design, no per-entry free
# API) or gnutls (freeDiameter TLS state). Frame-depth truncation (-A3) and
# line-based grep -v are both wrong shapes: the first hides helper-mediated leaks
# of ours (malloc ← switch_strdup ← ... ← dm_transaction.c at depth 4+), the
# second can't remove a whole record by its allocator — our caller frames still
# match on other lines of the same record.
# ponytail: symbol denylist is the ceiling; if freeDiameter grows more never-freed
# global state, add its allocator symbol here.
OFFENDING=$(awk '
/are (definitely|indirectly) lost/ { inrec = 1; rec = $0; next }
inrec && /(at|by) 0x/ { rec = rec "\n" $0; next }
inrec { if (rec !~ /fd_dict_new|os0dup_int|gnutls/ && rec ~ /dm_config|dm_codec|dm_transaction|mod_diameter/) print rec "\n"; inrec = 0; rec = "" }
END { if (inrec && rec !~ /fd_dict_new|os0dup_int|gnutls/ && rec ~ /dm_config|dm_codec|dm_transaction|mod_diameter/) print rec }
' "$VLOG")
if [ -n "$OFFENDING" ]; then
    echo "FAIL: leaks traced to mod_diameter frames — see $VLOG"
    echo "$OFFENDING"
    exit 1
fi
echo "PASS: no mod_diameter leaks"
