#!/bin/bash
# Integration suite for mod_diameter. Usage: run_integration.sh [scenario ...]
set -u
FS_CLI=/usr/local/freeswitch/bin/fs_cli
LOG=/tmp/dm_fs/log/freeswitch.log
PEER_LOG=/tmp/dm_fs/peer.log
DIR="$(cd "$(dirname "$0")" && pwd)"
PASS=0; FAIL=0; PEER_PID=""
# start_peer redirects into $PEER_LOG before fs_sandbox/start_fs.sh gets a
# chance to mkdir /tmp/dm_fs (it runs second, in every scenario's
# "start_peer; start_fs" order) -- on a freshly wiped /tmp/dm_fs the very
# first scenario's peer redirect fails silently and the peer never launches.
mkdir -p /tmp/dm_fs

start_peer() { "$DIR/peer/venv/bin/python" "$DIR/peer/test_peer.py" "$1" >"$PEER_LOG" 2>&1 & PEER_PID=$!
               # test_peer.py prints this only after node.start() (dictionary load +
               # listener + worker threads) fully completes -- a more precise readiness
               # signal than "the listening socket exists", which can open before the
               # node is actually ready to process a request.
               local i; for i in $(seq 1 300); do grep -q "^test peer up" "$PEER_LOG" 2>/dev/null && break; sleep 0.2; done; }
# SIGTERM then SIGKILL: python-diameter's non-daemon worker threads often
# ignore the first TERM and would block `wait` for minutes.
stop_peer()  { [ -n "$PEER_PID" ] && { kill "$PEER_PID" 2>/dev/null; sleep 2; kill -9 "$PEER_PID" 2>/dev/null; }; wait "$PEER_PID" 2>/dev/null; PEER_PID=""; }
start_fs()   { rm -rf /tmp/dm_fs/log; "$DIR/fs_sandbox/start_fs.sh"; local i;
               for i in $(seq 1 30); do $FS_CLI -x "status" 2>/dev/null | grep -q UP && break; sleep 1; done;
               sleep 4; }   # extra seconds for the Diameter peer connection
stop_fs()    { $FS_CLI -x "fsctl shutdown now" >/dev/null 2>&1; sleep 3; }
call()       { $FS_CLI -x "originate loopback/$1/default &park()" >/dev/null 2>&1; sleep "${2:-2}"; $FS_CLI -x "hupall" >/dev/null 2>&1; sleep 1; }
expect_log()  { if grep -qE "$1" "$LOG"; then PASS=$((PASS+1)); echo "PASS: $2";
                else FAIL=$((FAIL+1)); echo "FAIL: $2 (missing: $1)"; fi; }
expect_peer() { if grep -qE "$1" "$PEER_LOG"; then PASS=$((PASS+1)); echo "PASS: $2";
                else FAIL=$((FAIL+1)); echo "FAIL: $2 (missing: $1)"; fi; }

scenario_sh_ok() {
	start_peer normal; start_fs
	call 9001
	expect_log "DM_TEST ext=9001 result=OK code=2001" "Sh UDR happy path"
	expect_log "ext=9001 class=SUCCESS code=2001" "result class SUCCESS for 2001"
	expect_log "ServiceIndication" "Sh User-Data payload decoded"
	stop_fs; stop_peer
}

scenario_sh_bigdata() {
	start_peer bigdata; start_fs
	# the dialplan log action truncates at ~2KB, so read the full value through the API
	$FS_CLI -x "diameter request app=Sh command=UDR avp:sip_to_uri=sip:bob@ims.test" > /tmp/dm_fs/big_out.txt 2>&1
	if grep -q "MARKER_END_4K" /tmp/dm_fs/big_out.txt; then PASS=$((PASS+1)); echo "PASS: 4KB Sh User-Data decoded without truncation";
	else FAIL=$((FAIL+1)); echo "FAIL: 4KB Sh User-Data truncated"; fi
	stop_fs; stop_peer
}

