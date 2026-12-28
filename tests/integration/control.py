"""Private queue RPCs using the same synthetic agent as event tests."""

import fcntl
import json
import socket
import struct
import tempfile
import subprocess
import time
from pathlib import Path

from services import R, VERSION, accepted_id, connect, number, packet, receive, worker

WRITE = (R.CAP_CONTROL_V1 | R.CAP_QUEUE_CONTROL | R.CAP_FREEZE | R.CAP_THAW |
         R.CAP_REMOVE | R.CAP_RETRY | R.CAP_FORCE_DELIVERY)
READ = R.CAP_DIAGNOSTICS | R.CAP_QUEUE_STATS | R.CAP_CONTROL_V1 | R.CAP_QUEUE_COUNT | R.CAP_QUEUE_LIST
INSPECT = R.CAP_MESSAGE_HEADERS | R.CAP_MESSAGE_BODY | R.CAP_MESSAGE_LOG


def rpc(path, command, mid=None, *, limit=None, cursor=None, offset=None,
        caps=READ | INSPECT, error=None, request=1, token=None, queue=None, argument=None):
    attrs = {R.FIELD_REQUEST_ID: number(request)}
    if queue is not None:
        attrs[R.FIELD_QUEUE_NAME] = queue
    if argument is not None:
        attrs[R.FIELD_ARGUMENT] = argument
    if token is not None:
        attrs[R.FIELD_OPERATION_ID] = token
    if mid is not None:
        attrs[R.FIELD_EXIM_ID] = mid
    if limit is not None:
        attrs[R.FIELD_LIMIT] = number(limit)
    if cursor is not None:
        attrs[R.FIELD_CURSOR] = cursor
    if offset is not None:
        attrs[R.FIELD_OFFSET] = number(offset)
    with connect(path, timeout=5) as peer:
        peer.sendall(packet(R.MSG_HELLO, {
            R.FIELD_MIN_VERSION: VERSION, R.FIELD_MAX_VERSION: VERSION,
            R.FIELD_CAPABILITIES: number(caps)
        }))
        kind, seq, fields = receive(peer)
        assert (kind, seq, fields[R.FIELD_SELECTED_VERSION]) == (R.MSG_HELLO_ACK, 0, VERSION)
        selected = int.from_bytes(fields[R.FIELD_CAPABILITIES], "big")
        assert selected & ~caps == 0
        peer.sendall(packet(getattr(R, "MSG_" + command), attrs))
        kind, seq, fields = receive(peer)
        assert seq == 0 and fields[R.FIELD_REQUEST_ID] == number(request)
        if error is not None:
            assert kind == R.MSG_ERROR and fields[R.FIELD_ERROR_CODE] == struct.pack("!H", error), fields
        else:
            assert kind == getattr(R, "MSG_" + command + "_RESPONSE"), fields
        return fields


def enqueue(exim, session):
    return accepted_id(exim(["-bs", "-odq"], session)).encode()


def check_daemon(out, path, config):
    with socket.socket() as reserve:
        reserve.bind(("127.0.0.1", 0))
        endpoint = reserve.getsockname()
    cfg = out / "exim.conf"
    cfg.write_text(f"exim_path = {out}/exim\nlocal_interfaces = 127.0.0.1\ndaemon_smtp_ports = {endpoint[1]}\n"
                   "smtp_accept_max = 7\n" + config.replace("accept_all:\n  accept", "accept_all:\n  deny"))
    with subprocess.Popen([out / "exim", "-bdf"]) as proc:
        try:
            for _ in range(100):
                assert proc.poll() is None
                status = json.loads(rpc(path,"DIAGNOSTICS")[R.FIELD_DATA])
                if status["daemon_up"]:
                    break
                time.sleep(0.02)
            assert status["daemon_up"] and status["pid"] == proc.pid and status["started"], status
            with socket.create_connection(endpoint, timeout=3) as client:
                assert client.recv(1024).startswith(b"220")
                status = json.loads(rpc(path,"DIAGNOSTICS")[R.FIELD_DATA])
                assert status["smtp_active"] == 1 and status["smtp_limit"] == 7, status
                client.sendall(b"QUIT\r\n")
        finally:
            proc.terminate()
            try:
                proc.wait(timeout=4)
            except subprocess.TimeoutExpired:
                proc.kill()
                raise
            cfg.write_text(config)


