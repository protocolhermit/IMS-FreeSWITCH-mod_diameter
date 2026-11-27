"""Scripted HSS/OCS test peer for mod_diameter integration tests.

Usage: test_peer.py [normal|silent|error|pnr|bigdata|binary|ro_once|inbound]
"""
import datetime
import logging
import os
import signal
import sys
import threading
import time

from diameter.message.constants import (
    APP_3GPP_SH, APP_DIAMETER_BASE_ACCOUNTING, APP_DIAMETER_CREDIT_CONTROL_APPLICATION,
    E_RESULT_CODE_DIAMETER_SUCCESS, VENDOR_TGPP)
from diameter.message.avp.grouped import (
    GrantedServiceUnit, MultipleServicesCreditControl, UserIdentity)
from diameter.message.commands.push_notification import PushNotificationRequest
from diameter.message.commands.profile_update import ProfileUpdateRequest
from diameter.message.commands.subscribe_notifications import SubscribeNotificationsRequest
from diameter.message.avp import Avp
from diameter.node import Node
from diameter.node.application import SimpleThreadingApplication

logging.basicConfig(level=logging.INFO)
MODE = sys.argv[1] if len(sys.argv) > 1 else "normal"

SH_USER_DATA = (b"<Sh-Data><RepositoryData><ServiceIndication>mmtel"
                b"</ServiceIndication></RepositoryData></Sh-Data>")

# NUL + control bytes: not text, must also come back as -hex; CR/LF must be sanitized in the channel var
SH_USER_DATA_BINARY = b"line1\r\nline2\x00\x01end"

SH_USER_DATA_BIG = (b"<Sh-Data><RepositoryData><ServiceIndication>mmtel"
                    b"</ServiceIndication><Filler>" + b"A" * 4000 +
                    b"</Filler><End>MARKER_END_4K</End></RepositoryData></Sh-Data>")


def handle_sh(app, message):
    print("Sh request received", flush=True)
    print(f"Sh UDR data-refs {sum(1 for a in message.avps if a.code == 703)}", flush=True)
    if MODE == "silent":
        return None                          # let the client time out
    if MODE == "error":
        return app.generate_answer(message, result_code=5012)
    if MODE == "bigdata":
        answer = app.generate_answer(message, result_code=E_RESULT_CODE_DIAMETER_SUCCESS)
        answer.user_data = SH_USER_DATA_BIG
        return answer
    answer = app.generate_answer(message, result_code=E_RESULT_CODE_DIAMETER_SUCCESS)
    answer.user_data = SH_USER_DATA_BINARY if MODE == "binary" else SH_USER_DATA
    return answer


RO_COUNT = 0


def handle_rf(app, message):
    # report the wire-level application-id AVPs (258 Auth-Application-Id, 259 Acct-Application-Id)
    codes = sorted({a.code for a in message.avps if a.code in (258, 259)})
    print(f"Rf ACR app-id avps {codes}", flush=True)
    try:
        answer = app.generate_answer(message, result_code=E_RESULT_CODE_DIAMETER_SUCCESS)
        answer.accounting_record_type = message.accounting_record_type
        answer.accounting_record_number = message.accounting_record_number
        return answer
    except Exception as exc:
        print(f"Rf answer failed: {exc!r}", flush=True)
        raise


def _payload(avp):
    raw = avp.as_bytes()
    return raw[8:int.from_bytes(raw[1:4], "big")]      # no Vendor-Id: 8-byte header


def report_time_address(message):
    """Wire-level check: Event-Timestamp is 4-byte NTP seconds, Host-IP-Address is family + addr."""
    for a in message.avps:
        if a.code == 55:
            p = _payload(a)
            print(f"Ro Event-Timestamp len={len(p)} epoch={int.from_bytes(p, 'big') - 2208988800}", flush=True)
        elif a.code == 257:
            print(f"Ro Host-IP-Address {_payload(a).hex()}", flush=True)


