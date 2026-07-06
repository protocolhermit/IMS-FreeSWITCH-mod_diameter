# Technical Specification: mod_diameter for FreeSWITCH MMTel AS

## 1. Overview
This document specifies the design, architecture, and development plan for `mod_diameter`, a custom C module for FreeSWITCH. The module integrates the `freeDiameter` library to enable FreeSWITCH to function as an IP Multimedia Subsystem (IMS) Multimedia Telephony Application Server (MMTel AS). It provides a generic, non-blocking interface to exchange Diameter messages (e.g., Sh, Ro, Rf) with IMS core elements like the Home Subscriber Server (HSS) and Online Charging System (OCS).

## 2. 3GPP Reference Specifications
The module's architecture is designed to support the following standards dynamically via dictionary configurations:
* **TS 23.228:** IP Multimedia Subsystem (IMS) Stage 2
* **TS 24.173:** IMS Multimedia Telephony Communication Service and Supplementary Services
* **TS 29.328:** IP Multimedia (IM) Subsystem Sh Interface; Signalling flows and message contents
* **TS 32.299:** Telecommunication management; Charging management; Diameter charging applications (Ro/Rf)

---

## 3. Architecture & Component Design

The module acts as an asynchronous bridge between the FreeSWITCH session state machine and the `freeDiameter` networking daemon.

### 3.1 Core Components
1. **FreeSWITCH Core API Hooks:** Registers dialplan applications (e.g., `diameter_request`) and API commands to be invoked via XML dialplans, Lua, or Event Socket (ESL).
2. **Configuration Engine:** Parses `diameter.conf.xml` to load peer routing rules and variable-to-AVP mapping schemas.
3. **freeDiameter Stack:** Handles SCTP/TCP transport, peer discovery, watchdog timers, and dictionary validation (`.fdx` files).
4. **Session Context Registry:** A thread-safe hash table (`switch_hash_t`) that stores pointers to paused FreeSWITCH sessions (`switch_core_session_t`) while waiting for asynchronous Diameter responses.

### 3.2 Threading Model
FreeSWITCH requires non-blocking execution. The module mandates an asynchronous architecture:
* **Worker Threads:** FreeSWITCH session threads construct the request, dispatch it to `freeDiameter`, and enter a suspended/parked state (`CS_HIBERNATE`).
* **Network Threads:** `freeDiameter` handles the socket I/O in its own background threads.
* **Callback Threads:** Upon receiving an Answer message, `freeDiameter` invokes a registered callback in `mod_diameter`. The callback retrieves the session from the Context Registry, injects the response data, and resumes the FreeSWITCH session thread.

---

## 4. Configuration & Data Mapping

To ensure the module remains generic and adaptable to any 3GPP application without recompilation, AVP definitions must not be hardcoded. 

### 4.1 Dictionary Mapping Strategy
The module relies heavily on `freeDiameter` dictionary extensions (e.g., `dict_3gpp2_ims.fdx`). The FreeSWITCH configuration defines how channel variables map to these dictionary entries.

### 4.2 XML Configuration Example (`diameter.conf.xml`)
```xml
<configuration name="diameter.conf" description="Diameter Integration">
  <settings>
    <param name="freediameter-config" value="/etc/freediameter/freeDiameter.conf"/>
  </settings>
  
  <applications>
    <application id="16777217" name="Sh">
      <command code="306" type="request" name="UDR">
        <avps>
          <avp name="Session-Id" type="string" source="var" value="uuid" />
          <avp name="User-Identity" type="grouped">
             <avp name="Public-Identity" type="string" source="var" value="sip_to_uri" />
          </avp>
          <avp name="Data-Reference" type="integer32" source="const" value="0" />
        </avps>
      </command>
    </application>
  </applications>
</configuration>
```

---

## 5. Execution Workflow

