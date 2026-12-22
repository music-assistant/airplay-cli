"""Check that a connect the receiver refuses reports the RTSP status it answered."""

import os
import re
import socket
import subprocess
import sys
import tempfile
import threading
import unittest


BINARY = sys.argv.pop(1)
ERROR_LINE = re.compile(r"^\[STATUS\] error code=(\S+) http=(\d+) ", re.MULTILINE)
SANITIZER_REPORT = re.compile(r"Sanitizer|runtime error:")


class RefusingReceiver:
    """An RTSP receiver on localhost that answers every request with one status."""

    def __init__(self, status):
        self.status = status
        self.sock = socket.create_server(("127.0.0.1", 0))
        self.port = self.sock.getsockname()[1]
        threading.Thread(target=self._accept, daemon=True).start()

    def close(self):
        self.sock.close()

    def _accept(self):
        while True:
            try:
                conn, _ = self.sock.accept()
            except OSError:
                return
            threading.Thread(target=self._serve, args=(conn,), daemon=True).start()

    def _serve(self, conn):
        with conn:
            buf = b""
            while True:
                data = conn.recv(65536)
                if not data:
                    return
                buf += data
                while b"\r\n\r\n" in buf:
                    head, buf = buf.split(b"\r\n\r\n", 1)
                    headers = dict(
                        (k.strip().lower(), v.strip())
                        for k, _, v in (line.partition(b":") for line in head.split(b"\r\n")[1:])
                    )
                    length = int(headers.get(b"content-length", b"0"))
                    while len(buf) < length:
                        buf += conn.recv(65536)
                    buf = buf[length:]
                    conn.sendall(
                        b"RTSP/1.0 %d Refused\r\nCSeq: %s\r\n\r\n"
                        % (self.status, headers.get(b"cseq", b"0"))
                    )


class ConnectStatusTest(unittest.TestCase):
    def connect(self, protocol, status, *args):
        receiver = RefusingReceiver(status)
        try:
            with tempfile.TemporaryDirectory() as tmp:
                result = subprocess.run(
                    [BINARY, "--protocol", protocol, "--port", str(receiver.port),
                     "--cmdpipe", os.path.join(tmp, "pipe"), *args, "127.0.0.1"],
                    stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=30,
                )
        finally:
            receiver.close()
        output = result.stdout + result.stderr
        self.assertNotRegex(output, SANITIZER_REPORT)
        self.assertEqual(result.returncode, 1, output)
        match = ERROR_LINE.search(output)
        self.assertIsNotNone(match, output)
        return match.group(1), int(match.group(2))

    def test_refused_connect_reports_its_status(self):
        cases = (
            (403, (), "auth_required"),
            (401, (), "auth_required"),
            (401, ("--password", "secret"), "auth_failed"),
            (500, (), "connect_failed"),
        )
        for protocol in ("raop", "airplay2-compat"):
            for status, args, code in cases:
                with self.subTest(protocol=protocol, status=status, args=args):
                    self.assertEqual(self.connect(protocol, status, *args), (code, status))


if __name__ == "__main__":
    unittest.main()
