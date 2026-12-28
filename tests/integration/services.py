"""Private service integration with a synthetic agent speaking the protocol."""

from contextlib import contextmanager
from pathlib import Path
import re
import socket
import struct
import subprocess
import tempfile
import time
from types import SimpleNamespace


def registry():
    text = (Path(__file__).resolve().parents[2] / "protocol/include/exob_registry.h").read_text()
    return SimpleNamespace(**{
        key: int(value)
        for key, value in re.findall(r"^#define EXOB_(\w+) (?:UINT64_C\()?(\d+)", text, re.M)
    })


R = registry()
VERSION = bytes((R.MAJOR, R.MINOR))


def number(value):
    return struct.pack("!Q", value)


def packet(kind, fields):
    body = b"".join(struct.pack("!HH", k, len(v)) + v for k, v in sorted(fields.items()))
    return struct.pack("!4s2sHIIQ", b"EXOB", VERSION, kind, 0, len(body), 0) + body


def connect(path, timeout=4):
    peer = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
    peer.settimeout(timeout)
    peer.connect(str(path))
    return peer


def receive(peer):
    return parse(peer.recv(R.HEADER_SIZE + R.MAX_PAYLOAD + 1))


def parse(wire):
    magic, version, kind, flags, size, sequence = struct.unpack_from("!4s2sHIIQ", wire)
    assert (magic, version, flags, size) == (b"EXOB", VERSION, 0, len(wire) - R.HEADER_SIZE)
    fields = {}
    pos = R.HEADER_SIZE
    while pos < len(wire):
        key, length = struct.unpack_from("!HH", wire, pos)
        pos += 4
        assert key not in fields
        fields[key] = wire[pos:pos + length]
        pos += length
    assert pos == len(wire)
    return kind, sequence, fields


def select(peer, capabilities):
    peer.sendall(packet(R.MSG_HELLO_ACK, {
        R.FIELD_SELECTED_VERSION: VERSION, R.FIELD_CAPABILITIES: capabilities}))


def accepted_id(result):
    accepted = re.search(r"250 OK id=([A-Za-z0-9-]+)", result.stdout)
    assert accepted, result.stdout + "\n" + result.stderr
    return accepted[1]


def wait_for(root, condition):
    for _ in range(300):
        if condition():
            return
        time.sleep(0.01)
    raise AssertionError(sorted(p.name for p in root.iterdir()))


def provision(root):
    """Write the identity of a new producer and return the path of its counter."""
    (root / "server_id").write_text("mx-test\n")
    counter = root / "sequence"
    counter.write_text("0\n")
    counter.chmod(0o600)
    return counter


def listen(agent, path, backlog=2):
    agent.bind(str(path))
    agent.listen(backlog)
    agent.settimeout(4)


def observe(local):
    with connect(local) as client:
        client.sendall(packet(R.MSG_LOCAL_OBSERVATION, {
            R.FIELD_TIMESTAMP: number(42), R.FIELD_NATIVE_NAME: b"dns:fail"}))


@contextmanager
def worker(out, mode, path):
    with subprocess.Popen([out / "exim", "-bObserver" + mode]) as proc:
        try:
            for _ in range(250):
                assert proc.poll() is None, (mode, proc.returncode)
                if path.is_socket():
                    break
                time.sleep(0.02)
            else:
                raise AssertionError(f"{mode} did not start")
            yield
        finally:
            proc.terminate()
            try:
                proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
            path.unlink(missing_ok=True)