scenario_missing_avp() {
	start_peer normal; start_fs
	call 9003
	expect_log "DM_TEST ext=9003 result=LOCAL_MISSING_AVP detail=Public-Identity" "missing mandatory AVP"
	stop_fs; stop_peer
}

scenario_faf() {
	start_peer normal; start_fs
	call 9004 5
	expect_log "DM_TEST ext=9004 dispatched result=$" "fire-and-forget leaves no SEND_FAILED"
	expect_log "diameter: Sh UDR -> OK \(event fired\)" "fire-and-forget answer event fired"
	stop_fs; stop_peer
}

scenario_ro_ok() {
	start_peer normal; start_fs
	call 9002
	expect_log "DM_TEST ext=9002 result=OK code=2001 cctime=60" "Ro CCR grouped encode/decode"
	stop_fs; stop_peer
}

scenario_timeout() {
	start_peer silent; start_fs
	call 9001 8
	expect_log "DM_TEST ext=9001 result=TIMEOUT" "silent peer -> TIMEOUT"
	expect_log "ext=9001 class=NO_ANSWER code=[[:space:]]" "result class NO_ANSWER on timeout"
	$FS_CLI -x "diameter request app=Sh command=UDR avp:sip_to_uri=sip:bob@ims.test timeout=1000" > /tmp/dm_fs/api_to.txt 2>&1
	if grep -q "^-ERR TIMEOUT" /tmp/dm_fs/api_to.txt; then PASS=$((PASS+1)); echo "PASS: API timeout -> -ERR TIMEOUT";
	else FAIL=$((FAIL+1)); echo "FAIL: API timeout (got: $(head -1 /tmp/dm_fs/api_to.txt))"; fi
	stop_fs; stop_peer
}

scenario_error_code() {
	start_peer error; start_fs
	call 9001
	expect_log "DM_TEST ext=9001 result=OK code=5012" "Diameter error answer -> OK + code"
	expect_log "ext=9001 class=PERMANENT_FAILURE code=5012" "result class PERMANENT_FAILURE for 5012"
	stop_fs; stop_peer
}

scenario_peer_down() {
	start_fs
	call 9001 8
	expect_log "DM_TEST ext=9001 result=(TIMEOUT|OK code=3002)" "no peer -> TIMEOUT or local 3002"
	stop_fs
}

scenario_pnr() {
	start_peer pnr; start_fs
	sleep 8              # peer sends PNR 6s after start
	expect_log "fired diameter::request" "inbound PNR fired diameter::request"
	expect_peer "PNA result 2001" "PNR auto-answered with 2001"
	stop_fs; stop_peer
}

scenario_stale_vars() {
	start_peer ro_once; start_fs
	call 9005 5
	expect_log "DM_TEST ext=9005 first result=OK code=2001 cctime=60" "stale: first CCR granted"
	expect_log "DM_TEST ext=9005 second result=TIMEOUT code= cctime=[[:space:]]*$" "stale: timed-out CCR does not keep previous code/grant"
	stop_fs; stop_peer
}

scenario_rf_acct() {
	start_peer normal; start_fs
	call 9006
	expect_log "DM_TEST ext=9006 result=OK code=2001" "Rf ACR answered"
	expect_peer "Rf ACR app-id avps \\[259\\]" "Rf ACR carries Acct-Application-Id only"
	call 9041
	expect_log "DM_TEST ext=9041 n=1 same=(.+)==\\1$" "counter AVP increments; keep-session reuses Session-Id"
	stop_fs; stop_peer
}