def handle_ro(app, message):
    global RO_COUNT
    RO_COUNT += 1
    print("Ro request received", flush=True)
    report_time_address(message)
    print(f"Ro Subscription-Id count {sum(1 for a in message.avps if a.code == 443)}", flush=True)
    if MODE == "ro_once" and RO_COUNT > 1:
        return None                          # first CCR answered, later ones time out
    answer = app.generate_answer(message, result_code=E_RESULT_CODE_DIAMETER_SUCCESS)
    answer.cc_request_type = message.cc_request_type
    answer.cc_request_number = message.cc_request_number
    answer.multiple_services_credit_control = [
        MultipleServicesCreditControl(
            granted_service_unit=GrantedServiceUnit(cc_time=60),
            result_code=E_RESULT_CODE_DIAMETER_SUCCESS),
        MultipleServicesCreditControl(
            granted_service_unit=GrantedServiceUnit(cc_time=30),
            result_code=E_RESULT_CODE_DIAMETER_SUCCESS),
    ]
    answer.append_avp(Avp.new(55, value=datetime.datetime.fromtimestamp(1767225600)))
    answer.append_avp(Avp.new(257, value="198.51.100.9"))
    return answer


node = Node("hss.mmtel.test", "mmtel.test", ip_addresses=["127.0.0.1"],
            tcp_port=3868, vendor_ids=[VENDOR_TGPP])
fs_peer = node.add_peer("aaa://fs.mmtel.test", "mmtel.test")
sh_app = SimpleThreadingApplication(APP_3GPP_SH, is_auth_application=True,
                                    request_handler=handle_sh)
ro_app = SimpleThreadingApplication(APP_DIAMETER_CREDIT_CONTROL_APPLICATION,
                                    is_auth_application=True,
                                    request_handler=handle_ro)
rf_app = SimpleThreadingApplication(APP_DIAMETER_BASE_ACCOUNTING, is_acct_application=True,
                                    request_handler=handle_rf)
node.add_application(rf_app, [fs_peer])
node.add_application(sh_app, [fs_peer])
node.add_application(ro_app, [fs_peer])
node.start()
print(f"test peer up, mode={MODE}", flush=True)


def send_pnr():
    time.sleep(float(os.environ.get("PNR_DELAY", 6)))                           # wait for FS to connect
    req = PushNotificationRequest()
    req.session_id = f"hss.mmtel.test;{int(time.time())};0"
    req.origin_host = b"hss.mmtel.test"
    req.origin_realm = b"mmtel.test"
    req.destination_host = b"fs.mmtel.test"
    req.destination_realm = b"mmtel.test"
    req.user_identity = UserIdentity(public_identity="sip:alice@ims.test")
    req.user_data = SH_USER_DATA
    try:
        ans = sh_app.send_request(req, timeout=10)
        print(f"PNA result {ans.result_code}", flush=True)
        print(f"PNA answer avp codes {sorted(a.code for a in ans.avps)}", flush=True)
    except Exception as exc:
        print(f"PNR failed: {exc}", flush=True)


def send_inbound():
    time.sleep(6)
    for name, cls in (("PUR", ProfileUpdateRequest), ("SNR", SubscribeNotificationsRequest)):
        req = cls()
        req.session_id = f"hss.mmtel.test;{int(time.time())};{name}"
        req.origin_host = b"hss.mmtel.test"
        req.origin_realm = b"mmtel.test"
        req.destination_host = b"fs.mmtel.test"
        req.destination_realm = b"mmtel.test"
        req.user_identity = UserIdentity(public_identity="sip:alice@ims.test")
        try:
            ans = sh_app.send_request(req, timeout=10)
            print(f"{name} answer result {ans.result_code}", flush=True)
            print(f"{name} answer avp codes {sorted(a.code for a in ans.avps)}", flush=True)
            for av in ans.avps:
                if av.code == 297:               # Experimental-Result: last child is Experimental-Result-Code
                    print(f"{name} experimental-result code {int.from_bytes(av.as_bytes()[-4:], 'big')}", flush=True)
        except Exception as exc:
            print(f"{name} failed: {exc}", flush=True)


if MODE == "inbound":
    threading.Thread(target=send_inbound, daemon=True).start()

if MODE == "pnr":
    threading.Thread(target=send_pnr, daemon=True).start()

signal.signal(signal.SIGTERM, lambda *a: sys.exit(0))
signal.pause()
