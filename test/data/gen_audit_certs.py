#!/usr/bin/env python3
"""Certificates for pdf_signature_trust.test, and a time stamp authority to sign with. Needs openssl and faketime.

  gen_audit_certs.py          write audit_root.pem, audit_signer.pem and audit_signer_key.pem to test/data, and the
                              authority to /tmp/audit_tsa
  gen_audit_certs.py serve    answer time stamp requests on http://localhost:3161, as of June 2020

The certificate of the signer was good for the year 2020 only. expired_signer.pdf was signed with it, and
timestamped.pdf also asked the authority:

  SELECT * FROM pdf_sign('test/data/hello.pdf', 'test/data/timestamped.pdf', 'test/data/audit_signer.pem',
                         'test/data/audit_signer_key.pem', timestamp_url := 'http://localhost:3161');"""

import http.server
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
TSA = Path("/tmp/audit_tsa")
CONFIG = """[tsa]
default_tsa = local
[local]
serial = /tmp/audit_tsa/serial
signer_cert = /tmp/audit_tsa/tsa.pem
certs = /tmp/audit_tsa/tsa.pem
signer_key = /tmp/audit_tsa/tsa_key.pem
signer_digest = sha256
default_policy = 1.2.3.4
digests = sha256
"""


def run(*command: str, when: str = "2019-12-01 00:00:00") -> None:
    subprocess.run(["faketime", when, *command], check=True, capture_output=True)


def certify(name: str, days: int, extensions: str, out: Path, key: Path, when: str) -> None:
    request, options = TSA / "request.pem", TSA / "options"
    run(
        "openssl",
        "req",
        "-new",
        "-newkey",
        "rsa:2048",
        "-nodes",
        "-keyout",
        str(key),
        "-out",
        str(request),
        "-subj",
        f"/O=duckdb-pdf tests/CN={name}",
    )
    options.write_text(extensions)
    run(
        "openssl",
        "x509",
        "-req",
        "-in",
        str(request),
        "-CA",
        str(HERE / "audit_root.pem"),
        "-CAkey",
        str(TSA / "root_key.pem"),
        "-CAcreateserial",
        "-CAserial",
        str(TSA / "ca.srl"),
        "-days",
        str(days),
        "-sha256",
        "-extfile",
        str(options),
        "-out",
        str(out),
        when=when,
    )


def write() -> None:
    TSA.mkdir(exist_ok=True)
    (TSA / "config").write_text(CONFIG)
    (TSA / "serial").write_text("01\n")
    run(
        "openssl",
        "req",
        "-x509",
        "-newkey",
        "rsa:2048",
        "-nodes",
        "-keyout",
        str(TSA / "root_key.pem"),
        "-out",
        str(HERE / "audit_root.pem"),
        "-days",
        "14600",
        "-sha256",
        "-subj",
        "/O=duckdb-pdf tests/CN=Test Root",
    )
    certify(
        "Expired Signer",
        366,
        "keyUsage=critical,digitalSignature\n",
        HERE / "audit_signer.pem",
        HERE / "audit_signer_key.pem",
        "2020-01-01 00:00:00",
    )
    certify(
        "Test Time Stamp Authority",
        14500,
        "extendedKeyUsage=critical,timeStamping\n",
        TSA / "tsa.pem",
        TSA / "tsa_key.pem",
        "2019-12-02 00:00:00",
    )


class Authority(http.server.BaseHTTPRequestHandler):
    def do_POST(self) -> None:
        (TSA / "query").write_bytes(self.rfile.read(int(self.headers["Content-Length"])))
        run(
            "openssl",
            "ts",
            "-reply",
            "-config",
            str(TSA / "config"),
            "-queryfile",
            str(TSA / "query"),
            "-out",
            str(TSA / "reply"),
            when="2020-06-15 12:00:00",
        )
        reply = (TSA / "reply").read_bytes()
        self.send_response(200)
        self.send_header("Content-Type", "application/timestamp-reply")
        self.send_header("Content-Length", str(len(reply)))
        self.end_headers()
        self.wfile.write(reply)


if __name__ == "__main__":
    if sys.argv[1:] == ["serve"]:
        http.server.HTTPServer(("localhost", 3161), Authority).serve_forever()
    else:
        write()
