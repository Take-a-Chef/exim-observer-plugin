"""Private queue RPCs using the same synthetic agent as event tests."""

import fcntl
import re
import socket
import struct
import tempfile
from pathlib import Path

from services import R, VERSION, number, packet, receive, worker

READ = R.CAP_CONTROL_V1 | R.CAP_QUEUE_COUNT | R.CAP_QUEUE_LIST
INSPECT = R.CAP_MESSAGE_HEADERS | R.CAP_MESSAGE_BODY | R.CAP_MESSAGE_LOG


def rpc(path, command, mid=None, *, limit=None, cursor=None, offset=None,
        caps=READ | INSPECT, error=None, request=1):
    attrs = {R.FIELD_REQUEST_ID: number(request)}
    if mid is not None:
        attrs[R.FIELD_EXIM_ID] = mid
    if limit is not None:
        attrs[R.FIELD_LIMIT] = number(limit)
    if cursor is not None:
        attrs[R.FIELD_CURSOR] = cursor
    if offset is not None:
        attrs[R.FIELD_OFFSET] = number(offset)
    with socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET) as peer:
        peer.settimeout(5)
        peer.connect(str(path))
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
    result = exim(["-bs", "-odq"], session)
    return re.search(r"250 OK id=([A-Za-z0-9-]+)", result.stdout)[1].encode()


def check_control(exim, out, config, session):
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "control.sock"
        cfg = out / "exim.conf"
        base = f"observer_directory = {tmp}\n" + config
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
                with socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET) as peer:
                    peer.settimeout(3)
                    peer.connect(str(path))
                    peer.sendall(packet(R.MSG_QUEUE_COUNT, {R.FIELD_REQUEST_ID: number(1)}))
                    assert receive(peer)[2][R.FIELD_ERROR_CODE] == struct.pack("!H", R.ERROR_INVALID_REQUEST)
                assert rpc(path, "QUEUE_COUNT", caps=R.CAP_QUEUE_COUNT)[R.FIELD_QUEUE_COUNT] == number(2)
                rpc(path, "QUEUE_LIST", limit=1, caps=R.CAP_QUEUE_LIST, error=R.ERROR_UNSUPPORTED_CAPABILITY)
                rpc(path, "QUEUE_LIST", limit=129, error=R.ERROR_INVALID_REQUEST)
                rpc(path, "QUEUE_LIST", limit=1, cursor=b"..", error=R.ERROR_INVALID_MESSAGE_ID)
                first = rpc(path, "QUEUE_LIST", limit=1)
                assert first[R.FIELD_CURSOR] == mid and first[R.FIELD_DATA] == mid + b"\n"
                second = rpc(path, "QUEUE_LIST", limit=2, cursor=mid)
                assert R.FIELD_CURSOR not in second and second[R.FIELD_DATA] == ids[1] + b"\n"
                rpc(path, "QUEUE_GET", b"..", error=R.ERROR_INVALID_MESSAGE_ID)
                rpc(path, "QUEUE_GET", b"aaaaaa-bbbbbb-cc", error=R.ERROR_MESSAGE_NOT_FOUND)
                rpc(path, "MESSAGE_GET_BODY", mid, limit=1, offset=0, error=R.ERROR_UNSUPPORTED_CAPABILITY)
                meta = rpc(path, "QUEUE_GET", mid)
                assert meta[R.FIELD_FROZEN] == b"\0" and meta[R.FIELD_BODY_SIZE] == number(6), meta
                data = next((out / "spool/input").rglob(mid.decode() + "-D"))
                with data.open("r+b") as locked:
                    fcntl.lockf(locked, fcntl.LOCK_EX | fcntl.LOCK_NB)
                    rpc(path, "QUEUE_GET", mid, error=R.ERROR_MESSAGE_BUSY)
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
