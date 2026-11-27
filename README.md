# mod_diameter

FreeSWITCH module embedding [freeDiameter](https://www.freediameter.net/) as an IMS MMTel Application
Server. Sends and receives Diameter messages (Sh UDR, Ro CCR, Rf ACR, …) from dialplan apps and
the ESL API; maps AVPs to/from channel variables. See `docs/mod_diameter_spec.md` for the full
design spec, and **[docs/mod_diameter_guide.md](docs/mod_diameter_guide.md)** for the complete
A-to-Z guide (architecture, wire-level examples, Sh/Ro/Rf walkthroughs, testing, troubleshooting).

## Dependencies

```
sudo apt-get install -y libfreediameter-dev freediameter-extensions valgrind
```

Python 3.11+ required for the test peer (`tests/peer/setup_venv.sh`).

## Build and Install

```
make
sudo make install        # copies mod_diameter.so to FreeSWITCH modules dir
```

Load in `modules.conf.xml`: `<load module="mod_diameter"/>`.

## IMS / MMTEL notes

- **Dictionary:** [docs/ims_dictionary.xml](docs/ims_dictionary.xml) has the Sh/Cx AVP `<define>`s (Public-Identity, User-Data, Data-Reference, ...). Ro/Rf IMS AVPs (Service-Information, IMS-Information) come from freeDiameter's `dict_dcca_3gpp`.
- **Identity:** feed `Public-Identity` / `Calling-Party-Address` from a *trusted* variable (the served user from P-Asserted-Identity / P-Served-User), not from `sip_to_uri` or other UE-supplied headers. The `sip_to_uri` in the examples below stands for a value your dialplan has already validated.
- **Charging state:** `source="counter"` emits 0, then +1 on every request, keeping the last number in the named channel variable (`CC-Request-Number`, `Accounting-Record-Number`). `keep-session="true"` on an `<application>` makes later requests on the same channel reuse the first answer's Session-Id (CCR-I/U/T, ACR start/interim/stop). `billsec` and `duration` are already set when `diameter_on_hangup` requests go out, so they can feed `CC-Time` for the CCR-T.
- **Inbound RAR/ASR/PNR:** declare them as `<command code="258" name="RAR"/>` (no `<avp>` children) to get a `diameter::request` event instead of 3001.
- **Latency:** `diameter_request` blocks the channel thread until the answer or timeout. For call-setup paths keep `timeout=` low (or use `fire-and-forget=true` and consume the `diameter::answer` event). `fail-fast` returns NO_PEER at once when no OPEN peer advertises the application. Sh lookups can be cached per command: `<command code="306" name="UDR" cache-ttl-ms="30000" cache-key="sip_to_uri">`. The key is the app, the command and the values of the listed channel variables (comma separated; unset => not cached). Only 2xxx answers are stored; a hit sets `diameter_cache=hit` (`miss` otherwise), fills the same `diameter_*` variables and never touches the network. The app's entries are dropped on any inbound request for it (e.g. PNR) and after any other successful request on it (e.g. PUR), so keep a short TTL as the backstop. `diameter cache` shows the entry count, `diameter cache flush` empties it. Capped at 1024 entries; the `diameter request` API always bypasses it.
- **Enumerated AVPs:** AVPs whose dictionary type has named values accept the name or the number (`cc_request_type=INITIAL_REQUEST` or `1`). The Sh AVPs in `ims_dictionary.xml` are plain integers, so send numbers there.
- **Decode limit:** at most 2048 AVPs are decoded per message; beyond that the event carries `DM-Decode-Truncated=1`.
- **Access control:** the `diameter` API (`request`, `answer`, `cache`) can send arbitrary requests with `avp:` overrides, e.g. an Sh PUR. Restrict ESL/`fs_cli` access accordingly.
- **Truncation:** an octet-string AVP over 65,535 bytes is cut and flagged with an extra `AVP-<name>-truncated=<original length>` header (event and `diameter_avp_<name>-truncated` channel variable). Check it before parsing User-Data.

## Configuration (`diameter.conf`)

```xml
<configuration name="diameter.conf" description="Diameter Integration">
  <settings>
    <!-- Path to the freeDiameter config file (identity, realm, peers, TLS) -->
    <param name="freediameter-config" value="/etc/freeDiameter/freeDiameter.conf"/>
    <!-- Default request timeout in milliseconds (default: 5000) -->
    <param name="default-timeout-ms" value="5000"/>
  </settings>

  <!-- Define AVPs missing from the loaded freeDiameter dictionary extensions.
       Existing entries always win (no override). -->
  <dictionary>
    <define name="Public-Identity" code="601" vendor-id="10415" base-type="octetstring"/>
    <define name="User-Identity"   code="700" vendor-id="10415" base-type="grouped"/>
    <!-- base-type: octetstring | integer32 | integer64 | unsigned32 |
                    unsigned64 | float32 | float64 | grouped -->
  </dictionary>

  <applications>
    <!-- vendor-id: present => Vendor-Specific-Application-Id header; absent => Auth-Application-Id -->
    <application id="16777217" name="Sh" vendor-id="10415" dest-realm="hss.example.com">
      <command code="306" name="UDR">
        <!-- source="var"   => value is a channel-variable name (resolved at call time) -->
        <!-- source="const" => value is a literal string                                -->
        <!-- mandatory="true" => encode fails with LOCAL_MISSING_AVP if var is unset   -->
        <!-- Nested <avp> elements => grouped AVP                                       -->
        <avp name="User-Identity" mandatory="true">
          <avp name="Public-Identity" source="var" value="sip_to_uri" mandatory="true"/>
        </avp>
        <avp name="Data-Reference" source="const" value="0" mandatory="true"/>
        <avp name="Auth-Session-State" source="const" value="1" mandatory="true"/>
      </command>
      <!-- Commands with no <avp> children accept inbound requests (server mode).
           Unconfigured inbound commands get 3001; answer-result (a dictionary result
           name, default DIAMETER_SUCCESS) sets what a configured command returns. -->
      <command code="309" name="PNR" answer-result="DIAMETER_SUCCESS"/>
    </application>

    <application id="4" name="Ro" dest-realm="ocs.example.com">
      <command code="272" name="CCR">
        <avp name="Service-Context-Id" source="const" value="32260@3gpp.org" mandatory="true"/>
        <avp name="CC-Request-Type"    source="var"   value="cc_request_type" mandatory="true"/>
      </command>
    </application>

    <!-- Rf offline charging: config-only, no code changes needed -->
    <!-- <application id="3" name="Rf" dest-realm="cdf.example.com">
           <command code="271" name="ACR">
             <avp name="Accounting-Record-Type" source="var" value="rf_record_type" mandatory="true"/>
           </command>
         </application> -->
  </applications>
</configuration>
```

**Auto-injected header AVPs** (always added, not needed in `<avp>` templates):
`Session-Id`, `Origin-Host`, `Origin-Realm`, `Destination-Realm`,
`Auth-Application-Id` or `Vendor-Specific-Application-Id` (chosen by whether `vendor-id` is set).

## Dialplan App: `diameter_request`

```xml
<action application="diameter_request"
        data="app=Sh command=UDR [timeout=5000] [fire-and-forget=true]"/>
```

### Channel-variable contract

| Variable | Values / Notes |
|---|---|
| `diameter_result` | `OK` \| `TIMEOUT` \| `SEND_FAILED` \| `LOCAL_MISSING_AVP` \| `LOCAL_ENCODE_ERROR` \| `LOCAL_BAD_REQUEST` \| `NO_PEER` (only with `fail-fast`) |
| `diameter_result_code` | Numeric Result-Code from the answer (e.g. `2001`, `5012`) |
| `diameter_avp_<Name>` | Top-level AVP value; e.g. `diameter_avp_User-Data` |
| `diameter_avp_<Parent>_<Child>` | Grouped AVP child; e.g. `diameter_avp_Multiple-Services-Credit-Control_Granted-Service-Unit_CC-Time` |
| `diameter_avp_<Name>_2`, `_3`, … | Repeated AVP instances |
| `diameter_error_detail` | Offending AVP name / reason when the result is a `LOCAL_*` error or `NO_PEER` |
| `diameter_session_id` | *Input.* Pins the Session-Id of following requests (session-based Ro) |

**Fire-and-forget** (`fire-and-forget=true`): the app returns immediately; no channel variables
are set. Results arrive only via the `diameter::answer` ESL event.

## API Command: `diameter`

```
diameter status
diameter reload
diameter request app=<name> command=<name> [uuid=<channel-uuid>] [timeout=<ms>] \
    [avp:<VarName>=<value> ...]
diameter answer id=<DM-Request-Id> result=<DIAMETER_RESULT_NAME | exp:<vendor>:<code>>
diameter ^^<sep> request<sep>app=...<sep>avp:x=a b      # custom separator: values may contain spaces
```

`status` shows the core state, applications and each peer's connection state. `reload` re-parses
`diameter.conf` without restarting the freeDiameter core. `request` blocks until the answer arrives
and prints `+OK <result>` plus decoded headers.

## ESL Events

### `diameter::answer` (every answer or timeout, waited or fire-and-forget)

Headers: `DM-Result`, `DM-Result-Code`, `DM-Application`, `DM-Command`,
`DM-Channel-UUID`, plus `AVP-<Name>: <value>` for each decoded AVP.

### `diameter::request` (inbound Diameter request received)

Headers: `DM-Command-Code`, `DM-Application-Id`, `DM-Request-Id` (only for commands with
`answer-timeout-ms`), plus `AVP-<Name>: <value>`. The module answers with the command's
`answer-result` (default `DIAMETER_SUCCESS`), or with what a script sends via `diameter answer`.

## Testing

```bash
tests/peer/setup_venv.sh          # one-time: create Python venv for the test HSS/OCS peer
make install && tests/run_integration.sh   # 62 assertions, 25 scenarios (expect 62 passed, 0 failed)
tests/run_valgrind.sh             # valgrind leak gate for one Sh round-trip
```

The sandbox loads the *installed* module, so always `make install` first — a stale `.so` makes the
suite test old code.

## Known Limits

Full list with workarounds: [guide §16](docs/mod_diameter_guide.md#16-known-limitations). The ones to know first:

1. **freeDiameter's core starts once per process.** `unload` + `load mod_diameter` is refused
   (log says so); restart FreeSWITCH. `diameter reload` (config only) is unaffected.
2. **A Diameter error answer reports `diameter_result=OK`.** Check `diameter_result_class` or
   `diameter_result_code` for grant/deny. Local failures are `LOCAL_*`, `TIMEOUT`, `SEND_FAILED`,
   or `NO_PEER` with `fail-fast`.
3. **OctetStrings are cut at 64 KB and, in the plain variable, at the first NUL** — use the `-hex`
   companion variable for binary data.
4. **`Session-Id` is fresh per request unless pinned** with `diameter_session_id` (needed for
   session-based Ro, RFC 4006).
5. **`diameter_on_hangup` values are fixed when the app runs**, so it cannot report call duration;
   use it as a fallback for closing a charging session.
6. **A new application added by `diameter reload` isn't advertised to already-connected peers** —
   reconnect them or restart FreeSWITCH.
7. **Inbound answers carry a result plus literal `<answer>` AVPs only.**

## Repeated AVPs (`repeat="true"`)

An `<avp ... repeat="true">` (leaf with `source="var"`, or grouped) is emitted once per
variable `name`, `name_2`, `name_3`, … — the same suffixing the decoder uses — and stops at the
first gap (max 64). In a repeated group, every `var` child is suffixed the same way, so
`caller_id_number`, `caller_id_number_2` fill successive `Subscription-Id`s. `mandatory` is only
enforced for the first occurrence.

## Choosing the answer to an inbound request

By default inbound requests are answered immediately (`answer-result`, default
`DIAMETER_SUCCESS`). Add `answer-timeout-ms="N"` (1–10000) to a `<command>` and the answer is held
for up to N ms: the `diameter::request` event then carries `DM-Request-Id`, and a script replies
with

```
diameter answer id=<DM-Request-Id> result=<DIAMETER_RESULT_NAME>
```

(`-ERR` if the request already timed out). On timeout the `answer-result` default is sent. The wait
occupies one freeDiameter dispatch thread, hence the 10 s cap.

## Other result variables / settings

| Name | Meaning |
|------|---------|
| `diameter_result_class` | `SUCCESS` \| `PROTOCOL_ERROR` \| `TRANSIENT_FAILURE` \| `PERMANENT_FAILURE` \| `INFORMATIONAL` \| `UNKNOWN` (from the Result-Code), `NO_ANSWER` (TIMEOUT/SEND_FAILED), `LOCAL_ERROR` (never sent). `diameter_result=OK` only means an answer arrived — check this (or `diameter_result_code`) for grant/deny |
| `diameter_avp_<name>-hex` | Added next to any OctetString containing NUL/control bytes (the plain value stops at the first NUL) |
| `sanitize-crlf` (setting, default `true`) | CR/LF in AVP values copied to channel variables become spaces, so they can't split a SIP header |
| `log-avp-values` (setting, default `false`) | DEBUG log prints AVP values (may be subscriber data), not just names |
| `fail-fast` (setting, default `false`) | `true`: with no peer in OPEN state a request fails at once with `diameter_result=NO_PEER` (API: `-ERR NO_PEER`) instead of waiting for the timeout |
| `<define m-bit="must\|may\|must-not">` | M-bit rule for a defined AVP (default `must`) |

Reload (`diameter reload`) keeps the existing dispatch handlers, so inbound requests are never
dropped during a reload; removing an application from the config makes it answer `3001`.

## Charging teardown, Time/Address AVPs, answers, API

- **`diameter_on_hangup app=<A> command=<C> [timeout=<ms>] [set:<var>=<val> ...]`** queues a
  fire-and-forget request sent when the channel hangs up, however the call ends (Ro CCR-Terminate,
  Rf ACR-Stop). `set:` tokens are applied just before sending, e.g.
  `diameter_on_hangup app=Ro command=CCR set:cc_request_type=3 set:cc_request_number=2`.
  Call it once per request to queue; results arrive only as `diameter::answer` events.
- **Time / Address AVPs** (Event-Timestamp, SIP-Request-Timestamp, Host-IP-Address, ...): give a Unix
  epoch (seconds) for Time and IPv4/IPv6 text for Address; they are converted to the wire formats
  (NTP seconds / family-prefixed) and decoded back to epoch / text. An unparsable value fails with
  `LOCAL_MISSING_AVP` naming the AVP. Unset *or empty* variables count as missing.
- **Experimental-Result answers:** `answer-result` and `diameter answer id=<N> result=` accept
  `exp:<vendor>:<code>` (e.g. `exp:10415:5001`), answering with a grouped Experimental-Result
  instead of a Result-Code. Extra literal AVPs go in an `<answer><avp .../></answer>` child of the
  command (`source="const"` only).
- **Commands with `<avp>` children are outbound templates**; only commands without children are
  answered as a server. Commands with `answer-timeout-ms` are answered from a worker thread, so a
  slow `diameter answer` never blocks freeDiameter's dispatch thread.
- **`diameter status`** also lists each peer and its connection state.
- **API separator:** `diameter ^^| request|app=Sh|command=PUR|avp:user_data=<a b/>` — a leading
  `^^<char>` picks the separator, so `avp:` values may contain spaces. ESL output replaces CR/LF in
  peer values with spaces. Timeouts are capped at 60 s.
- `diameter reload` adding a *new* application logs a warning: already-connected peers only learn it
  at the next capabilities exchange, so reconnect them (or restart FreeSWITCH). Unloading and
  loading the module again in one process is refused (freeDiameter can't re-initialise); restart FreeSWITCH.