scenario_enum_name() {
	rm -rf /tmp/dm_fs/econf; cp -r "$DIR/fs_sandbox/conf" /tmp/dm_fs/econf
	start_peer normal; DM_CONF=/tmp/dm_fs/econf start_fs
	$FS_CLI -x "diameter request app=Ro command=CCR avp:cc_request_type=INITIAL_REQUEST avp:cc_request_number=0 avp:cc_requested_time=30" 2>&1 | grep -q "^+OK OK" \
		&& { PASS=$((PASS+1)); echo "PASS: enumerated AVP accepted by name"; } || { FAIL=$((FAIL+1)); echo "FAIL: enum name"; }
	$FS_CLI -x "diameter request app=Ro command=CCR avp:cc_request_type=NOT_A_NAME avp:cc_request_number=0" 2>&1 | grep -q "^-ERR LOCAL_MISSING_AVP" \
		&& { PASS=$((PASS+1)); echo "PASS: unknown enum name rejected"; } || { FAIL=$((FAIL+1)); echo "FAIL: bad enum name"; }
	stop_fs; stop_peer
}

scenario_cache() {
	rm -rf /tmp/dm_fs/cconf; cp -r "$DIR/fs_sandbox/conf" /tmp/dm_fs/cconf
	sed -i 's|<command code="306" name="UDR">|<command code="306" name="UDR" cache-ttl-ms="2500" cache-key="sip_to_uri">|' /tmp/dm_fs/cconf/freeswitch.xml
	start_peer normal; DM_CONF=/tmp/dm_fs/cconf start_fs
	call 9042
	expect_log "DM_TEST ext=9042 first cache=miss result=OK code=2001" "cache: first UDR goes to the peer"
	expect_log "DM_TEST ext=9042 second cache=hit result=OK code=2001" "cache: second UDR answered locally"
	$FS_CLI -x "diameter cache" 2>&1 | grep -q "^1 cached" \
		&& { PASS=$((PASS+1)); echo "PASS: cache holds one answer"; } || { FAIL=$((FAIL+1)); echo "FAIL: cache count"; }
	sleep 3
	call 9043
	expect_log "DM_TEST ext=9043 first cache=miss" "cache: entry expired after TTL"
	$FS_CLI -x "diameter cache flush" >/dev/null 2>&1
	$FS_CLI -x "diameter cache" 2>&1 | grep -q "^0 cached" \
		&& { PASS=$((PASS+1)); echo "PASS: cache flush"; } || { FAIL=$((FAIL+1)); echo "FAIL: cache flush"; }
	stop_fs; stop_peer
}

scenario_cache_pnr() {
	rm -rf /tmp/dm_fs/cconf; cp -r "$DIR/fs_sandbox/conf" /tmp/dm_fs/cconf
	sed -i 's|<command code="306" name="UDR">|<command code="306" name="UDR" cache-ttl-ms="120000" cache-key="sip_to_uri">|' /tmp/dm_fs/cconf/freeswitch.xml
	PNR_DELAY=30 start_peer pnr; DM_CONF=/tmp/dm_fs/cconf start_fs
	call 9042
	$FS_CLI -x "diameter cache" 2>&1 | grep -q "^1 cached" \
		&& { PASS=$((PASS+1)); echo "PASS: cache populated before PNR"; } || { FAIL=$((FAIL+1)); echo "FAIL: cache not populated (peer PNR too early?)"; }
	local i; for i in $(seq 1 40); do grep -aq "fired diameter::request" "$LOG" && break; sleep 1; done
	sleep 1
	$FS_CLI -x "diameter cache" 2>&1 | grep -q "^0 cached" \
		&& { PASS=$((PASS+1)); echo "PASS: inbound PNR flushed the cache"; } || { FAIL=$((FAIL+1)); echo "FAIL: PNR did not flush the cache"; }
	stop_fs; stop_peer
}

scenario_inbound() {
	start_peer inbound; start_fs
	sleep 9
	expect_peer "PUR answer result 5012" "configured answer-result returned for inbound PUR"
	expect_peer "SNR answer result 3001" "unconfigured inbound command answered 3001"
	stop_fs; stop_peer
}