def check_control(exim, out, config, session):
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "control.sock"
        cfg = out / "exim.conf"
        # The default spool-relative notifier exceeds sun_path in long CI checkouts.
        base = f"observer_directory = {tmp}\nnotifier_socket = {tmp}/notify\n" + config
        cfg.write_text(base)
        exim(["-bObserverControl"], expect_success=False)
        base = "observer_control = true\n" + base
        cfg.write_text(base)
        ids = sorted([enqueue(exim, session) for _ in range(2)])
        mid = ids[0]
        try:
            Path(tmp).chmod(0o755)
            exim(["-bObserverControl"], expect_success=False)
            Path(tmp).chmod(0o700)
            with worker(out, "Control", path):
                exim(["-bObserverControl"], expect_success=False)
                with connect(path, timeout=3) as peer:
                    peer.sendall(packet(R.MSG_QUEUE_COUNT, {R.FIELD_REQUEST_ID: number(1)}))
                    assert receive(peer)[2][R.FIELD_ERROR_CODE] == struct.pack("!H", R.ERROR_INVALID_REQUEST)
                assert rpc(path, "QUEUE_COUNT", caps=R.CAP_QUEUE_COUNT)[R.FIELD_QUEUE_COUNT] == number(2)
                rpc(path, "QUEUE_LIST", limit=1, caps=R.CAP_QUEUE_LIST, error=R.ERROR_UNSUPPORTED_CAPABILITY)
                rpc(path, "QUEUE_LIST", limit=129, error=R.ERROR_INVALID_REQUEST)
                rpc(path, "QUEUE_LIST", limit=1, cursor=b"..", error=R.ERROR_INVALID_MESSAGE_ID)
                status = json.loads(rpc(path,"DIAGNOSTICS")[R.FIELD_DATA])
                assert not status["daemon_up"] and status["routers"] == ["one","two"], status
                check_daemon(out, path, base)
                first = rpc(path, "QUEUE_LIST", limit=1)
                assert first[R.FIELD_CURSOR] == mid and first[R.FIELD_DATA] == mid + b"\n"
                second = rpc(path, "QUEUE_LIST", limit=2, cursor=mid)
                assert R.FIELD_CURSOR not in second and second[R.FIELD_DATA] == ids[1] + b"\n"
                rpc(path, "QUEUE_GET", b"..", error=R.ERROR_INVALID_MESSAGE_ID)
                rpc(path, "QUEUE_GET", b"aaaaaa-bbbbbb-cc", error=R.ERROR_MESSAGE_NOT_FOUND)
                rpc(path, "MESSAGE_GET_BODY", mid, limit=1, offset=0, error=R.ERROR_UNSUPPORTED_CAPABILITY)
                # A successful QUEUE_GET keeps the data lock until its child exits.
                data = next((out / "spool/input").rglob(mid.decode() + "-D"))
                with data.open("r+b") as locked:
                    fcntl.lockf(locked, fcntl.LOCK_EX | fcntl.LOCK_NB)
                    rpc(path, "QUEUE_GET", mid, error=R.ERROR_MESSAGE_BUSY)
                meta = rpc(path, "QUEUE_GET", mid)
                assert meta[R.FIELD_FROZEN] == b"\0" and meta[R.FIELD_BODY_SIZE] == number(6), meta
                rpc(path, "QUEUE_PENDING", mid, caps=READ | R.CAP_QUEUE_PENDING,
                    error=R.ERROR_UNSUPPORTED_CAPABILITY)
            cfg.write_text("observer_audit = true\nobserver_audit_queue = true\n"
                           "observer_audit_envelope = true\nobserver_wal = true\n" + base)
            with worker(out, "Control", path):
                caps = READ | R.CAP_QUEUE_PENDING
                info = rpc(path, "QUEUE_PENDING", mid, caps=caps)
                assert info[R.FIELD_DATA].splitlines()[1:] == [
                    b"sender@example.test", b"0one@observer.test", b"0two@observer.test"], info
                assert info[R.FIELD_FROZEN] == b"\0" and info[R.FIELD_BODY_SIZE] == number(6)
                rpc(path, "MESSAGE_GET_BODY", mid, limit=1, offset=0,
                    error=R.ERROR_UNSUPPORTED_CAPABILITY)
                rpc(path, "QUEUE_PENDING", mid, caps=READ, error=R.ERROR_UNSUPPORTED_CAPABILITY)
                exim(["-Mmd", mid.decode(), "one@observer.test"])
                info = rpc(path, "QUEUE_PENDING", mid, caps=caps)
                assert info[R.FIELD_DATA].splitlines()[2:] == [b"0two@observer.test"], info
            cfg.write_text("observer_inspection = true\n" + base)
            with worker(out, "Control", path):
                rpc(path, "MESSAGE_GET_BODY", mid, offset=0, limit=32769, error=R.ERROR_INVALID_REQUEST)
                assert rpc(path, "MESSAGE_GET_BODY", mid, offset=1, limit=3)[R.FIELD_DATA] == b"ell"
                assert rpc(path, "MESSAGE_GET_BODY", mid, offset=2**64 - 1, limit=1)[R.FIELD_DATA] == b""
                headers = rpc(path, "MESSAGE_GET_HEADERS", mid, offset=0, limit=32768)[R.FIELD_DATA]
                assert b"Subject:" in headers and mid + b"-H" not in headers and b"hello" not in headers
                assert rpc(path, "MESSAGE_GET_HEADERS", mid, offset=17, limit=128)[R.FIELD_DATA] == headers[17:145]
                assert rpc(path, "MESSAGE_GET_LOG", mid, offset=0, limit=256)[R.FIELD_DATA]
            for queued in ids:
                exim(["-Mrm", queued.decode()])
        finally:
            cfg.write_text(config)