### 5.1 Request Phase (Outbound)
1. **Trigger:** A call arrives. Kamailio routes the SIP INVITE to FreeSWITCH (`bypass_media=true`). The dialplan executes `<action application="diameter_request" data="app=Sh command=UDR"/>`.
2. **Encoding:** `mod_diameter` dynamically reads the mapping config for `UDR`. It iterates through the required AVPs, fetching values from `switch_channel_get_variable()`.
3. **Construction:** Uses `fd_msg_new()` and `fd_msg_avp_add()` to construct the Diameter payload.
4. **Registration:** Generates a unique transaction UUID. Stores `[Transaction_UUID -> switch_core_session_t]` in the Session Context Registry.
5. **Dispatch:** Calls `fd_msg_send()`.
6. **Suspend:** The dialplan application returns an instruction to park the channel.

### 5.2 Response Phase (Inbound)
1. **Receive:** The `freeDiameter` network thread receives the UDA (User-Data-Answer).
2. **Callback:** `mod_diameter_callback(struct msg **msg, struct avp *avp, struct session *sess)` is triggered.
3. **Lookup:** Extracts the End-to-End ID or Session-Id AVP to query the Session Context Registry.
4. **Decoding:** Uses `fd_msg_browse()` to iterate over the returned AVPs. Converts AVP payloads into strings.
5. **Injection:** Calls `switch_channel_set_variable(channel, "diameter_Sh_Data", xml_string_payload)`.
6. **Resume:** Calls `switch_core_session_wake_session()` to unpark the channel and resume the dialplan execution.

---

## 6. Implementation Phases

### Phase 1: Environment & Boilerplate
* Setup the FreeSWITCH development environment.
* Compile and link `freeDiameter` libraries (`libfdcore`, `libfdproto`) into the FreeSWITCH build system (`Makefile.am`).
* Implement module load/unload functions (`switch_module_load`, `switch_module_shutdown`) to safely initialize and terminate the `freeDiameter` daemon.

### Phase 2: Configuration & Dictionary Engine
* Build the XML parser using FreeSWITCH's `switch_xml_t` API.
* Implement the translation engine that maps string-based AVP names from the XML config to `freeDiameter` dictionary objects (`fd_dict_search`).
* Implement the AVP encoding functions to convert FreeSWITCH variables to Diameter base types (OctetString, Integer32, Unsigned32).

### Phase 3: The Asynchronous Bridge (Sh PoC)
* Implement the thread-safe Context Registry (`switch_core_hash_init`, `switch_mutex_lock`).
* Create the FreeSWITCH dialplan application (`diameter_request`).
* Implement the `freeDiameter` callback handler and AVP decoder.
* **Milestone:** Successfully send an Sh UDR to an HSS emulator, receive the UDA, and print the resulting subscriber profile into the FreeSWITCH console.

### Phase 4: Grouped AVPs & Complex Structures (Ro/Rf)
* Expand the encoder/decoder to handle nested Grouped AVPs (crucial for Multiple-Services-Credit-Control in Ro).
* Implement error handling for Diameter timeouts and missing mandatory AVPs.
* Add ESL event generation so external microservices can subscribe to Diameter transaction events.

---

## 7. Technical Risks & Mitigation

| Risk | Description | Mitigation Strategy |
| :--- | :--- | :--- |
| **Memory Leaks** | Clashes between FreeSWITCH APR memory pools and `freeDiameter` `malloc` structures. | Strictly isolate memory domains. Allocate FreeSWITCH variables using `switch_core_session_alloc` and duplicate strings before passing them to `fd_msg` structures. Clean up `fd` structures manually in the callback. |
| **Thread Blocking** | A slow HSS response halts the FreeSWITCH worker thread, causing SIP retransmissions. | Strictly enforce the asynchronous parking model. Never use `fd_msg_send` in synchronous/blocking mode inside the FreeSWITCH thread pool. |
| **Module Crashes** | A segfault in `freeDiameter` brings down the entire FreeSWITCH node. | Use rigorous null-pointer checking around dictionary lookups. Run extensive load testing with Valgrind during Phase 3 to isolate memory faults early. |
