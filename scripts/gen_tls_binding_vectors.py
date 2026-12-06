"""Generate tests/vectors/tls_server_end_point.json: RFC 5929 tls-server-end-point vectors.

Usage:
  python -I scripts/gen_tls_binding_vectors.py [--openssl PATH]

Makes self-signed test certificates with the `openssl` CLI (one per signature algorithm), then
records each certificate + PKCS#8 key as PEM and the expected channel binding computed
independently with hashlib over the certificate DER (RFC 5929 section 4.1: the hash of the
certificate's signature algorithm, MD5 / SHA-1 upgraded to SHA-256; Ed25519 has none).
Test-only keys: never use them for anything else.
"""
import base64
import hashlib
import json
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
OUT = REPO / "tests" / "vectors" / "tls_server_end_point.json"

# name -> (key generation args, signing digest flag or None, binding hash or None)
CASES = [
    ("ecdsa_p256_sha256", ["-algorithm", "EC", "-pkeyopt", "ec_paramgen_curve:P-256"], "-sha256", "sha256"),
    ("rsa2048_sha384", ["-algorithm", "RSA", "-pkeyopt", "rsa_keygen_bits:2048"], "-sha384", "sha384"),
    ("rsa2048_sha1", ["-algorithm", "RSA", "-pkeyopt", "rsa_keygen_bits:2048"], "-sha1", "sha256"),
    ("ecdsa_p384_sha512", ["-algorithm", "EC", "-pkeyopt", "ec_paramgen_curve:P-384"], "-sha512", "sha512"),
    ("ed25519", ["-algorithm", "ED25519"], None, None),
]


def run(cmd):
    res = subprocess.run(cmd, capture_output=True, text=True)
    if res.returncode != 0:
        raise SystemExit(f"gen_tls_binding_vectors: {' '.join(cmd)} failed:\n{res.stderr}")


def pem_to_der(pem_text):
    body = "".join(line for line in pem_text.splitlines() if line and not line.startswith("-----"))
    return base64.b64decode(body)


def main(argv):
    openssl = shutil.which("openssl")
    if "--openssl" in argv:
        openssl = argv[argv.index("--openssl") + 1]
    if not openssl:
        raise SystemExit("gen_tls_binding_vectors: openssl CLI not found; pass --openssl PATH")
    cases = []
    with tempfile.TemporaryDirectory(prefix="tls-binding-") as td:
        tdp = Path(td)
        for name, keygen, digest, binding in CASES:
            key = tdp / f"{name}.key"
            cert = tdp / f"{name}.crt"
            run([openssl, "genpkey", *keygen, "-out", str(key)])
            cmd = [openssl, "req", "-x509", "-new", "-key", str(key), "-out", str(cert), "-days", "36500",
                   "-subj", "/CN=localhost", "-addext", "subjectAltName=DNS:localhost"]
            if digest:
                cmd.append(digest)
            run(cmd)
            cert_pem = cert.read_text(encoding="ascii")
            key_pem = key.read_text(encoding="ascii")
            der = pem_to_der(cert_pem)
            expected = hashlib.new(binding, der).hexdigest() if binding else None
            cases.append({
                "name": name,
                "cert_pem": cert_pem,
                "key_pem": key_pem,
                "binding_hash": binding,
                "expected_hex": expected,
            })
    OUT.write_text(json.dumps({"cases": cases}, indent=2) + "\n", encoding="utf-8", newline="\n")
    print(f"gen_tls_binding_vectors: wrote {OUT.relative_to(REPO)} ({len(cases)} cases)")


if __name__ == "__main__":
    main(sys.argv[1:])
