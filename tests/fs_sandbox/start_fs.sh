#!/bin/bash
set -e
DIR="$(cd "$(dirname "$0")" && pwd)"
BASE=/tmp/dm_fs
mkdir -p $BASE/log $BASE/db $BASE/run $BASE/certs
[ -f $BASE/certs/cert.pem ] || "$DIR/gen_certs.sh"
[ -f "$DIR/freeDiameter.conf" ] && cp "$DIR/freeDiameter.conf" $BASE/
exec /usr/local/freeswitch/bin/freeswitch -nc -nonat \
  -conf "${DM_CONF:-$DIR/conf}" -log $BASE/log -db $BASE/db -run $BASE/run