def check_mutations(exim, out, config, session):
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "control.sock"
        cfg = out / "exim.conf"
        base = f"observer_directory = {tmp}\nobserver_control = true\n" + config
        mid = enqueue(exim, session)
        retry = enqueue(exim, session)
        force = enqueue(exim, session)

        def action(command, target, key, *, request=1, error=None, caps=WRITE):
            token = f"{key:032x}".encode()
            result = rpc(path, "MESSAGE_" + command, target, request=request,
                         token=token, error=error, caps=caps)
            if error is None:
                assert result[R.FIELD_OPERATION_ID] == token

        try:
            cfg.write_text(base)
            with worker(out, "Control", path):
                action("REMOVE", mid, 1, error=R.ERROR_UNSUPPORTED_CAPABILITY)
            enabled = "observer_mutations = true\n" + base
            cfg.write_text(enabled.replace("deliver_drop_privilege = true", "deliver_drop_privilege = false"))
            with worker(out, "Control", path):
                action("RETRY", mid, 2, error=R.ERROR_UNSUPPORTED_CAPABILITY)
                action("FORCE_DELIVERY", mid, 3, error=R.ERROR_UNSUPPORTED_CAPABILITY)
            cfg.write_text(enabled)
            with worker(out, "Control", path):
                action("REMOVE", mid, 4, caps=WRITE ^ R.CAP_REMOVE, error=R.ERROR_UNSUPPORTED_CAPABILITY)
                action("REMOVE", b"..", 5, error=R.ERROR_INVALID_MESSAGE_ID)
                assert not list(Path(tmp).glob("op-*"))
                data = next((out / "spool/input").rglob(mid.decode() + "-D"))
                with data.open("r+b") as locked:
                    fcntl.lockf(locked, fcntl.LOCK_EX | fcntl.LOCK_NB)
                    action("REMOVE", mid, 6, error=R.ERROR_TEMPORARY_ERROR)
                action("REMOVE", mid, 6, error=R.ERROR_TEMPORARY_ERROR)
                assert data.is_file()
                action("FREEZE", mid, 7)
                assert rpc(path, "QUEUE_GET", mid)[R.FIELD_FROZEN] == b"\1"
                action("FORCE_DELIVERY", mid, 13, error=R.ERROR_TEMPORARY_ERROR)
                assert rpc(path, "QUEUE_GET", mid)[R.FIELD_FROZEN] == b"\1"
                stats = json.loads(rpc(path, "QUEUE_STATS")[R.FIELD_DATA])
                assert (stats["messages"], stats["frozen"], stats["body_bytes"], stats["skipped"]) == (3,1,18,0), stats
                assert stats["spool_free_bytes"] and stats["spool_free_inodes"]
                action("THAW", mid, 8)
                assert rpc(path, "QUEUE_GET", mid)[R.FIELD_FROZEN] == b"\0"
            with worker(out, "Control", path):
                action("FREEZE", mid, 7, request=99)
                assert rpc(path, "QUEUE_GET", mid)[R.FIELD_FROZEN] == b"\0"
                action("REMOVE", mid, 7, error=R.ERROR_INVALID_REQUEST)
                action("FREEZE", retry, 7, error=R.ERROR_INVALID_REQUEST)
                pending = Path(tmp) / f"op-{9:032x}"
                pending.write_bytes(str(R.MSG_MESSAGE_REMOVE).encode() + b" " + mid + b"\n")
                pending.chmod(0o600)
                action("REMOVE", mid, 9, error=R.ERROR_TEMPORARY_ERROR)
                assert data.is_file()
                action("REMOVE", mid, 10)
                action("REMOVE", mid, 10, request=2)
                assert not data.exists()
                action("RETRY", retry, 11)
                action("RETRY", retry, 11, request=3)
            cfg.write_text("hold_domains = observer.test\n" + enabled)
            with worker(out, "Control", path):
                action("RETRY", force, 14)
                assert rpc(path, "QUEUE_COUNT")[R.FIELD_QUEUE_COUNT] == number(1)
                action("FORCE_DELIVERY", force, 12)
                action("FORCE_DELIVERY", force, 12, request=3)
                for target in (retry, force):
                    for recipient in ("one", "two"):
                        assert (out / "mail" / recipient).read_bytes().count(b"Message-Id: <E" + target + b"@observer.test>") == 1
                assert rpc(path, "QUEUE_COUNT")[R.FIELD_QUEUE_COUNT] == number(0)
        finally:
            cfg.write_text(config)