scenario_input_validation() {
	start_peer normal; start_fs
	call 9007
	expect_log "DM_TEST ext=9007 result=LOCAL_MISSING_AVP detail=CC-Request-Type" "non-numeric integer AVP rejected locally"
	call 9008
	expect_log "DM_TEST ext=9008 result=LOCAL_MISSING_AVP detail=CC-Request-Number" "Unsigned32 overflow (2^32) rejected, not wrapped to 0"
	call 9009
	expect_log "DM_TEST ext=9009 result=LOCAL_MISSING_AVP detail=CC-Request-Number" "negative Unsigned32 rejected, not wrapped"
	# blank API arg used to deref argv[0]==NULL
	if $FS_CLI -x "diameter  " 2>&1 | grep -q "usage"; then PASS=$((PASS+1)); echo "PASS: blank API arg -> usage";
	else FAIL=$((FAIL+1)); echo "FAIL: blank API arg"; fi
	stop_fs; stop_peer
}

scenario_repeat() {
	start_peer normal; start_fs
	call 9010
	expect_peer "Ro Subscription-Id count 3" "repeat=true grouped AVP: one Subscription-Id per var, var_2, var_3"
	$FS_CLI -x "diameter request app=Sh command=UDR avp:sip_to_uri=sip:bob@ims.test avp:sh_data_ref=10 avp:sh_data_ref_2=11 avp:sh_data_ref_4=99" >/dev/null 2>&1
	expect_peer "Sh UDR data-refs 3" "repeat=true leaf AVP stops at first gap (const 0 + 10 + 11, not 99)"
	stop_fs; stop_peer
}

scenario_binary() {
	start_peer binary; start_fs
	call 9001
	expect_log "hex=6c696e65310d0a6c696e65320001656e64" "binary octetstring also published as -hex"
	expect_log "data=line1  line2( |$)" "CR/LF replaced in channel variable"
	stop_fs; stop_peer
}

scenario_answer_script() {
	start_peer inbound
	python3 "$DIR/esl_answer.py" DIAMETER_AUTHORIZATION_REJECTED >/tmp/dm_fs/esl_answer.log 2>&1 & local esl=$!
	start_fs
	sleep 9
	expect_peer "PUR answer result 5003" "diameter answer: script chose the inbound answer"
	grep -q "+OK" /tmp/dm_fs/esl_answer.log && { PASS=$((PASS+1)); echo "PASS: diameter answer API +OK"; } \
		|| { FAIL=$((FAIL+1)); echo "FAIL: diameter answer API (got: $(cat /tmp/dm_fs/esl_answer.log))"; }
	$FS_CLI -x "diameter answer id=999999 result=DIAMETER_SUCCESS" 2>&1 | grep -q "^-ERR no pending" \
		&& { PASS=$((PASS+1)); echo "PASS: diameter answer unknown id -> -ERR"; } \
		|| { FAIL=$((FAIL+1)); echo "FAIL: diameter answer unknown id"; }
	kill $esl 2>/dev/null
	stop_fs; stop_peer
}

# start FS with a deliberately broken diameter.conf; the module must refuse to load
bad_conf() {   # $1=sed expr  $2=expected log regex  $3=label
	rm -rf /tmp/dm_fs/badconf; cp -r "$DIR/fs_sandbox/conf" /tmp/dm_fs/badconf
	sed -i "$1" /tmp/dm_fs/badconf/freeswitch.xml
	DM_CONF=/tmp/dm_fs/badconf start_fs
	expect_log "$2" "$3"
	$FS_CLI -x "module_exists mod_diameter" 2>&1 | grep -q false \
		&& { PASS=$((PASS+1)); echo "PASS: $3 -> module not loaded"; } \
		|| { FAIL=$((FAIL+1)); echo "FAIL: $3 -> module still loaded"; }
	stop_fs
}

scenario_bad_config() {
	bad_conf 's/name="default-timeout-ms" value="5000"/name="default-timeout-ms" value="0"/' "default-timeout-ms '0' must be a positive integer" "zero timeout rejected"
	bad_conf 's/code="307" name="PUR"/code="309" name="PUR"/' "duplicate command name/code" "duplicate command code rejected"
	bad_conf 's/name="Data-Reference" source="const" value="0"/& repeat="true"/' "repeat needs" "repeat on const AVP rejected"
	bad_conf 's/id="16777217" name="Sh"/id="notanumber" name="Sh"/' "must be unsigned 32-bit" "non-numeric application id rejected"
}