def check_events(exim, out, config, session):
    with tempfile.TemporaryDirectory() as tmp, socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET) as agent:
        root = Path(tmp)
        counter = provision(root)
        path = str(root / "agent.sock")
        listen(agent, path)
        cfg = out / "exim.conf"
        cfg.write_text(f"observer_tracking = true\nobserver_directory = {root}\n" + config.replace(str(out / "missing.sock"), path))
        try:
            seq = 0
            tokens = set()
            for tracking in (True, False):
                with worker(out, "Events", root / "submit.sock"):
                    assert exim(["-bObserverEvents"], expect_success=False).returncode
                    injected = "X-Observer-Tracking: fake\r\nx-observer-tracking: forged\r\n"
                    smtp = exim(["-bs", "-odq"], session.replace("Subject:", injected + "Subject:"))
                    mid = accepted_id(smtp)
                    exim(["-M", mid])
                    delivered = (out / "mail/one").read_text()
                    assert "fake" not in delivered and "forged" not in delivered
                    token = re.findall(r"^X-Observer-Tracking: ([0-9a-f]{32})$", delivered, re.M)[-1]
                    assert token not in tokens
                    tokens.add(token)
                    with agent.accept()[0] as peer:
                        peer.settimeout(4)
                        kind, initial, fields = receive(peer)
                        assert (kind, initial) == (R.MSG_HELLO, 0)
                        caps = R.CAP_EVENTS | R.CAP_NATIVE_EVENTS
                        assert fields[R.FIELD_CAPABILITIES] == number(caps | R.CAP_TRACKING | R.CAP_EVENT_DETAILS)
                        if tracking:
                            caps |= R.CAP_TRACKING | R.CAP_EVENT_DETAILS
                        select(peer, number(caps))
                        names = []
                        positions = set()
                        while b"msg:complete" not in names:
                            kind, current, fields = receive(peer)
                            seq += 1
                            assert current == seq
                            assert fields[R.FIELD_SERVER_ID] == b"mx-test"
                            assert fields[R.FIELD_EVENT_ID] == f"mx-test:{seq}".encode()
                            if kind == R.MSG_MESSAGE_ACCEPTED:
                                assert R.FIELD_NATIVE_NAME not in fields
                                assert fields.get(R.FIELD_TRACKING_ID) == (token.encode() if tracking else None)
                                name = b"msg:accepted"
                            else:
                                assert kind == R.MSG_NATIVE_EVENT
                                name = fields[R.FIELD_NATIVE_NAME]
                            if name.startswith((b"proc:", b"msg:")):
                                assert fields[R.FIELD_EXIM_ID] == mid.encode(), (name,fields)
                            if not tracking:
                                assert R.FIELD_DETAILS not in fields
                            elif name in (b"msg:delivery",b"msg:accepted"):
                                details = dict(v.split("=",1) for v in fields[R.FIELD_DETAILS].decode().split())
                                assert int(details["bytes"]) > 0
                                if name == b"msg:delivery":
                                    positions.add(details["recipient"])
                                else:
                                    assert details["recipients"] == "2"
                            names.append(name)
                        assert positions == ({"1","2"} if tracking else set()), positions
                        assert names.count(b"msg:accepted") == 1
                        assert names.index(b"msg:accepted") < names.index(b"proc:deliver")
                        assert names.count(b"msg:delivery") == 2 and b"proc:deliver" in names
                        assert int(counter.read_text()) == seq
            counter.write_text("corrupt\n")
            exim(["-bObserverEvents"], expect_success=False)
        finally:
            cfg.write_text(config)


def check_rejection(out, root, local, agent):
    """Only a permanent rejection sets a record aside, and only within the limit."""
    def exchange(sequence, reply):
        while True:
            with agent.accept()[0] as peer:
                peer.settimeout(4)
                offer = receive(peer)[2][R.FIELD_CAPABILITIES]
                try:
                    select(peer, offer)
                except BrokenPipeError:
                    continue  # The worker gave up on this attempt while it waited in the backlog.
                assert receive(peer)[1] == sequence
                peer.sendall(reply)
                if reply[6:8] == struct.pack("!H", R.MSG_ERROR):
                    assert peer.recv(1) == b""
                return

    def error(code):
        return packet(R.MSG_ERROR, {R.FIELD_ERROR_CODE: struct.pack("!H", code)})

    def rejected():
        return int((root / "events.status").read_text().split()[3])

    record, aside, following = (root / name for name in (
        "wal-00000000000000000002", "rejected-00000000000000000002", "wal-00000000000000000003"))
    with worker(out, "Events", local):
        observe(local)
        observe(local)
        wait_for(root, following.is_file)
        original = record.read_bytes()
        exchange(2, error(R.ERROR_TEMPORARY_ERROR))
        # A full-length diagnostic must not turn a permanent rejection into a retry.
        exchange(2, packet(R.MSG_ERROR, {
            R.FIELD_ERROR_CODE: struct.pack("!H", R.ERROR_INVALID_REQUEST),
            R.FIELD_ERROR_TEXT: b"x" * 1024}))
        wait_for(root, aside.is_file)
        assert aside.read_bytes() == original and not record.exists()
        exchange(3, packet(R.MSG_EVENT_ACK, {
            R.FIELD_SERVER_ID: b"mx-test", R.FIELD_ACK_SEQUENCE: number(3), 100: b"x" * 512}))
        wait_for(root, lambda: not following.exists() and rejected() == 1)
    for index in range(1023):
        (root / f"rejected-{index + 10:020}").touch()
    with worker(out, "Events", local):
        observe(local)
        record = root / "wal-00000000000000000004"
        exchange(4, error(R.ERROR_INVALID_REQUEST))
        exchange(4, error(R.ERROR_INVALID_REQUEST))
        assert record.is_file() and rejected() == 1024