def check_extended(exim,out,config,session):
    cfg = out / "exim.conf"
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "control.sock"
        base = f"observer_directory = {tmp}\nobserver_control = true\nobserver_mutations = true\n" + config
        caps = READ | WRITE | R.CAP_ENVELOPE | R.CAP_NAMED_QUEUE | R.CAP_MOVE | R.CAP_ADD_RECIPIENT | R.CAP_EDIT_SENDER | R.CAP_BOUNCE
        cfg.write_text(base)
        mid = enqueue(exim,session)
        def change(name, key, arg=None, **kw):
            return rpc(path, "MESSAGE_"+name, mid, caps=caps, token=f"{key:032x}".encode(), argument=arg, **kw)
        try:
            with worker(out,"Control",path):
                change("EDIT_SENDER",1,b"one@observer.test",error=R.ERROR_UNSUPPORTED_CAPABILITY)
                rpc(path,"MESSAGE_ENVELOPE",mid,caps=caps,error=R.ERROR_UNSUPPORTED_CAPABILITY)
            cfg.write_text(f"exim_path = {out}/exim\nobserver_envelope_changes = true\nobserver_queues = slow\nobserver_inspection = true\n"+base)
            with worker(out,"Control",path):
                change("EDIT_SENDER",1,b"one@observer.test")
                change("EDIT_SENDER",1,b"two@observer.test",error=R.ERROR_INVALID_REQUEST)
                change("ADD_RECIPIENT",2,b"new@observer.test")
                info=rpc(path,"MESSAGE_ENVELOPE",mid,caps=caps)[R.FIELD_DATA].splitlines()
                assert int(info[0])>0 and info[1]==b"one@observer.test" and b"0new@observer.test" in info, info
                change("MOVE",3,b"..",error=R.ERROR_PERMISSION_DENIED)
                change("MOVE",3,b"slow")
                rpc(path,"QUEUE_COUNT",queue=b"slow",caps=READ,error=R.ERROR_UNSUPPORTED_CAPABILITY)
                rpc(path,"QUEUE_COUNT",queue=b"db",caps=caps,error=R.ERROR_PERMISSION_DENIED)
                assert rpc(path,"QUEUE_COUNT",queue=b"slow",caps=caps)[R.FIELD_QUEUE_COUNT]==number(1)
                assert rpc(path,"QUEUE_COUNT")[R.FIELD_QUEUE_COUNT]==number(0)
                change("MOVE",4,b"default",queue=b"slow")
                change("REMOVE",5)
                mid = enqueue(exim, session.replace("sender@example.test", "one@observer.test"))
                change("BOUNCE",6)
                assert not list((out/"spool/input").rglob(mid.decode()+"-H"))
                assert "<= <> R="+mid.decode() in (out/"log/mainlog").read_text(errors="replace")
                # The envelope is UTF-8 text, so an address that is not cannot be part of it.
                mid = enqueue(exim, session.replace("sender@", "jos\udce9@"))
                rpc(path,"MESSAGE_ENVELOPE",mid,caps=caps,error=R.ERROR_INVALID_REQUEST)
                change("REMOVE",7)
        finally:
            cfg.write_text(config)