scenario_api() {
	start_peer normal; start_fs
	# SEND_FAILED path is not tested here — hard to trigger deterministically
	$FS_CLI -x "diameter request app=Sh command=UDR avp:sip_to_uri=sip:bob@ims.test" > /tmp/dm_fs/api_out.txt 2>&1
	if grep -q "+OK OK" /tmp/dm_fs/api_out.txt; then PASS=$((PASS+1)); echo "PASS: API request +OK OK";
	else FAIL=$((FAIL+1)); echo "FAIL: API request (got: $(head -2 /tmp/dm_fs/api_out.txt))"; fi
	if $FS_CLI -x "diameter reload" | grep -q "+OK reloaded"; then PASS=$((PASS+1)); echo "PASS: API reload";
	else FAIL=$((FAIL+1)); echo "FAIL: API reload"; fi
	$FS_CLI -x "diameter request app=Sh command=UDR avp:sip_to_uri=sip:bob@ims.test" > /tmp/dm_fs/api_out2.txt 2>&1
	if grep -q "+OK OK" /tmp/dm_fs/api_out2.txt; then PASS=$((PASS+1)); echo "PASS: API request after reload";
	else FAIL=$((FAIL+1)); echo "FAIL: API request after reload"; fi
	$FS_CLI -x "diameter request app=Nope command=UDR" 2>&1 | grep -q "^-ERR LOCAL_BAD_REQUEST" \
		&& { PASS=$((PASS+1)); echo "PASS: API unknown app -> LOCAL_BAD_REQUEST"; } \
		|| { FAIL=$((FAIL+1)); echo "FAIL: API unknown app"; }
	$FS_CLI -x "diameter request app=Sh command=UDR uuid=00000000-0000-0000-0000-000000000000" 2>&1 | grep -q "^-ERR no such channel" \
		&& { PASS=$((PASS+1)); echo "PASS: API bad uuid -> -ERR no such channel"; } \
		|| { FAIL=$((FAIL+1)); echo "FAIL: API bad uuid"; }
	# pinned Session-Id (diameter_session_id override) must be mirrored back in the answer
	$FS_CLI -x "diameter request app=Sh command=UDR avp:sip_to_uri=sip:bob@ims.test avp:diameter_session_id=fs.mmtel.test;1;1;pinned" > /tmp/dm_fs/api_out3.txt 2>&1
	if grep -q "AVP-Session-Id: fs.mmtel.test;1;1;pinned" /tmp/dm_fs/api_out3.txt; then PASS=$((PASS+1)); echo "PASS: pinned Session-Id mirrored in answer";
	else FAIL=$((FAIL+1)); echo "FAIL: pinned Session-Id (got: $(grep 'AVP-Session-Id' /tmp/dm_fs/api_out3.txt))"; fi
	stop_fs; stop_peer
}

scenario_hangup() {
	start_peer normal; start_fs
	call 9030 2
	expect_log "diameter: Ro CCR -> OK" "diameter_on_hangup sent the queued CCR at hangup"
	stop_fs; stop_peer
}

scenario_api2() {
	start_peer normal; start_fs
	$FS_CLI -x "diameter status" > /tmp/dm_fs/status.txt 2>&1
	grep -q "^peer .*: STATE_OPEN" /tmp/dm_fs/status.txt \
		&& { PASS=$((PASS+1)); echo "PASS: status lists peer state"; } \
		|| { FAIL=$((FAIL+1)); echo "FAIL: status peer state (got: $(tail -2 /tmp/dm_fs/status.txt))"; }
	# custom separator: avp value containing a space
	$FS_CLI -x "diameter ^^| request|app=Sh|command=UDR|avp:sip_to_uri=sip:bob smith@ims.test" 2>&1 | grep -q "^+OK OK" \
		&& { PASS=$((PASS+1)); echo "PASS: ^^ separator allows spaces in avp values"; } \
		|| { FAIL=$((FAIL+1)); echo "FAIL: ^^ separator request"; }
	$FS_CLI -x "diameter request app=Sh command=UDR timeout=999999999 avp:sip_to_uri=sip:bob@ims.test" 2>&1 | grep -q "^+OK OK" \
		&& { PASS=$((PASS+1)); echo "PASS: huge timeout is capped, request still works"; } \
		|| { FAIL=$((FAIL+1)); echo "FAIL: huge timeout"; }
	stop_fs; stop_peer
}

