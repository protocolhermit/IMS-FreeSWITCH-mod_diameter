# mod_diameter — The Complete Guide

**A FreeSWITCH module that speaks Diameter, so FreeSWITCH can act as an IMS MMTel Application Server.**

This guide takes you from zero knowledge to a working, tested deployment. It assumes you know
basic Linux administration and have seen a FreeSWITCH dialplan before; everything about Diameter
and IMS is explained from scratch.

Companion documents:

- [README.md](../README.md) — quick reference (build, config cheat-sheet, variable contract)
- [docs/mod_diameter_spec.md](mod_diameter_spec.md) — the original requirement specification
- [docs/superpowers/specs/2026-07-07-mod-diameter-design.md](superpowers/specs/2026-07-07-mod-diameter-design.md) — the approved design, including every deliberate deviation from the original spec

---

## Table of Contents

1. [The 5-Minute Mental Model](#1-the-5-minute-mental-model)
2. [Architecture](#2-architecture)
3. [Installation](#3-installation)
4. [freeDiameter Configuration](#4-freediameter-configuration)
5. [Module Configuration (`diameter.conf.xml`)](#5-module-configuration-diameterconfxml)
6. [What Actually Goes On the Wire](#6-what-actually-goes-on-the-wire)
7. [Using It From the Dialplan](#7-using-it-from-the-dialplan)
8. [The Sh Interface — Real UDR/UDA Walkthrough](#8-the-sh-interface--real-udruda-walkthrough)
9. [The Ro Interface — Online Charging Examples](#9-the-ro-interface--online-charging-examples)
10. [The Rf Interface — Offline Charging](#10-the-rf-interface--offline-charging)
11. [Server Mode — Receiving PNR and RAR](#11-server-mode--receiving-pnr-and-rar)
12. [The `diameter` API Command](#12-the-diameter-api-command)
13. [ESL Events](#13-esl-events)
14. [Testing — From One Command to Full Suite](#14-testing--from-one-command-to-full-suite)
15. [Troubleshooting](#15-troubleshooting)
16. [Known Limitations](#16-known-limitations)
17. [Glossary](#17-glossary)
- [Appendix A — Quick Reference](#appendix-a--quick-reference)

---

## 1. The 5-Minute Mental Model

### What is Diameter?

Diameter (RFC 6733) is the AAA protocol of modern telecom cores — the successor to RADIUS
(the name is a pun: a diameter is twice a radius). Where SIP carries the *call*, Diameter
carries the *questions about the call*: "who is this subscriber?", "may they make this call?",
"how much credit do they have left?".

A Diameter message is a binary packet made of **AVPs** (Attribute-Value Pairs). Each AVP has a
numeric code, flags, and a typed value (string, integer, or a *grouped* AVP containing child
AVPs). Messages come in request/answer pairs, matched by IDs the stack manages for you.
Diameter nodes keep long-lived TCP/SCTP connections to **peers**, heartbeat them with watchdog
messages, and advertise which **applications** (Sh, Ro, Rf, ...) they support during the
capability handshake (CER/CEA).

### What is an IMS MMTel AS?

In an IMS (IP Multimedia Subsystem) network, SIP calls are routed by the core (CSCFs) to an
**Application Server (AS)** that implements telephony services — call forwarding, barring,
announcements, conferencing. That service set is called **MMTel**. The AS needs to talk to two
other boxes over Diameter:

| Box | Interface | Purpose | 3GPP spec |
|---|---|---|---|
| HSS (Home Subscriber Server) | **Sh** | Read/write subscriber service profiles | TS 29.328/29.329 |
| OCS (Online Charging System) | **Ro** | Real-time credit control ("may this call continue?") | TS 32.299 |
| CDF (Charging Data Function) | **Rf** | Offline charging records (billing after the fact) | TS 32.299 |

### What does mod_diameter do?

`mod_diameter` embeds the [freeDiameter](https://www.freediameter.net/) protocol stack inside
FreeSWITCH and exposes it as ordinary FreeSWITCH primitives:

- a **dialplan application** `diameter_request` — build and send a Diameter request using
  channel variables as AVP values, wait for the answer, get the answer's AVPs back as channel
  variables;
- an **API command** `diameter` — same thing from `fs_cli` or ESL, plus status and config reload;
- **ESL events** — every answer and every inbound request is published as a `CUSTOM` event;
- **server mode** — inbound requests (e.g. the HSS pushing a profile change) are auto-answered
  and surfaced as events.

The module is deliberately a **generic, config-driven message layer**. It does not contain a
charging state machine or profile cache. *Which* AVPs a command carries is entirely defined in
XML configuration; *when* to send commands and *what to do* with answers is your dialplan/Lua/ESL
logic. This keeps the C code small and lets you support any Diameter application — including
ones that don't exist yet — without recompiling.

---

## 2. Architecture

### 2.1 Block diagram

```
┌────────────────────────────── FreeSWITCH process ───────────────────────────────┐
│                                                                                  │
│  ┌────────────┐   ┌─────────────┐    ┌──────────────────────────────────────┐   │
│  │  Dialplan  │   │  fs_cli /   │    │             mod_diameter             │   │
│  │  (XML/Lua) │   │  ESL client │    │                                      │   │
│  └─────┬──────┘   └──────┬──────┘    │  ┌────────────┐  ┌────────────────┐  │   │
│        │ diameter_request│ diameter  │  │ dm_config  │  │    dm_codec    │  │   │
│        └────────┬────────┘ API       │  │ XML → AVP  │  │ encode/decode  │  │   │
│                 ▼                    │  │ templates, │  │ templates+vars │  │   │
│        ┌──────────────────┐          │  │ dictionary │  │ ⇄ fd_msg AVPs  │  │   │
│        │ FreeSWITCH core  │◄────────►│  │ bootstrap  │  └────────────────┘  │   │
│        │ (channels, vars, │  events, │  └────────────┘  ┌────────────────┐  │   │
│        │  event system)   │  channel │                  │ dm_transaction │  │   │
│        └──────────────────┘  vars    │                  │ refcounted ctx,│  │   │
│                                      │                  │ condvar wait   │  │   │
│                                      │  ┌───────────────┴────────────────┐ │   │
│                                      │  │      embedded freeDiameter     │ │   │
│                                      │  │  peer state machine, CER/CEA,  │ │   │
│                                      │  │  watchdogs, routing, dictionary│ │   │
│                                      │  └───────────────┬────────────────┘ │   │
│                                      └──────────────────┼──────────────────┘   │
└─────────────────────────────────────────────────────────┼──────────────────────┘
                                                          │ TCP / SCTP (+TLS)
                                     ┌────────────────────┼────────────────────┐
                                     ▼                    ▼                    ▼
                                ┌─────────┐          ┌─────────┐          ┌─────────┐
                                │   HSS   │          │   OCS   │          │   CDF   │
                                │  (Sh)   │          │  (Ro)   │          │  (Rf)   │
                                └─────────┘          └─────────┘          └─────────┘
```

Four small C source files, one concern each:

| File | Responsibility |
|---|---|
| `src/mod_diameter.c` | Module lifecycle, freeDiameter start/stop, the `diameter_request` and `diameter_on_hangup` apps (the latter via a channel hangup state handler), the `diameter` API, server-mode dispatch callback (one persistent handler per application id; script-chosen answers are completed by a worker thread), event subclasses |
| `src/dm_config.c/.h` | Parses `diameter.conf.xml` into an in-memory template tree (request templates and the const-only `<answer>` templates); resolves every AVP name against the freeDiameter dictionary **at load time** (typos fail the module load, not a live call); creates missing dictionary entries |
| `src/dm_codec.c/.h` | Encoder: template + channel variables → freeDiameter message (recursive for grouped AVPs, `repeat="true"` expansion, strict range-checked numbers via `dm_num.h`). Time and Address AVPs are converted to/from epoch seconds and IP text through the dictionary type callbacks. Decoder: answer message → flat name/value list (plus `-hex` for binary OctetStrings) |
| `src/dm_transaction.c/.h` | Per-request context (heap-allocated, reference-counted, mutex + condvar); dispatch via `fd_msg_send_timeout`; answer/expiry callbacks; fire-and-forget path |

freeDiameter itself owns **all** networking: peer connections, the CER/CEA capability
handshake, DWR/DWA watchdogs, reconnection, TLS, and message routing by Destination-Realm.
The module never opens a socket.

### 2.2 Request/answer flow (the important diagram)

Each FreeSWITCH call runs in its own dedicated session thread, so a bounded wait inside that
thread blocks nothing else. (FreeSWITCH answers the SIP INVITE with `100 Trying` immediately,
so there are no SIP retransmissions during the wait — the same model `mod_xml_curl` uses.)

```
 FreeSWITCH session thread                       freeDiameter network threads
 ─────────────────────────                       ────────────────────────────
 dialplan hits:
 diameter_request app=Sh command=UDR
   │
   ├─ dm_config: look up "Sh"/"UDR" template
   ├─ dm_codec: build message
   │    • auto AVPs: Session-Id, Origin-Host,
   │      Origin-Realm, Destination-Realm,
   │      Vendor-Specific-Application-Id
   │    • payload AVPs from channel variables
   │      (missing mandatory ⇒ fail locally,
   │       nothing sent)
   ├─ dm_transaction: heap context, refcount 2
   ├─ fd_msg_send_timeout(msg, cb, ctx, 5s) ────►  serialize, route by
   │                                               Destination-Realm, send
   └─ pthread_cond_timedwait(ctx) … zzz …
                                                   ◄──── UDA arrives from HSS
                                       answer callback (freeDiameter thread):
                                         • decode ALL answer AVPs
                                         • fire diameter::answer ESL event
                                         • signal the condvar, drop its ref
   wakes up
   ├─ diameter_result=OK, diameter_result_code=2001
   ├─ diameter_avp_User-Data=<Sh-Data>…</Sh-Data>
   ├─ drop own ref (last one frees the context)
   └─ dialplan continues on the next line
```

If no answer arrives, freeDiameter's expiry callback fires instead (exactly once — the stack
guarantees answer *or* expiry, never both, never neither) and the waiter wakes with
`diameter_result=TIMEOUT`. The context has a `+2s` safety timeout on top, so a session thread
can never hang forever even if the stack misbehaves.

**Threading rules baked into the design** (you don't need to do anything, but it explains why
it's safe):

- The transaction context lives on the libc heap with a reference count of 2 (waiter +
  callback); whoever drops the last reference frees it. A caller hangup during the wait is
  harmless — the waiter leaves, the callback still holds valid memory.
- Nothing allocated from a FreeSWITCH memory pool ever crosses into freeDiameter; strings are
  copied at the boundary in both directions.
- Config reload swaps the template tree under a read/write lock; in-flight requests hold the
  read lock only while *encoding*, never while waiting, so reload can't stall behind a slow HSS.

### 2.3 Inbound flow (server mode)

Requests *from* the network (Sh PNR, Ro RAR, ...) arrive on a freeDiameter dispatch thread. The
module must not park that thread: freeDiameter uses the same threads to deliver the answers to
**your own** outbound requests, so a slow script would make unrelated CCRs and UDRs time out.
Commands that wait for a script are therefore completed by a short-lived worker thread:

```
 freeDiameter dispatch thread                  worker thread            ESL client / script
 ────────────────────────────                  ─────────────            ───────────────────
 PNR arrives (app 16777217, cmd 309)
   ├─ look up command under read lock
   │    • not configured, or has <avp> children → answer 3001, stop
   │    • copy its <answer> AVPs (survives reload)
   ├─ decode request AVPs
   ├─ fire diameter::request  ───────────────────────────────────────────►  sees DM-Request-Id=7
   │    (DM-Request-Id only when answer-timeout-ms > 0)
   ├─ answer-timeout-ms = 0 ?  yes → answer now with answer-result
   └─ no → hand request to worker, return at once
                                               wait ≤ answer-timeout-ms ◄── `diameter answer id=7 result=...`
                                               build answer: Result-Code or
                                               Experimental-Result, mirrored
                                               Session-Id, <answer> AVPs
                                               fd_msg_send(answer)
```

If nobody answers within `answer-timeout-ms`, the worker sends the command's `answer-result` (the
*safe default* you configured). On shutdown the module waits for running workers so their answers
still go out while the stack is up.

---

## 3. Installation

### 3.1 Prerequisites

- FreeSWITCH ≥ 1.10 **with development headers** (`switch.h` and a working
  `pkg-config freeswitch`). If you built FreeSWITCH from source with the default prefix, the
  headers are at `/usr/local/freeswitch/include/freeswitch` and the pkg-config file at
  `/usr/local/freeswitch/lib/pkgconfig/freeswitch.pc`.
- freeDiameter libraries + dictionary extensions. On Debian/Ubuntu:

```bash
sudo apt-get install -y libfreediameter-dev freediameter-extensions
# optional, for the leak-check test gate:
sudo apt-get install -y valgrind
```

`freediameter-extensions` matters: it provides `dict_dcca.fdx` and `dict_dcca_3gpp.fdx`, the
plug-in dictionaries that teach freeDiameter the 3GPP AVPs (CC-Time, Subscription-Id,
User-Identity, ...). On Ubuntu they install to `/usr/lib/freeDiameter/`.

### 3.2 Build and install the module

```bash
git clone <this repo> && cd mod_diameter
make            # builds mod_diameter.so against pkg-config freeswitch
sudo make install   # copies it into FreeSWITCH's module directory
```

The `Makefile` is deliberately trivial. If your FreeSWITCH lives somewhere non-standard, edit
the `PKG_CONFIG_PATH` at the top.

### 3.3 Tell FreeSWITCH to load it

In `autoload_configs/modules.conf.xml`:

```xml
<load module="mod_diameter"/>
```

The module **fails to load** (on purpose) if:

- `diameter.conf.xml` is missing or has no `freediameter-config` setting,
- the freeDiameter config file doesn't parse (bad peer entry, missing TLS certs, ...),
- any `<avp name="...">` in your templates names an AVP the dictionary doesn't know
  (the log names the offending AVP — fix the name or add a `<define>`).

This is load-time validation: a typo breaks module startup loudly instead of breaking call #3187
at 2am silently.

> ⚠️ **One-shot lifecycle:** you cannot `unload mod_diameter` and then `load mod_diameter`
> again in the same running FreeSWITCH — freeDiameter's core can only be initialized once per
> process. The module detects this and **refuses the second load** (log: `freeDiameter cannot be
> re-initialised after unload; restart FreeSWITCH`). Restart FreeSWITCH to reload the module binary. (Reloading the XML *configuration*
> works fine at runtime — see [`diameter reload`](#12-the-diameter-api-command).)

---

## 4. freeDiameter Configuration

The module reads one setting — `freediameter-config` — pointing at a standard
`freeDiameter.conf`. Everything about *being a Diameter node* lives there: identity, realm,
transport, TLS, peers, dictionaries. The module adds nothing on top; any freeDiameter
documentation applies unchanged.

A minimal, commented, production-shaped example:

```
# ── Identity ──────────────────────────────────────────────────────────────
# Your Diameter identity (DiameterIdentity). Sent in every message's
# Origin-Host. Must be an FQDN; does NOT need to resolve in DNS for the
# ConnectPeer below (we give an explicit IP), but pick something meaningful.
Identity = "as1.ims.example.com";
Realm    = "ims.example.com";

# ── Transport ─────────────────────────────────────────────────────────────
Port    = 3868;        # our listening port (plain)
SecPort = 5868;        # our listening port (TLS)
No_SCTP;               # comment this out if your kernel+peers do SCTP

# ── TLS ───────────────────────────────────────────────────────────────────
# freeDiameter REQUIRES credentials even if every peer uses No_TLS.
# Self-signed is fine for lab use:
#   openssl req -new -x509 -days 3650 -nodes -newkey rsa:2048 \
#     -keyout key.pem -out cert.pem -subj "/CN=as1.ims.example.com"
TLS_Cred = "/etc/freeDiameter/cert.pem", "/etc/freeDiameter/key.pem";
TLS_CA   = "/etc/freeDiameter/ca.pem";

# ── Dictionaries ──────────────────────────────────────────────────────────
# Load order matters: dcca_3gpp depends on dcca which depends on nasreq.
# Path is /usr/lib/freeDiameter/ on Ubuntu (check: ls /usr/lib/freeDiameter/)
LoadExtension = "/usr/lib/freeDiameter/dict_nasreq.fdx";
LoadExtension = "/usr/lib/freeDiameter/dict_dcca.fdx";
LoadExtension = "/usr/lib/freeDiameter/dict_dcca_3gpp.fdx";

# ── Peers ─────────────────────────────────────────────────────────────────
# One ConnectPeer per HSS / OCS / DRA. freeDiameter connects, performs the
# CER/CEA capability handshake, sends watchdogs, and reconnects on failure —
# all automatic.
ConnectPeer = "hss1.ims.example.com" { ConnectTo = "10.0.0.10"; Port = 3868; No_TLS; No_SCTP; };
ConnectPeer = "ocs1.ims.example.com" { ConnectTo = "10.0.0.20"; Port = 3868; No_TLS; No_SCTP; };
```

### How routing works (so you know where messages go)

You do **not** pick a peer per request. The module stamps each request with a
`Destination-Realm` AVP (from your `<application dest-realm="...">` — next section), and
freeDiameter routes it to a connected peer that (a) serves that realm and (b) advertised
support for that application during CER/CEA. With one HSS and one OCS in the same realm this
"just works": the HSS advertises Sh, the OCS advertises Ro, and messages find the right box. In
bigger networks you point `ConnectPeer` at a DRA (Diameter Routing Agent) and let it fan out.

### How the module advertises YOUR applications

At load, for every `<application>` in your XML config, the module registers the app with
freeDiameter (`fd_disp_app_support`) **before** the peer connections start — so your CER
correctly advertises "I speak Sh and Ro", and peers will accept and route accordingly. You
configure nothing for this; it's derived from the applications section.

> ⚠️ **Adding an application with `diameter reload`:** the capability list is exchanged when a
> peer *connects*. A new application added at runtime is registered locally (requests work) but
> peers that are already connected don't know it until they reconnect, and may answer `3007`
> APPLICATION_UNSUPPORTED or ignore the request. The module logs a WARNING naming the new
> application. Reconnect the peers or restart FreeSWITCH before relying on it. Changing commands
> or templates of an *existing* application needs no reconnect.

---

## 5. Module Configuration (`diameter.conf.xml`)

Lives with your other FreeSWITCH configs (`autoload_configs/diameter.conf.xml`). Full annotated
example, then every element in detail:

```xml
<configuration name="diameter.conf" description="Diameter MMTel AS Integration">

  <settings>
    <param name="freediameter-config" value="/etc/freeDiameter/freeDiameter.conf"/>
    <param name="default-timeout-ms"  value="5000"/>
  </settings>

  <dictionary>
    <define name="User-Identity"   code="700" vendor-id="10415" base-type="grouped"/>
    <define name="User-Data"       code="606" vendor-id="10415" base-type="octetstring"/>
    <define name="Data-Reference"  code="703" vendor-id="10415" base-type="integer32"/>
    <define name="Public-Identity" code="601" vendor-id="10415" base-type="octetstring"/>
  </dictionary>

  <applications>
    <application id="16777217" name="Sh" vendor-id="10415" dest-realm="ims.example.com">
      <command code="306" name="UDR">
        <avp name="User-Identity" mandatory="true">
          <avp name="Public-Identity" source="var" value="sip_to_uri" mandatory="true"/>
        </avp>
        <avp name="Data-Reference"     source="const" value="0" mandatory="true"/>
        <avp name="Auth-Session-State" source="const" value="1" mandatory="true"/>
      </command>
      <command code="309" name="PNR"/>
    </application>

    <application id="4" name="Ro" dest-realm="ims.example.com">
      <command code="272" name="CCR">
        <avp name="Service-Context-Id" source="const" value="32260@3gpp.org" mandatory="true"/>
        <avp name="CC-Request-Type"    source="var"   value="cc_request_type"   mandatory="true"/>
        <avp name="CC-Request-Number"  source="var"   value="cc_request_number" mandatory="true"/>
        <avp name="Subscription-Id">
          <avp name="Subscription-Id-Type" source="const" value="0"/>
          <avp name="Subscription-Id-Data" source="var"   value="caller_id_number"/>
        </avp>
        <avp name="Multiple-Services-Credit-Control">
          <avp name="Requested-Service-Unit">
            <avp name="CC-Time" source="var" value="cc_requested_time"/>
          </avp>
        </avp>
      </command>
    </application>
  </applications>
</configuration>
```

### 5.1 `<settings>`

| Param | Meaning | Default |
|---|---|---|
| `freediameter-config` | Absolute path to the freeDiameter config file (section 4) | **required** |
| `default-timeout-ms`  | How long a request waits for its answer when the dialplan doesn't say `timeout=`. Must be a positive integer, else the load fails | `5000` |
| `sanitize-crlf` | Replace CR and LF in AVP values copied into `diameter_avp_*` channel variables with spaces, so a peer-supplied value can't split a SIP header if your dialplan copies it into one. (`User-Data` XML stays valid; whitespace between tags is insignificant.) Event headers are **not** sanitized | `true` |
| `fail-fast` | `true` ⇒ with no peer in OPEN state a request fails at once with `NO_PEER` (API: `-ERR NO_PEER`) instead of waiting out the timeout | `false` |
| `log-avp-values` | `true` ⇒ the DEBUG log prints every decoded AVP value. Off by default because values can be subscriber data (MSISDN, `User-Data`); the log then shows names only | `false` |

Numeric attributes everywhere in the config (`id`, `vendor-id`, `code`, `answer-timeout-ms`, …)
are parsed strictly: junk, negatives or values above 2³²−1 fail the load instead of silently
becoming `0`. Duplicate application names/ids and duplicate command names/codes within an
application are rejected too.

### 5.2 `<dictionary>` — defining missing AVPs

freeDiameter can only encode AVPs its dictionary knows. The `.fdx` extensions cover most 3GPP
AVPs, but the packaged versions have gaps (some Sh AVPs, for instance). Rather than patching C
dictionaries, declare the missing ones here:

| Attribute | Meaning |
|---|---|
| `name` | The AVP name you'll use in templates — pick the official 3GPP name |
| `code` | The AVP code from the 3GPP spec (e.g. User-Identity = 700 per TS 29.329) |
| `vendor-id` | `10415` for all 3GPP AVPs; omit for IETF base AVPs |
| `base-type` | One of `octetstring` `integer32` `integer64` `unsigned32` `unsigned64` `float32` `float64` `grouped` |
| `m-bit` | Optional M-bit (Mandatory) rule: `must` (default — M set when sending, M required when receiving), `may` (sent clear, not checked on receive — use for AVPs peers send either way), `must-not` (sent clear, M forbidden on receive). A received AVP that breaks the rule fails dictionary validation and the whole message is discarded |

Semantics: the module searches the dictionary **by name first**. If the AVP already exists
(because an `.fdx` defines it), your `<define>` is silently skipped — **the dictionary always
wins**, so a define can never corrupt a correct dictionary. Defines that clash on code produce
a load-time warning and are skipped. This is the *only* place a type ever appears in the config;
everywhere else, types come from the dictionary.

> Tip: to check whether an AVP is already known, just use it in a template and load the module —
> the error message names exactly what's missing.

### 5.3 `<application>` — one per Diameter application

| Attribute | Meaning |
|---|---|
| `id` | The Diameter Application-Id: Sh = `16777217`, Ro = `4` (Credit-Control), Rf = `3` (Base Accounting) |
| `name` | Your handle for it — this is what `app=` in the dialplan refers to |
| `vendor-id` | If present (e.g. `10415`), requests carry a **Vendor-Specific-Application-Id** grouped AVP; if absent, a plain **Auth-Application-Id**. Sh is vendor-specific; Ro/Rf are not |
| `dest-realm` | The value stamped into every request's `Destination-Realm` AVP — this is what freeDiameter routes on |

The application (and its commands) are also created in the freeDiameter dictionary at load time
if no extension defined them — which is how Sh's UDR command works at all (no packaged
dictionary defines it).

### 5.4 `<command>` — one per message type you send or receive

| Attribute | Meaning |
|---|---|
| `code` | The Diameter Command-Code (UDR = 306, CCR = 272, ACR = 271, PNR = 309...) |
| `name` | Your handle — what `command=` refers to in the dialplan |
| `answer-result` | *Inbound only.* What is sent back to a received request of this command. Either a Result-Code name (default `DIAMETER_SUCCESS`; e.g. `DIAMETER_UNABLE_TO_COMPLY`) or `exp:<vendor>:<code>` (e.g. `exp:10415:5001`) for a grouped **Experimental-Result** — the form Sh/Cx errors use |
| `answer-timeout-ms` | *Inbound only.* `1`–`10000`: hold the answer this long so a script can choose it (see §11). Absent/`0` ⇒ answer immediately with `answer-result` |

A command with `<avp>` children is a **request template** (something you send) and is *never*
answered as a server: if a peer happens to send you the same command code you get `3001`. A command
with no `<avp>` children (like `PNR` above) exists so the dictionary knows the command — required for
**receiving** it in server mode and answering it.

An inbound command may carry an **`<answer>`** child holding extra AVPs for the answer, e.g.
`<answer><avp name="Origin-State-Id" source="const" value="42"/></answer>`. Only `source="const"`
leaves are allowed (there is no channel at answer time); grouped AVPs work. Anything else fails the
load with `<answer> AVPs must be valid and source="const"`.

### 5.5 `<avp>` — the payload template

| Attribute | Meaning |
|---|---|
| `name` | AVP name, resolved against the dictionary at module load. Unknown name ⇒ module load fails naming it |
| `source` | `var` — the value comes from a channel variable at call time. `const` — the value is the literal string in `value`. Omit for grouped AVPs (their value is their children) |
| `value` | The channel-variable *name* (for `var`) or the literal (for `const`) |
| `repeat` | `true` ⇒ emit one AVP per variable `value`, `value_2`, `value_3`, … (see below). Needs `source="var"` or child `<avp>`s; rejected on `const` leaves |
| `mandatory` | `true` ⇒ if the variable is unset at call time, the whole request fails locally with `LOCAL_MISSING_AVP` and **nothing is sent**. Default: unset variables silently omit the AVP (the normal 3GPP pattern — most AVPs are optional) |

Nesting `<avp>` elements produces **grouped AVPs**, to any depth. A grouped AVP whose children
all end up omitted is itself omitted (unless marked mandatory, which then fails the request).

**Repeated AVPs.** Many 3GPP AVPs may occur several times (`Subscription-Id` for MSISDN + SIP URI,
several `Data-Reference`s in a Sh UDR). Mark the template `repeat="true"` and set numbered
variables — the same `_2`, `_3` suffixing the decoder uses for repeated answer AVPs:

```xml
<avp name="Subscription-Id" repeat="true">
  <avp name="Subscription-Id-Type" source="var" value="sub_type"/>
  <avp name="Subscription-Id-Data" source="var" value="sub_id"/>
</avp>
```

```xml
<action application="set" data="sub_type=0"/>   <action application="set" data="sub_id=14155550100"/>
<action application="set" data="sub_type_2=2"/> <action application="set" data="sub_id_2=sip:alice@ims.example.com"/>
```

This sends two `Subscription-Id` groups. Rules: iteration *n* looks up every `var` child with the
`_n` suffix (`const` children are unchanged); it **stops at the first iteration where no variable
supplied a value** (so `sub_id_4` after a gap at 3 is ignored); the cap is 64; `mandatory` is only
enforced for the first occurrence. Also works as an `avp:` override on the `diameter request` API.

**There is no `type` attribute.** The encoder asks the dictionary what type each AVP is and
converts your string value accordingly (`"0"` becomes a 32-bit integer for an Integer32 AVP,
stays text for an OctetString/UTF8String AVP, etc.). One source of truth, zero chances to
contradict it.

Two derived types look like OctetStrings but are not text on the wire, so the encoder converts
them using the dictionary's own callbacks: **Time** takes a Unix epoch in seconds
(`event_ts=1767225600`), **Address** takes IPv4/IPv6 text (`host_ip=192.0.2.7`). A value that does
not parse fails the request locally with `LOCAL_MISSING_AVP` and the AVP name in
`diameter_error_detail`. An *empty* variable counts as unset, so it cannot satisfy `mandatory`.

### 5.6 Values you never configure (auto-injected header AVPs)

Every request automatically gets, in this order, before your payload AVPs:

| AVP | Where the value comes from |
|---|---|
| `Session-Id` | The `diameter_session_id` channel variable if set (pin it for CCR-I/U/T continuity — §9.3); otherwise generated fresh per request (`<identity>;<high>;<low>` format) |
| `Origin-Host` | freeDiameter config `Identity` |
| `Origin-Realm` | freeDiameter config `Realm` |
| `Destination-Realm` | The application's `dest-realm` attribute |
| `Vendor-Specific-Application-Id { Vendor-Id, Auth-Application-Id }` | When the application has `vendor-id` |
| `Auth-Application-Id` | When it doesn't |

Config templates carry **payload only**.

---

## 6. What Actually Goes On the Wire

Given the Sh config above and a call where `sip_to_uri=sip:alice@ims.example.com`, executing
`diameter_request app=Sh command=UDR` transmits exactly this (as freeDiameter's debug dump
would show it):

```
'User-Data-Request'                          ← command 306, flags R P (request, proxiable)
  Version: 0x01
  Application: 16777217 (3GPP Sh)
  Hop-by-Hop / End-to-End IDs: <stack-generated, used to match the answer>

  AVP: Session-Id(263)            l=52  f=-M  val="as1.ims.example.com;1783412345;7"
  AVP: Origin-Host(264)           l=27  f=-M  val="as1.ims.example.com"
  AVP: Origin-Realm(296)          l=23  f=-M  val="ims.example.com"
  AVP: Destination-Realm(283)     l=23  f=-M  val="ims.example.com"
  AVP: Vendor-Specific-Application-Id(260)  l=32  f=-M  val=(grouped)
     AVP: Vendor-Id(266)               l=12  f=-M  val=10415
     AVP: Auth-Application-Id(258)     l=12  f=-M  val=16777217
  AVP: User-Identity(700)         l=52  f=VM  vendor=10415  val=(grouped)     ┐
     AVP: Public-Identity(601)    l=40  f=VM  vendor=10415                    │ your
          val="sip:alice@ims.example.com"                                     │ template
  AVP: Data-Reference(703)        l=16  f=VM  vendor=10415  val=0             │
  AVP: Auth-Session-State(277)    l=12  f=-M  val=1 (NO_STATE_MAINTAINED)     ┘
```

Reading that mapping backwards tells you the whole system: **first five AVPs = automatic,
everything after = your `<avp>` template in file order**, with `source="var"` values pulled
from the channel at that instant.

The answer (UDA) is decoded with **zero configuration** — the decoder walks every AVP in the
answer recursively and flattens it into channel variables:

| Answer AVP | Channel variable |
|---|---|
| Top-level `User-Data` | `diameter_avp_User-Data` |
| `Result-Code` | `diameter_avp_Result-Code` *and* the shortcut `diameter_result_code` |
| Grouped child, e.g. `Experimental-Result` → `Experimental-Result-Code` | `diameter_avp_Experimental-Result_Experimental-Result-Code` |
| Second occurrence of a repeated AVP | `..._2` suffix on the group, children under `..._2_...` |
| Time AVP (Event-Timestamp, ...) | Unix epoch seconds, e.g. `diameter_avp_Event-Timestamp` = `1767225600` |
| Address AVP (Host-IP-Address, ...) | IPv4/IPv6 text, e.g. `192.0.2.7` |
| AVP the dictionary doesn't know | `diameter_avp_Unknown-<vendor>-<code>` = `<undecoded>` |
| OctetString containing NUL/control bytes (e.g. binary addresses) | `diameter_avp_<Name>` holds the text up to the first NUL **and** `diameter_avp_<Name>-hex` holds *all* bytes as lowercase hex |

Decoder limits: OctetStrings are cut at 64 KB (a WARNING is logged); Grouped AVPs nested deeper
than 16 levels are not expanded (WARNING) — a peer can't make the decoder recurse unboundedly;
floats print with full precision. With `sanitize-crlf` on (default) CR/LF are replaced by spaces
in the *channel variables* (not in the event headers).

---

## 7. Using It From the Dialplan

### 7.1 The application

```xml
<action application="diameter_request"
        data="app=Sh command=UDR [timeout=8000] [fire-and-forget=true]"/>
```

| Argument | Meaning |
|---|---|
| `app=` | An `<application name=...>` from your config |
| `command=` | A `<command name=...>` under that application |
| `timeout=` | Per-request timeout in ms (else `default-timeout-ms`) |
| `fire-and-forget=true` | Return immediately after dispatch. **No channel variables are set** — the answer arrives only as a `diameter::answer` ESL event |

### 7.2 The result contract (memorize this table)

After a (non-fire-and-forget) `diameter_request` returns, the channel has:

| `diameter_result` | Meaning | What else is set |
|---|---|---|
| `OK` | An answer arrived — **including Diameter error answers** | `diameter_result_code` (2001, 4012, 5003, ...) and every decoded AVP as `diameter_avp_<Name>` |
| `TIMEOUT` | No answer within the timeout | — |
| `SEND_FAILED` | The stack refused the dispatch outright | — |
| `LOCAL_MISSING_AVP` | A `mandatory="true"` variable was unset; **nothing was sent** | `diameter_error_detail` = the offending AVP name |
| `LOCAL_ENCODE_ERROR` | freeDiameter failed while building the request (not a template problem); nothing was sent | `diameter_error_detail` = `freediameter-internal` |
| `LOCAL_BAD_REQUEST` | Missing/unknown `app=`/`command=` in `diameter_request` | `diameter_error_detail` = reason |
| `NO_PEER` | Only with `fail-fast=true`: no peer is in OPEN state, so nothing was sent and no time was spent waiting | `diameter_error_detail` = `no Diameter peer in OPEN state` |

Every non-fire-and-forget call also sets **`diameter_result_class`**, so the dialplan can branch on
grant vs deny without parsing codes:

| `diameter_result_class` | When |
|---|---|
| `SUCCESS` | Result-Code 2xxx |
| `PROTOCOL_ERROR` / `TRANSIENT_FAILURE` / `PERMANENT_FAILURE` | 3xxx / 4xxx (e.g. 4012 credit limit) / 5xxx |
| `INFORMATIONAL` | 1xxx |
| `UNKNOWN` | Answer arrived with no usable Result-Code |
| `NO_ANSWER` | `TIMEOUT` or `SEND_FAILED` |
| `LOCAL_ERROR` | `LOCAL_*` results and `NO_PEER` — nothing was sent |

All `diameter_result*`, `diameter_error_detail` and `diameter_avp_*` variables are **cleared at
the start of each call** (before anything can fail), so a local error, timeout or error answer can
never be mistaken for the previous request's grant. A fire-and-forget call does not clear or set
results; if its dispatch fails outright it sets `diameter_result=SEND_FAILED`.

Two deliberate design points beginners trip over:

1. **`OK` + code 4012 is a successful transaction.** Transport success and application meaning
   are separate. "The OCS said no credit" is an answer, not an error — *your dialplan* decides
   whether that means hanging up.
2. **The module never touches call state.** No auto-hangup on timeout, ever. Fail-open
   ("HSS is down, let the call through") vs fail-closed ("no charging answer, kill the call")
   is policy, and policy lives in the dialplan:

```xml
<!-- fail-closed on charging, fail-open on profile lookup -->
<action application="diameter_request" data="app=Ro command=CCR"/>
<condition field="${diameter_result}" expression="^OK$">
  <anti-action application="hangup" data="NORMAL_TEMPORARY_FAILURE"/>
</condition>
<condition field="${diameter_result_code}" expression="^2001$">
  <anti-action application="hangup" data="PAYMENT_REQUIRED"/>
</condition>
```

### 7.3 From Lua

Channel variables make Lua integration trivial:

```lua
-- Look up the callee's service profile before bridging
session:setVariable("sip_to_uri", "sip:" .. session:getVariable("destination_number")
                                  .. "@ims.example.com")
session:execute("diameter_request", "app=Sh command=UDR")

if session:getVariable("diameter_result") == "OK"
   and session:getVariable("diameter_result_code") == "2001" then
    local profile = session:getVariable("diameter_avp_User-Data")   -- Sh-Data XML blob
    if profile and profile:find("<cfu%-active>true") then
        session:setVariable("cf_target", parse_cfu_target(profile)) -- your parser
    end
end
```

---

### 7.4 Sending at hangup, Time and Address AVPs

**`diameter_on_hangup`** queues a fire-and-forget request for when the channel hangs up, however
the call ends, so a dropped call still closes its charging session:

```xml
<action application="diameter_on_hangup"
        data="app=Ro command=CCR set:cc_request_type=3 set:cc_request_number=2"/>
```

`set:<var>=<val>` tokens are applied just before sending. Call it once per request to queue; there
is no result variable (listen for `diameter::answer`).

**Time and Address AVPs** (Event-Timestamp, SIP-Request-Timestamp, Host-IP-Address, ...) take a
Unix epoch in seconds and IPv4/IPv6 text respectively; the module converts them to the wire formats
(NTP seconds, family-prefixed address) and decodes them back the same way. A value that doesn't
parse fails locally with `LOCAL_MISSING_AVP`, naming the AVP. An unset or empty variable counts as
missing.

---

### 7.5 A complete MMTel call, start to finish

Sections 8–11 each cover one interface. This is how they fit together for one call. The
subscriber `alice` is called; the AS fetches her profile (Sh), reserves credit (Ro), bridges the
call, and makes sure charging is closed and the offline record is written however the call ends.

**Config needed** (all shown earlier): Sh `UDR` (§5), Ro `CCR` with `CC-Request-Type`,
`CC-Request-Number`, `Event-Timestamp` (§9.1) and `Multiple-Services-Credit-Control` (§5), Rf `ACR`
(§10), and Sh `PNR` for inbound pushes (§11).

```xml
<extension name="mmtel_terminating">
  <condition field="destination_number" expression="^(\d+)$">
    <!-- 1. Sh: fetch the service profile. Fail OPEN: no profile → plain call -->
    <action application="set" data="sip_to_uri=sip:$1@ims.example.com"/>
    <action application="diameter_request" data="app=Sh command=UDR timeout=2000"/>
    <action application="log" data="INFO Sh ${diameter_result}/${diameter_result_class}"/>

    <!-- 2. Ro: reserve credit when the call is answered. Fail CLOSED -->
    <action application="answer"/>
    <action application="set" data="event_ts=${strepoch()}"/>
    <action application="set" data="cc_request_type=1"/>
    <action application="set" data="cc_request_number=0"/>
    <action application="set" data="cc_requested_time=60"/>
    <action application="diameter_request" data="app=Ro command=CCR"/>
  </condition>

  <!-- a second, sibling condition: its actions run only if the OCS granted (2xxx) -->
  <condition field="${diameter_result_class}" expression="^SUCCESS$">
    <!-- keep the Session-Id so CCR-U/T belong to this session (§9.3) -->
    <action application="set" data="diameter_session_id=${diameter_avp_Session-Id}"/>

    <!-- 3. Safety nets: queue the closing records NOW, they fire however the call ends -->
    <action application="diameter_on_hangup"
            data="app=Ro command=CCR set:cc_request_type=3 set:cc_request_number=1 set:cc_requested_time="/>
    <action application="set" data="acct_record_type=2"/>
    <action application="set" data="acct_record_number=0"/>
    <action application="diameter_request" data="app=Rf command=ACR fire-and-forget=true"/>
    <action application="diameter_on_hangup"
            data="app=Rf command=ACR set:acct_record_type=4 set:acct_record_number=1"/>

    <!-- 4. Bridge -->
    <action application="bridge" data="sofia/internal/${destination_number}@${ims_core}"/>
    <anti-action application="hangup" data="PAYMENT_REQUIRED"/>
  </condition>
</extension>
```

What each step uses and produces:

| Step | Module feature | You read / write | Event published |
|---|---|---|---|
| 1 Profile lookup | `diameter_request` (waits) | in: `sip_to_uri`; out: `diameter_avp_User-Data`, `diameter_result_class` | `diameter::answer` |
| 2 Credit reservation | `diameter_request` (waits) | in: `cc_*`, `event_ts`; out: `..._Granted-Service-Unit_CC-Time`, `diameter_avp_Session-Id` | `diameter::answer` |
| 3a Closing records | `diameter_on_hangup` (queued) | in: `set:` tokens | one `diameter::answer` per request, at hangup |
| 3b Rf START | `diameter_request fire-and-forget=true` (returns at once) | in: `acct_*` | `diameter::answer` |
| 4 Hangup (any cause) | state handler sends the queued requests in order: CCR-T, then ACR-Stop | — | `diameter::answer` ×2 |
| Any time | server mode (§11) | HSS pushes a PNR | `diameter::request`; the module answers |

Things this flow deliberately does *not* do for you:

- **Policy.** `diameter_result_class` is tested in the dialplan; Sh fails open, Ro fails closed.
  Change that by changing two lines, not the module.
- **Quota supervision.** If the OCS grants 60 s you still need a timer (Lua, §9.3) to send CCR-U
  before it runs out. The queued CCR-T is a *fallback* that closes the session; it cannot report
  usage because `set:` values are fixed when queued.
- **Ordering across calls.** `cc_request_number` is yours to count (0 for CCR-I, then +1 each).

Cache invalidation (an inbound PNR) is independent of any call: subscribe to
`diameter::request` as in §11 and drop the cached profile when `DM-Command-Code` is `309`.

---

## 8. The Sh Interface — Real UDR/UDA Walkthrough

**Scenario:** an INVITE arrives for `sip:alice@ims.example.com`. Before providing services, the
AS pulls Alice's MMTel service profile (stored as *repository data* on the HSS).

**Step 1 — config** (already shown in §5): Sh application `16777217`/vendor `10415`, UDR
command 306 with `User-Identity{Public-Identity}`, `Data-Reference=0` (0 = RepositoryData per
TS 29.328 — *which kind of data* you're asking for), `Auth-Session-State=1`
(NO_STATE_MAINTAINED — Sh is a stateless interface; this AVP is required by RFC 6733 rules and
real HSSes reject requests without it).

**Step 2 — dialplan:**

```xml
<extension name="mmtel_profile_lookup">
  <condition field="destination_number" expression="^(\d+)$">
    <action application="set" data="sip_to_uri=sip:$1@ims.example.com"/>
    <action application="diameter_request" data="app=Sh command=UDR"/>
    <action application="log" data="INFO Sh: ${diameter_result}/${diameter_result_code}"/>
    <!-- profile now in ${diameter_avp_User-Data}; act on it, then continue routing -->
  </condition>
</extension>
```

**Step 3 — what happens:** the exact wire message from §6 goes to the HSS. It answers:

```
'User-Data-Answer'
  AVP: Session-Id(263)        val=<mirrored from the request>
  AVP: Result-Code(268)       val=DIAMETER_SUCCESS (2001)
  AVP: Origin-Host/Origin-Realm ...
  AVP: User-Data(606)         val="<Sh-Data><RepositoryData>
         <ServiceIndication>mmtel-services</ServiceIndication>
         <ServiceData>...call-forwarding config XML...</ServiceData>
       </RepositoryData></Sh-Data>"
```

**Step 4 — your channel now has:**

```
diameter_result           = OK
diameter_result_code      = 2001
diameter_avp_Result-Code  = 2001
diameter_avp_User-Data    = <Sh-Data><RepositoryData>...</RepositoryData></Sh-Data>
```

Parse the Sh-Data XML in Lua and implement your service logic. That's the whole loop.

**Other Sh operations** are just more `<command>` templates — same machinery:

| Operation | Command code | Typical payload AVPs |
|---|---|---|
| PUR (write profile data back) | 307 | User-Identity, Data-Reference, User-Data |
| SNR (subscribe to change notifications) | 308 | User-Identity, Data-Reference, Subs-Req-Type (0=subscribe) |
| PNR (HSS pushes a change to you) | 309 | *inbound* — see [server mode](#11-server-mode--receiving-pnr-and-rar) |

> **AVP code note:** some HSS implementations place the UDA payload in `User-Data` code 606
> (shared with Cx, the reading in recent 3GPP releases) and some in code 702 (the classic Sh
> code). Decoding is generic, so both arrive — just under whatever name your dictionary gives
> that code. The sandbox config `<define>`s both so either decodes with a proper name.

---

## 9. The Ro Interface — Online Charging Examples

Ro is DCCA (RFC 4006) credit control: application id **4**, command **CCR/CCA (272)**. The
CCR's `CC-Request-Type` distinguishes four flavors:

| CC-Request-Type | Name | When |
|---|---|---|
| 1 | INITIAL_REQUEST | Call answered — reserve first quota |
| 2 | UPDATE_REQUEST | Quota running out — reserve more |
| 3 | TERMINATION_REQUEST | Call ended — report final usage |
| 4 | EVENT_REQUEST | One-shot charge (SMS, feature activation) |

Because the module is a generic message layer, *you* drive this sequence from Lua — the module
sends whatever CCR you ask for and hands you the decoded CCA.

### 9.1 Event-based charging (simplest, fully supported)

Charge one unit for a feature activation, decide by the answer:

```xml
<action application="set" data="cc_request_type=4"/>
<action application="set" data="cc_request_number=0"/>
<action application="set" data="cc_requested_time=1"/>
<action application="diameter_request" data="app=Ro command=CCR"/>
<condition field="${diameter_result_code}" expression="^2001$">
  <action application="playback" data="feature_activated.wav"/>
  <anti-action application="playback" data="insufficient_funds.wav"/>
</condition>
```

Charging records usually want the time of the event. Add `Event-Timestamp` (a Time AVP, §5.5) to
the template and set a variable:

```xml
<avp name="Event-Timestamp" source="var" value="event_ts"/>
```
```xml
<action application="set" data="event_ts=${strepoch()}"/>   <!-- Unix seconds; sent as NTP time -->
```

### 9.2 Reading the CCA — grouped and repeated AVPs

The OCS grants quota inside nested grouped AVPs. A CCA like:

```
AVP: Multiple-Services-Credit-Control  (grouped)
   AVP: Granted-Service-Unit  (grouped)
      AVP: CC-Time  val=60
   AVP: Result-Code val=2001
AVP: Multiple-Services-Credit-Control  (grouped)      ← a second MSCC instance
   AVP: Granted-Service-Unit  (grouped)
      AVP: CC-Time  val=30
```

decodes to — note how every nesting level appears in the name, and the repeat gets `_2`:

```
diameter_avp_Multiple-Services-Credit-Control_Granted-Service-Unit_CC-Time    = 60
diameter_avp_Multiple-Services-Credit-Control_Result-Code                     = 2001
diameter_avp_Multiple-Services-Credit-Control_2_Granted-Service-Unit_CC-Time  = 30
```

### 9.3 Session-based charging (CCR-I/U/T) — the Session-Id rule

> 📌 RFC 4006 session charging requires CCR-I, every CCR-U, and the CCR-T to carry the
> **same** Diameter `Session-Id`. By default the module generates a fresh Session-Id per
> request, so you must **pin it**: after CCR-I, the answer mirrors the Session-Id back as
> `diameter_avp_Session-Id` — copy that into the `diameter_session_id` channel variable, and
> every subsequent request on the channel reuses it. That's the one extra line in the loop
> below (and it's the only thing that distinguishes a session sequence from one-shot requests).

```lua
-- ro_charging.lua — quota-driven call supervision skeleton
local ccr_number = 0

local function send_ccr(session, req_type, used)
    session:setVariable("cc_request_type", tostring(req_type))
    session:setVariable("cc_request_number", tostring(ccr_number))
    ccr_number = ccr_number + 1
    if used then session:setVariable("cc_used_time", tostring(used)) end
    session:setVariable("cc_requested_time", "60")
    session:execute("diameter_request", "app=Ro command=CCR")
    if session:getVariable("diameter_result") ~= "OK"
       or session:getVariable("diameter_result_code") ~= "2001" then
        return nil
    end
    return tonumber(session:getVariable(
        "diameter_avp_Multiple-Services-Credit-Control_Granted-Service-Unit_CC-Time"))
end

local granted = send_ccr(session, 1)            -- CCR-INITIAL at answer
if not granted then session:hangup("PAYMENT_REQUIRED") return end

-- pin the Session-Id for the rest of the charging session (RFC 4006 continuity)
session:setVariable("diameter_session_id", session:getVariable("diameter_avp_Session-Id"))

while session:ready() do
    session:sleep((granted - 5) * 1000)          -- wake 5s before quota expiry
    if not session:ready() then break end
    granted = send_ccr(session, 2, granted)      -- CCR-UPDATE: report + re-reserve
    if not granted then session:hangup("PAYMENT_REQUIRED") return end
end

send_ccr(session, 3, granted)                    -- CCR-TERMINATE at hangup
```

> 🛟 **Safety net for the CCR-T.** The Lua loop ends the session only if it runs to the end; a
> dropped call or a crashed script would leave the OCS holding a reservation. Queue the terminate
> as soon as CCR-I is granted: `diameter_on_hangup app=Ro command=CCR set:cc_request_type=3
> set:cc_request_number=<n>` (§7.4). Its values are fixed when queued, so it cannot carry
> `Used-Service-Unit`; if you must report usage, keep the Lua CCR-T for the normal path and use
> the queued one only as the fallback.

(To report used units in CCR-U/T, extend the CCR template with a
`Used-Service-Unit { CC-Time source="var" value="cc_used_time" }` group — non-mandatory, so
CCR-I simply omits it when the variable is unset. One template serves all four request types.)

---

## 10. The Rf Interface — Offline Charging

Rf is base Diameter accounting: application id **3**, command **ACR/ACA (271)**. No new code —
purely configuration:

```xml
<application id="3" name="Rf" dest-realm="ims.example.com">
  <command code="271" name="ACR">
    <avp name="Accounting-Record-Type"   source="var" value="acct_record_type"   mandatory="true"/>
    <avp name="Accounting-Record-Number" source="var" value="acct_record_number" mandatory="true"/>
    <avp name="User-Name"                source="var" value="caller_id_number"/>
  </command>
</application>
```

`Accounting-Record-Type`: 1=EVENT, 2=START, 3=INTERIM, 4=STOP. The natural pattern is
**fire-and-forget from call hooks** — billing records shouldn't delay call teardown:

```xml
<action application="set" data="acct_record_type=2"/>
<action application="set" data="acct_record_number=0"/>
<action application="diameter_request" data="app=Rf command=ACR fire-and-forget=true"/>
<!-- queue the STOP record now so it is sent however the call ends (§7.4) -->
<action application="diameter_on_hangup"
        data="app=Rf command=ACR set:acct_record_type=4 set:acct_record_number=1"/>
```

Delivery confirmation, if you care, arrives on the `diameter::answer` ESL event.

---

## 11. Server Mode — Receiving PNR and RAR

An AS doesn't only ask questions; the network calls back:

- **Sh PNR** (Push-Notification-Request, code 309): after you subscribe with SNR, the HSS pushes
  profile changes to you.
- **Ro RAR** (Re-Auth-Request): the OCS demands an immediate CCR-U ("balance changed, re-check").

For **every** application in your config, the module registers one inbound dispatch handler
(kept for the life of the process — `diameter reload` never unregisters it, so there is no window
where inbound requests are dropped). Any request that arrives is matched against the configured
commands; if the command isn't configured — or is an outbound template with `<avp>` children —
it is answered `3001 COMMAND_UNSUPPORTED` and no event fires. Otherwise it is:

1. decoded generically (same flattening as answers),
2. published as a **`diameter::request`** ESL event carrying `DM-Command-Code`,
   `DM-Application-Id`, and every `AVP-*` header,
3. **answered** with a mirrored `Session-Id` and the command's `answer-result`
   (default `DIAMETER_SUCCESS`) — immediately, or after your script decides (below).

The module keeps no inbound state — your event consumer holds the reaction logic:

```lua
-- pnr_watcher.lua (run under mod_event_socket / ESL)
con = freeswitch.EventConsumer("CUSTOM", "diameter::request")
for e in (function() return con:pop(1) end) do
    if e:getHeader("DM-Command-Code") == "309" then          -- PNR
        local who  = e:getHeader("AVP-User-Identity_Public-Identity")
        local data = e:getHeader("AVP-User-Data")
        freeswitch.consoleLog("NOTICE", "HSS pushed new profile for " .. who .. "\n")
        profile_cache_invalidate(who, data)                   -- your logic
    end
end
```

### Choosing the answer from a script

Auto-answering `2001` is wrong for some requests — a Ro RAR/ASR for an unknown session should get
`5002 UNKNOWN_SESSION_ID`, and an HSS shouldn't be told a profile update succeeded if you failed
to apply it. Give the command a hold window:

```xml
<command code="258" name="RAR" answer-result="DIAMETER_UNABLE_TO_COMPLY" answer-timeout-ms="2000"/>
```

The event now carries **`DM-Request-Id`**, and the answer waits up to `answer-timeout-ms` for:

```
diameter answer id=<DM-Request-Id> result=<DIAMETER_RESULT_NAME>
```

```lua
-- under mod_event_socket / ESL
if e:getHeader("DM-Command-Code") == "258" then
    local sid = e:getHeader("AVP-Session-Id")
    local result = known_session(sid) and "DIAMETER_SUCCESS" or "DIAMETER_UNKNOWN_SESSION_ID"
    api:executeString("diameter answer id=" .. e:getHeader("DM-Request-Id") .. " result=" .. result)
end
```

If nobody answers in time, the command's `answer-result` is sent — so set it to the *safe*
default. `diameter answer` returns `-ERR no pending request N` when the window already closed.
The result can also be a grouped Experimental-Result, written `exp:<vendor>:<code>` (e.g.
`exp:10415:5001`, Sh `DIAMETER_ERROR_USER_DATA_NOT_AVAILABLE`), in `answer-result` or in
`diameter answer ... result=`; a malformed `exp:` value is logged and answered
`DIAMETER_UNABLE_TO_COMPLY`. The wait is done by a worker thread, not a freeDiameter dispatch
thread, so a slow script never delays answers to your own outbound requests; the cap (10 s) just
bounds how long a request stays pending.

### Extra AVPs in the answer

Add literal AVPs to every answer of a command with an `<answer>` child (const values only,
grouped AVPs allowed, since there is no channel to read variables from):

```xml
<command code="309" name="PNR">
  <answer><avp name="Origin-State-Id" source="const" value="42"/></answer>
</command>
```

A `var` source inside `<answer>` fails the config load. Commands that have ordinary `<avp>`
children are *outbound templates* and are never answered as a server.

The only config requirement: the inbound command must exist under its application (that's the
child-less `<command code="309" name="PNR"/>` from §5) so the dictionary can build the answer.

---

## 12. The `diameter` API Command

Available from `fs_cli` and ESL `api`/`bgapi`:

```
diameter status
diameter reload
diameter request app=<A> command=<C> [uuid=<channel-uuid>] [timeout=<ms>] [avp:<var>=<value> ...]
diameter answer id=<DM-Request-Id> result=<DIAMETER_RESULT_NAME | exp:<vendor>:<code>>
diameter ^^<sep> <any of the above, using <sep> between arguments>
```

**`status`** — is the stack up, and what's configured:

```
freeswitch@internal> diameter status
freeDiameter: running (identity as1.ims.example.com)
application Sh (id 16777217, dest-realm ims.example.com): UDR(306) PNR(309)
application Ro (id 4, dest-realm ims.example.com): CCR(272)
peer hss1.ims.example.com: STATE_OPEN
peer ocs1.ims.example.com: STATE_CLOSED
```

The `peer` lines come from freeDiameter (`STATE_OPEN` is the only state that carries traffic;
`STATE_CLOSED` / `STATE_WAITCNXACK` mean it is down or still connecting). This is the first thing to
check when requests time out; enable `fail-fast` (§5.1) to turn that situation into an instant `NO_PEER`.

**`reload`** — re-reads `diameter.conf.xml` and atomically swaps the template tree. In-flight
requests finish on the old tree; new requests use the new one. Inbound dispatch handlers are
persistent (one per application id), so reload only adds handlers for new application ids; an
application removed from the config simply answers `3001` from then on. A `<define>` for an AVP the dictionary already knows is ignored (the dictionary always wins),
so changing an existing AVP's type needs a restart; new defines, templates and settings apply. The freeDiameter core (peers, connections)
is untouched — to change *peers*, edit `freeDiameter.conf` and restart FreeSWITCH.

**`request`** — send a request without a call. `avp:<var>=<value>` pairs act as the channel
variables your templates reference (they take precedence over the `uuid=` channel's variables
if both are given):

```
freeswitch@internal> diameter request app=Sh command=UDR avp:sip_to_uri=sip:alice@ims.example.com
+OK OK
DM-Result: OK
DM-Result-Code: 2001
AVP-Session-Id: as1.ims.example.com;1783412399;12
AVP-Result-Code: 2001
AVP-User-Data: <Sh-Data>...</Sh-Data>
...
```

This is the fastest way to smoke-test connectivity and templates — no dialplan, no call.

Return convention: `+OK <result>` only when an answer arrived (`OK`); `TIMEOUT` and `SEND_FAILED`
come back as `-ERR TIMEOUT` / `-ERR SEND_FAILED`, so ESL clients can treat the `+OK`/`-ERR` prefix
as success/failure. Other errors: `-ERR LOCAL_MISSING_AVP <name>`, `-ERR LOCAL_BAD_REQUEST unknown
app/command`, `-ERR LOCAL_ENCODE_ERROR`, `-ERR no such channel <uuid>` (bad `uuid=`), and `-ERR too
many arguments` (fewer than 24 tokens are accepted). A blank command prints the usage line.

**`answer`** — reply to a held inbound request (§11):

```
freeswitch@internal> diameter answer id=7 result=DIAMETER_AUTHORIZATION_REJECTED
+OK
```

Arguments are space-separated. To pass a value containing spaces (e.g. a PUR `User-Data` body),
start the command with `^^<char>` to choose another separator:
`diameter ^^| request|app=Sh|command=PUR|avp:user_data=<a b/>`. Peer values in the output have CR/LF
replaced by spaces; timeouts are capped at 60 s. `diameter status` also lists each peer's state.

---

## 13. ESL Events

Both events are `CUSTOM` with these subclasses (subscribe:
`event plain CUSTOM diameter::answer diameter::request`):

### `diameter::answer` — fired for **every** answer/timeout, waited or fire-and-forget

| Header | Content |
|---|---|
| `DM-Result` | `OK` / `TIMEOUT` / `SEND_FAILED` |
| `DM-Result-Code` | Diameter Result-Code (when OK) |
| `DM-Application`, `DM-Command` | Your config names (`Sh`, `UDR`) |
| `DM-Channel-UUID` | Originating channel (absent for API-command requests without `uuid=`) |
| `AVP-<Name>`, `AVP-<Parent>_<Child>`, `AVP-..._2` | Every decoded answer AVP |

### `diameter::request` — fired for every inbound server-mode request

| Header | Content |
|---|---|
| `DM-Command-Code` | e.g. `309` |
| `DM-Application-Id` | e.g. `16777217` |
| `DM-Request-Id` | Only for commands with `answer-timeout-ms`: the id to pass to `diameter answer` |
| `AVP-*` | Every decoded request AVP |

Use cases: microservice-style charging logic that never touches the dialplan (fire-and-forget +
event correlation via `DM-Channel-UUID`), audit/CDR pipelines, PNR cache invalidation (§11).

---

## 14. Testing — From One Command to Full Suite

The repo ships a complete self-contained test environment: a sandboxed FreeSWITCH config, a
scripted Python HSS/OCS, an integration suite, and a valgrind gate. **No real IMS core needed.**

### 14.1 The pieces

| Path | What it is |
|---|---|
| `tests/fs_sandbox/` | Minimal single-file FreeSWITCH config (own event socket on `127.0.0.1:8021`, test dialplan extensions 9001–9010 and 9030–9032, diameter config), a launcher (`start_fs.sh`, everything under `/tmp/dm_fs/`), and a self-signed-cert generator |
| `tests/peer/` | `test_peer.py` — a real Diameter server on `127.0.0.1:3868` built on the [`python-diameter`](https://pypi.org/project/python-diameter/) package. Answers Sh UDR with a canned profile and Ro CCR with granted quota. Modes: `normal`, `silent` (never answers → tests TIMEOUT), `error` (answers 5012), `pnr` (sends you a PNR after 6 s), `bigdata` (4 KB User-Data), `binary` (NUL/CR/LF in User-Data), `ro_once`, `inbound` (sends PUR + SNR). It also prints what it saw on the wire (Event-Timestamp NTP bytes, Host-IP-Address bytes, answer AVP codes, Experimental-Result code) so tests assert on the *bytes*, not on the module's own view |
| `tests/esl_answer.py` | Tiny ESL client that answers a held inbound request via `diameter answer` (used by the `answer_script` scenario) |
| `tests/test_num.c` | Unit test for the strict number parsers and result-class mapping (`make test`, no FreeSWITCH needed) |
| `tests/run_integration.sh` | The suite: 25 scenarios, 62 assertions |
| `tests/run_valgrind.sh` | Boots FS under valgrind, runs an Sh round-trip, fails if any leak traces to module code |

### 14.2 One-time setup

```bash
tests/peer/setup_venv.sh                 # needs python3.11+; creates tests/peer/venv
grep -q mmtel.test /etc/hosts || \
  echo "127.0.0.1 fs.mmtel.test hss.mmtel.test" | sudo tee -a /etc/hosts   # optional
```

### 14.3 Run everything

```bash
make && make install              # install is REQUIRED: the sandbox loads the installed .so
make test                         # unit tests, instant
tests/run_integration.sh          # ~10 minutes; each scenario boots a fresh FS + peer
```

Expected:

```
PASS: Sh UDR happy path
PASS: Sh User-Data payload decoded
PASS: missing mandatory AVP
PASS: fire-and-forget returns immediately
PASS: fire-and-forget answer event fired
PASS: Ro CCR grouped encode/decode
PASS: silent peer -> TIMEOUT
PASS: Diameter error answer -> OK + code
PASS: no peer -> TIMEOUT or local 3002
PASS: inbound PNR fired diameter::request
PASS: PNR auto-answered with 2001
PASS: API request +OK OK
PASS: API reload
PASS: API request after reload
== 62 passed, 0 failed
```

(The excerpt above lists the original assertions; the full run also covers repeated AVPs, hex/CR-LF
handling, result classes, `diameter answer` (including `exp:` results), `<answer>` AVPs on the
synchronous and the worker-thread path, Time/Address wire formats, `diameter_on_hangup`, `fail-fast`,
the `^^` separator, per-peer status, API error returns, and a `bad_config` scenario that boots
FreeSWITCH with deliberately broken configs and checks the module refuses to load.)

> ⚠️ **Always `make install` before running the suite.** `start_fs.sh` loads the module from
> FreeSWITCH's module directory, not from the build directory. A stale installed `.so` makes every
> scenario test the *old* code and still report green for anything it already did.

Run a single scenario while developing: `tests/run_integration.sh sh_ok` (names: `sh_ok sh_bigdata
missing_avp faf ro_ok timeout error_code peer_down pnr api api2 stale_vars rf_acct inbound
input_validation repeat binary answer_script answer_avps exp_answer hangup time_addr fail_fast
bad_config`). Unit tests: `make test`.

### 14.4 Manual poking

```bash
tests/peer/venv/bin/python tests/peer/test_peer.py normal &   # the fake HSS/OCS
tests/fs_sandbox/start_fs.sh                                   # sandboxed FS (daemonized)
sleep 8                                                        # boot + CER/CEA
fs_cli -x "diameter status"
fs_cli -x "diameter request app=Sh command=UDR avp:sip_to_uri=sip:alice@ims.test"
fs_cli -x "originate loopback/9001/default &park()"            # drive the dialplan path
grep DM_TEST /tmp/dm_fs/log/freeswitch.log
fs_cli -x "fsctl shutdown now"; kill %1
```

Watch the raw Diameter exchange with `tcpdump -i lo -w /tmp/dia.pcap port 3868` and open it in
Wireshark (it dissects Diameter natively) — the best way to *see* §6 for real.

### 14.5 The valgrind gate

```bash
tests/run_valgrind.sh      # slow (valgrind); expect: PASS: no mod_diameter leaks
```

It parses valgrind's loss records *per record* and fails only if an allocation traces to module
code — known never-freed third-party allocations (freeDiameter's global dictionary, gnutls TLS
state) are excluded by allocator symbol, so a pass means *our* memory is clean, not that the
report was empty.

### 14.6 Testing against a real HSS/OCS

Point `ConnectPeer` at the real box (or your DRA), set `dest-realm` to its realm, and start with
the API command (`diameter request ...`) before wiring the dialplan. First things to check when
a real peer misbehaves: does CER/CEA complete (peer's logs), does your CER advertise the app
(the module registers apps before connecting — §4), and does the peer's answer pass dictionary
validation (see Troubleshooting).

---

## 15. Troubleshooting

| Symptom | Likely cause → fix |
|---|---|
| Module fails to load: `AVP '<name>' not found in dictionary` | Template names an AVP no `.fdx` and no `<define>` knows. Add a `<define>` with the 3GPP code/type, or fix the spelling |
| Module fails to load: `fd_core_parseconf failed` | Bad `freeDiameter.conf` — most often missing/unreadable `TLS_Cred` files (required even for `No_TLS` peers) or a wrong `LoadExtension` path (`ls /usr/lib/freeDiameter/`) |
| Module loads, requests always `TIMEOUT` | Peer not connected or not advertising the app. Check the peer's side for the CER; verify realm match between `dest-realm` and the peer's realm |
| `diameter_result=OK` but `diameter_result_code=3002` | DIAMETER_UNABLE_TO_DELIVER — freeDiameter generated a local answer because no connected peer serves that realm+application |
| `diameter_result=OK`, code `5005`/`5xxx` and it worked before | The *peer* rejected your request — a mandatory AVP it expects is missing from your template (5005 = MISSING_AVP; the answer's `AVP-Failed-AVP_*` headers name it) |
| Request sent, peer answered (visible in tcpdump), still `TIMEOUT` | The answer failed *our* dictionary-rules validation and freeDiameter discarded it. Run FS in the foreground (`freeswitch -nf ...`) — freeDiameter prints the exact conflicting rule (classic case: an emulator omitting CC-Request-Type/Number in a CCA) |
| `unload` + `load mod_diameter` fails | Expected — freeDiameter can't re-initialize in-process; the module refuses the second load (§3.3). Restart FreeSWITCH |
| Module fails to load with `duplicate application…`, `duplicate command…`, `must be a positive integer`, `repeat needs…`, or `…unsigned 32-bit…` | Config validation (§5.1, §5.5) — the log line names the offending element |
| `diameter_avp_<Name>` is cut short | The value has an embedded NUL — read `diameter_avp_<Name>-hex` for the full bytes |
| Inbound request answered with the default although my script replied | The reply came after `answer-timeout-ms`, or used the wrong `DM-Request-Id` (`-ERR no pending request`) |
| Reload says `-ERR reload failed, kept previous config` | The new XML is invalid; the log names the problem. The old config keeps serving — fix and reload again |
| Decoded variable is empty but the AVP is in the answer | Name mismatch: the flattened name includes **every** nesting level (`..._Granted-Service-Unit_CC-Time`, not `..._CC-Time`). Check the DEBUG log lines `diameter: decoded AVP-...` for the exact names (values are logged only with `log-avp-values=true`) |

| `diameter_result=NO_PEER` | `fail-fast` is on and no peer is `STATE_OPEN`. Run `diameter status` — look at the `peer` lines; check the peer's address/port/realm in `freeDiameter.conf` and its own logs |
| `diameter_on_hangup` request never reaches the peer | The app was never executed on that call (check the dialplan took that branch), or the call ended before it ran. Results exist only as `diameter::answer` events — subscribe and look for `DM-Channel-UUID`. With `fail-fast` a missing peer shows as a log line, not a variable |
| CCR-T sent at hangup lacks the call duration | By design: `set:` values are fixed when `diameter_on_hangup` is called (§7.4/§9.3). Report usage from a Lua CCR-T on the normal path |
| `LOCAL_MISSING_AVP` with `diameter_error_detail=Event-Timestamp` (or `Host-IP-Address`) | The variable is not an epoch integer (Time) or an IPv4/IPv6 literal (Address), or it is empty. Check `${...}` expanded to a real value |
| Log: `reload added application X ... reconnect the peers` | A new application was added by `diameter reload`; already-connected peers haven't learned it (§4). Reconnect them or restart FreeSWITCH |
| Log: `bad answer-result 'exp:...'` | `exp:` needs exactly `exp:<vendor>:<code>` with two unsigned integers, e.g. `exp:10415:5001`. The request was answered `DIAMETER_UNABLE_TO_COMPLY` |
| Inbound request got `3001` although the command is in the config | It has `<avp>` children, so it's an outbound template (§5.4). Remove them (use `<answer>` for answer AVPs) |
| Module fails to load: `<answer> AVPs must be valid and source="const"` | An `<answer>` child contains a `var` source or an unknown AVP name |

Log level: the module logs decode results at DEBUG and lifecycle at NOTICE/INFO —
`fsctl loglevel debug` + `grep "diameter:"` shows everything it does.

---

## 16. Known Limitations

| # | Limitation | Impact / workaround |
|---|---|---|
| 1 | freeDiameter core initializes once per process | Loading the module again after an unload is refused; restart FreeSWITCH. `diameter reload` (config only) is unaffected |
| 2 | `Session-Id` is fresh per request unless pinned | Session-based Ro (CCR-I/U/T) needs the `diameter_session_id` variable set from the CCR-I answer's `diameter_avp_Session-Id` (§9.3). Unpinned requests each get a generated Session-Id |
| 3 | OctetStrings are cut at 64 KB and at the first NUL in the plain variable | Larger values are truncated with a WARNING. Binary values: use the `-hex` companion variable |
| 4 | Inbound answer AVPs are literals only | A script chooses the result (`answer-timeout-ms` + `diameter answer`, §11); the config adds const `<answer>` AVPs. Values computed per request aren't supported. The hold is capped at 10 s |
| 5 | `repeat="true"` stops at the first gap and caps at 64; no AVP-level index syntax beyond the `_N` suffix | Number your variables contiguously |
| 6 | `diameter status` shows config, core state and peer states, but not in-flight counts | There is no transaction registry by design |
| 7 | Unload during in-flight requests relies on the +2 s safety timeout | Don't hot-unload under load (see #1 — you shouldn't anyway) |
| 8 | `diameter_on_hangup` values are fixed when the app runs | It cannot carry values computed at hangup (e.g. `Used-Service-Unit`). It is a fire-and-forget fallback, not a replacement for the normal CCR-T. It does not run if FreeSWITCH itself crashes |
| 9 | A *new* application added by `diameter reload` isn't advertised to connected peers | Reconnect the peers or restart (§4) |
| 10 | Requests with no OPEN peer wait the full timeout unless `fail-fast=true` | freeDiameter queues the message while a peer reconnects, which is why fail-fast is opt-in |
| 11 | Time AVPs use 32-bit NTP seconds | Per RFC 6733 the value wraps in 2036; epoch values must be 0…2³²−1 |
| 12 | Experimental-Result answers carry only Vendor-Id and Experimental-Result-Code | Add anything else with an `<answer>` template |
| 13 | The API accepts fewer than 24 arguments per command | Split rarely-used `avp:` overrides across channel variables |

---

## 17. Glossary

| Term | Meaning |
|---|---|
| **AVP** | Attribute-Value Pair — the typed data unit of Diameter messages |
| **Grouped AVP** | An AVP whose value is a list of child AVPs |
| **Application** | A numbered Diameter "dialect" (Sh=16777217, Ro=4, Rf=3) advertised at connection time |
| **CER/CEA** | Capabilities-Exchange Request/Answer — the handshake when two peers connect |
| **DWR/DWA** | Device-Watchdog — Diameter's keepalive |
| **UDR/UDA** | User-Data Request/Answer — Sh profile read |
| **PUR / SNR / PNR** | Sh profile write / subscribe / push-notification |
| **CCR/CCA** | Credit-Control Request/Answer — Ro charging |
| **ACR/ACA** | Accounting Request/Answer — Rf offline charging |
| **RAR** | Re-Auth-Request — server-initiated "re-check now" |
| **Result-Code** | 2001 = success; 3xxx protocol errors; 4xxx transient (4012 = credit limit reached); 5xxx permanent (5005 = missing AVP) |
| **HSS / OCS / CDF** | Subscriber database / real-time charging / offline charging collector |
| **DRA** | Diameter Routing Agent — a Diameter "router" between you and many servers |
| **Dictionary** | freeDiameter's registry of known AVPs/commands/applications; extended by `.fdx` plugins and this module's `<define>` block |
| **MMTel** | The IMS multimedia telephony service set (supplementary services) |
| **freeDiameter** | The open-source Diameter stack this module embeds |
| **Experimental-Result** | Grouped AVP (`Vendor-Id` + `Experimental-Result-Code`) used by 3GPP interfaces instead of Result-Code for application errors, e.g. Sh 5001 *user unknown*; produced with `exp:<vendor>:<code>` |
| **CCR-I / CCR-U / CCR-T** | Credit-Control Request *Initial / Update / Terminate* — CC-Request-Type 1 / 2 / 3 |
| **ACR Start / Interim / Stop** | Accounting-Record-Type 2 / 3 / 4 of an Rf Accounting Request (1 = Event) |
| **NTP time** | The wire format of the Diameter *Time* type: seconds since 1900, 32 bit. The module converts from/to Unix epoch |
| **Address (type)** | The Diameter *Address* type: a 2-byte family (1 = IPv4, 2 = IPv6) followed by the raw address. The module converts from/to IP text |
| **Dispatch thread** | A freeDiameter thread that runs application callbacks and delivers answers to your outbound requests; the module never blocks one |
| **Fail-fast** | Setting that turns "no peer connected" into an immediate `NO_PEER` instead of a timeout |
| **Hangup request** | A request queued with `diameter_on_hangup`, sent fire-and-forget when the channel ends |

---

## Appendix A — Quick Reference

One-page lookup of everything the module exposes. Details and rationale are in the sections named.

### A.1 `<settings>` (§5.1)

| Param | Default | Notes |
|---|---|---|
| `freediameter-config` | — (required) | Path to `freeDiameter.conf` |
| `default-timeout-ms` | `5000` | Positive integer; request timeouts are capped at 60 000 |
| `sanitize-crlf` | `true` | CR/LF → space in channel variables copied from peer values |
| `fail-fast` | `false` | `true`: no OPEN peer ⇒ `NO_PEER` immediately |
| `log-avp-values` | `false` | `true`: DEBUG log shows AVP values (may be subscriber data) |

### A.2 Config elements (§5.2–5.5)

| Element | Attributes | Notes |
|---|---|---|
| `<define>` | `name` `code` `vendor-id` `base-type` `m-bit` | Dictionary always wins over a define. `base-type`: `octetstring integer32 integer64 unsigned32 unsigned64 float32 float64 grouped` |
| `<application>` | `id` `name` `vendor-id` `dest-realm` (`acct`) | `vendor-id` ⇒ Vendor-Specific-Application-Id; else Auth- (or Acct- for id 3) |
| `<command>` | `code` `name` `answer-result` `answer-timeout-ms` | `answer-result`: Result-Code name or `exp:<vendor>:<code>`; `answer-timeout-ms` 0–10 000 |
| `<avp>` | `name` `source` `value` `repeat` `mandatory` | `source`: `var` or `const`; grouped AVPs nest `<avp>` |
| `<answer>` | — (contains `<avp>`) | Inbound commands only; `const` leaves only |

### A.3 Dialplan applications (§7)

| Application | Arguments | Result |
|---|---|---|
| `diameter_request` | `app=` `command=` `[timeout=<ms>]` `[fire-and-forget=true]` | Channel variables (A.5), or only an event when fire-and-forget |
| `diameter_on_hangup` | `app=` `command=` `[timeout=<ms>]` `[set:<var>=<val> ...]` | Queues a fire-and-forget request for hangup; call once per request |

### A.4 API (§12)

| Command | Purpose |
|---|---|
| `diameter status` | Core state, applications/commands, per-peer state |
| `diameter reload` | Re-read `diameter.conf.xml`; keeps the old config on error; warns for new applications |
| `diameter request app=<A> command=<C> [uuid=<u>] [timeout=<ms>] [avp:<var>=<val> ...]` | Send a request; `+OK <result>` + decoded headers, or `-ERR <reason>` |
| `diameter answer id=<N> result=<NAME\|exp:<vendor>:<code>>` | Answer a held inbound request |
| `diameter ^<sep>…` | e.g. `diameter ^^\| request\|app=…\|avp:x=a b` — choose another argument separator |

### A.5 Channel variables

| Variable | Direction | Meaning |
|---|---|---|
| `diameter_result` | out | `OK` `TIMEOUT` `SEND_FAILED` `LOCAL_MISSING_AVP` `LOCAL_ENCODE_ERROR` `LOCAL_BAD_REQUEST` `NO_PEER` |
| `diameter_result_code` | out | Result-Code (or Experimental-Result-Code) of the answer |
| `diameter_result_class` | out | `SUCCESS` `PROTOCOL_ERROR` `TRANSIENT_FAILURE` `PERMANENT_FAILURE` `INFORMATIONAL` `UNKNOWN` `NO_ANSWER` `LOCAL_ERROR` |
| `diameter_error_detail` | out | Offending AVP name or reason for a local error |
| `diameter_avp_<Name>[_<Child>][_N]` | out | Every decoded answer AVP; `-hex` companion for binary; Time = epoch, Address = IP text |
| `diameter_session_id` | in | Pins the Session-Id of subsequent requests (§9.3) |
| `<any name used as source="var">` | in | AVP values; `name_2`, `name_3`… for `repeat="true"` |

### A.6 ESL events (§13)

| Event | Headers |
|---|---|
| `CUSTOM diameter::answer` | `DM-Result` `DM-Result-Code` `DM-Application` `DM-Command` `DM-Channel-UUID` `AVP-*` |
| `CUSTOM diameter::request` | `DM-Command-Code` `DM-Application-Id` `DM-Request-Id` (only with `answer-timeout-ms`) `AVP-*` |

### A.7 Limits (§16)

| What | Limit |
|---|---|
| Request timeout | default 5 000 ms, cap 60 000 ms |
| Inbound answer hold (`answer-timeout-ms`) | 10 000 ms |
| `repeat="true"` iterations | 64 |
| Grouped AVP nesting decoded | 16 levels |
| OctetString decoded | 64 KB |
| API arguments | fewer than 24 |
| Time value (epoch) | 0 … 4 294 967 295 |
