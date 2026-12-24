"""Exercise both Exim TLS backends with a private loopback SMTP client."""

import hashlib
import os
import socket
import ssl
import subprocess
import sys
import tempfile

from services import receive, R
from minimal import SESSION, ROOT, integration_config, prepare_spool


def reply(peer, code):
    line = b""
    while True:
        byte = peer.recv(1)
        assert byte, line
        line += byte
        if byte == b"\n":
            assert line.startswith(code), line
            if line[3:4] != b"-":
                return
            line = b""


def main():
    if not __debug__ or not os.getuid():
        raise SystemExit("Require assertions and unprivileged user")
    name = sys.argv[1]
    if name not in {f"4.100.{v}-gcc-{tls}" for v in (2, 3) for tls in ("openssl", "gnutls")}:
        raise SystemExit("Invalid test build")
    out = ROOT / "build" / name
    prepare_spool(out)
    with tempfile.TemporaryDirectory() as tmp, tempfile.TemporaryFile() as log, \
            socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET) as capture:
        capture.bind(tmp + "/submit.sock")
        capture.listen(32)
        capture.settimeout(1)
        cert, key = tmp + "/cert.pem", tmp + "/key.pem"
        subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
                        "-subj", "/CN=observer.test", "-addext", "subjectAltName=DNS:observer.test",
                        "-days", "1", "-keyout", key, "-out", cert], check=True,
                       stderr=subprocess.DEVNULL)
        (out / "exim.conf").write_text(f"""observer_directory = {tmp}
observer_wal = true
observer_audit = true
observer_audit_envelope = true
tls_advertise_hosts = *
tls_certificate = {cert}
tls_privatekey = {key}
tls_verify_certificates = {cert}
tls_verify_hosts = *
""" + integration_config(out))
        for message_id in ("correlate@example.test", "@missing-local.test", "correlate@"):
            session = SESSION.replace("Subject:", f"Message-ID: <{message_id}>\r\nSubject:")
            subprocess.run([out / "exim", "-bs", "-odq"], input=session.encode(),
                           stdout=subprocess.PIPE, stderr=log, check=True)
            while True:
                with capture.accept()[0] as event:
                    _, _, fields = receive(event)
                    if fields[R.FIELD_NATIVE_NAME] == b"msg:accepted":
                        break
            if message_id == "correlate@example.test":
                expected = hashlib.sha256(message_id.encode()).hexdigest().encode()
                assert b"mid_sha256=" + expected in fields[R.FIELD_DETAILS], fields
            else:
                assert b"mid_sha256=" not in fields[R.FIELD_DETAILS], message_id
            assert message_id.encode() not in b"".join(fields.values())
            assert b"correlate@" not in b"".join(fields.values())
        ctx = ssl.create_default_context(cafile=cert)
        ctx.load_cert_chain(cert, key)
        with socket.socket() as listener:
            listener.bind(("127.0.0.1", 0))
            listener.listen()
            client = socket.create_connection(listener.getsockname(), timeout=6)
            server, _ = listener.accept()
        with client, server, subprocess.Popen([out / "exim", "-d+load", "-bs"],
                                              stdin=server, stdout=server, stderr=log) as proc:
            server.close()
            try:
                reply(client, b"220")
                client.sendall(b"EHLO client.test\r\n")
                reply(client, b"250")
                client.sendall(b"STARTTLS\r\n")
                reply(client, b"220")
                with ctx.wrap_socket(client, server_hostname="observer.test") as tls:
                    tls.sendall(b"QUIT\r\n")
                    reply(tls, b"221")
                assert proc.wait(timeout=5) == 0
                while True:
                    with capture.accept()[0] as event:
                        kind, _, fields = receive(event)
                        assert kind == R.MSG_LOCAL_OBSERVATION
                        if fields[R.FIELD_NATIVE_NAME] == b"tls:cert":
                            break
            except Exception:
                proc.kill()
                log.seek(0)
                print(log.read()[-2200:].decode(errors="replace"))
                raise
        print(name, "mutual TLS callback passed")


if __name__ == "__main__":
    main()