scenario_time_addr() {
	start_peer normal; start_fs
	call 9031
	expect_peer "Ro Event-Timestamp len=4 epoch=1767225600" "Time AVP sent as 4-byte NTP seconds"
	expect_peer "Ro Host-IP-Address 0001c0000207" "Address AVP sent family-prefixed (IPv4 192.0.2.7)"
	expect_log "DM_TEST ext=9031 result=OK ts=1767225600 ip=198.51.100.9" "Time/Address AVPs decoded to epoch / dotted text"
	call 9032
	expect_log "DM_TEST ext=9032 result=LOCAL_MISSING_AVP detail=Host-IP-Address" "bad Address value rejected locally"
	stop_fs; stop_peer
}

scenario_exp_answer() {
	start_peer inbound
	python3 "$DIR/esl_answer.py" exp:10415:5001 >/tmp/dm_fs/esl_answer.log 2>&1 & local esl=$!
	start_fs
	sleep 9
	expect_peer "PUR experimental-result code 5001" "exp:<vendor>:<code> answered with Experimental-Result"
	kill $esl 2>/dev/null
	stop_fs; stop_peer
}

scenario_fail_fast() {
	rm -rf /tmp/dm_fs/ffconf; cp -r "$DIR/fs_sandbox/conf" /tmp/dm_fs/ffconf
	sed -i 's|<param name="default-timeout-ms" value="5000"/>|&<param name="fail-fast" value="true"/>|' /tmp/dm_fs/ffconf/freeswitch.xml
	DM_CONF=/tmp/dm_fs/ffconf start_fs          # no peer running
	local t0=$(date +%s)
	$FS_CLI -x "diameter request app=Sh command=UDR avp:sip_to_uri=sip:bob@ims.test" 2>&1 | grep -q "^-ERR NO_PEER" \
		&& { PASS=$((PASS+1)); echo "PASS: fail-fast: no OPEN peer -> -ERR NO_PEER"; } \
		|| { FAIL=$((FAIL+1)); echo "FAIL: fail-fast NO_PEER"; }
	[ $(( $(date +%s) - t0 )) -lt 3 ] \
		&& { PASS=$((PASS+1)); echo "PASS: fail-fast returned immediately"; } \
		|| { FAIL=$((FAIL+1)); echo "FAIL: fail-fast was slow"; }
	stop_fs
}

scenario_answer_avps() {
	start_peer pnr; start_fs
	sleep 9
	expect_peer "PNA answer avp codes .*\\b278\\b" "sync inbound answer carries <answer> Origin-State-Id"
	stop_fs; stop_peer
	start_peer inbound; start_fs        # nobody calls `diameter answer`: worker answers after the timeout
	sleep 13
	expect_peer "PUR answer avp codes .*\\b278\\b" "async (answer-timeout-ms) answer carries <answer> AVPs"
	stop_fs; stop_peer
	bad_conf 's|<avp name="Origin-State-Id" source="const" value="42"/>|<avp name="Origin-State-Id" source="var" value="x"/>|' "must be valid and source=" "var in <answer> rejected"
}

ALL="repeat binary answer_script bad_config sh_ok sh_bigdata missing_avp faf ro_ok timeout error_code peer_down pnr api stale_vars rf_acct inbound input_validation hangup api2 time_addr exp_answer fail_fast answer_avps cache cache_pnr enum_name"
for s in ${*:-$ALL}; do "scenario_$s"; done
echo "== $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