def check_wal(exim, out, config):
    with tempfile.TemporaryDirectory() as tmp, socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET) as agent:
        root = Path(tmp)
        counter = provision(root)
        cfg = out / "exim.conf"
        path = str(root / "agent.sock")
        cfg.write_text(f"observer_wal = true\nobserver_directory = {root}\n" + config.replace(str(out / "missing.sock"), path))
        local = root / "submit.sock"
        record = root / "wal-00000000000000000001"
        try:
            with worker(out, "Events", local):
                observe(local)
                wait_for(root, record.is_file)
                original = record.read_bytes()
                assert int(counter.read_text()) == 1
            listen(agent, path)
            for ack in (2,1):
                with worker(out,"Events",local), agent.accept()[0] as peer:
                    peer.settimeout(4)
                    offer = receive(peer)[2][R.FIELD_CAPABILITIES]
                    assert int.from_bytes(offer,"big") & R.CAP_DURABLE_EVENTS
                    select(peer, offer)
                    assert peer.recv(1024)==original
                    peer.sendall(packet(R.MSG_EVENT_ACK,{R.FIELD_SERVER_ID:b"mx-test",R.FIELD_ACK_SEQUENCE:number(ack)}))
                    if ack==2:
                        assert peer.recv(1)==b"" and record.exists()
                    else:
                        wait_for(root, lambda: not record.exists())
            check_rejection(out, root, local, agent)
        finally:
            cfg.write_text(config)


def check_envelope_text(exim, out, config, session):
    """Keep an accepted message when an address is not UTF-8, without that address."""
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        provision(root)

        def audit(sequence):
            record = root / f"wal-{sequence:020}"
            wait_for(root, record.is_file)
            text = parse(record.read_bytes())[2][R.FIELD_AUDIT]
            return dict(line.split(b"=", 1) for line in text.splitlines())

        queued = []
        cfg = out / "exim.conf"
        cfg.write_text(f"observer_directory = {root}\nobserver_wal = true\nobserver_audit = true\n"
                       "observer_audit_envelope = true\n" + config)
        try:
            with worker(out, "Events", root / "submit.sock"):
                for sender, first in (("jos\u00e9", 1), ("jos\udce9", 3)):
                    queued.append(accepted_id(exim(["-bs", "-odq"], session.replace("sender@", sender + "@"))))
                    accepted, second = audit(first), audit(first + 1)
                    assert accepted[b"recipient"] == b"one@observer.test", accepted
                    assert second[b"recipient"] == b"two@observer.test", second
                    for values in (accepted, second):
                        if first == 1:
                            assert values[b"sender"] == (sender + "@example.test").encode(), values
                            assert b"incomplete" not in values, values
                        else:
                            assert b"sender" not in values and values[b"incomplete"] == b"1", values
        finally:
            cfg.write_text(config)
        exim(["-Mrm", *queued])


def check_reports(out, config):
    """Only acknowledge a stored report and never replay it to an older agent."""
    with tempfile.TemporaryDirectory() as tmp, socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET) as agent:
        root = Path(tmp)
        local = root / "submit.sock"
        cfg = out / "exim.conf"
        path = str(root / "agent.sock")
        provision(root)
        record = root / "wal-00000000000000000001"
        base = f"observer_directory = {root}\nobserver_wal = true\nobserver_audit = true\n"
        base += config.replace(str(out / "missing.sock"), path)
        envelope = "observer_audit_envelope = true\n"
        reports = "observer_audit_reports = true\n"
        observation = packet(R.MSG_LOCAL_OBSERVATION, {
            R.FIELD_TIMESTAMP: number(42), R.FIELD_NATIVE_NAME: b"report:arf",
            R.FIELD_EXIM_ID: b"1abcde-012345-AB", R.FIELD_AUDIT: b"kind=arf\nindex=1\nstage=abuse\n"})
        try:
            for options in (envelope, reports, envelope + reports):
                cfg.write_text(options + base)
                with worker(out, "Events", local), connect(local) as client:
                    client.sendall(observation)
                    if options != envelope + reports:
                        assert client.recv(1) == b"" and not record.exists()
                    else:
                        assert receive(client) == (R.MSG_EVENT_ACK, 0, {
                            R.FIELD_SERVER_ID: b"mx-test", R.FIELD_ACK_SEQUENCE: number(1)})
                        assert record.is_file()
            listen(agent, path, backlog=1)
            with worker(out, "Events", local), agent.accept()[0] as peer:
                peer.settimeout(4)
                caps = int.from_bytes(receive(peer)[2][R.FIELD_CAPABILITIES], "big")
                assert caps & R.CAP_AUDIT_REPORTS
                select(peer, number(caps & ~R.CAP_AUDIT_REPORTS))
                assert peer.recv(1) == b"" and record.is_file()
        finally:
            cfg.write_text(config)
