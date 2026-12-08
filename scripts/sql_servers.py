"""Start / stop / inspect the throwaway server databases used by the std::sql ODBC & native
conformance tests and benchmarks (tests/sql_servers/docker-compose.yml: postgres:17, mysql:8.4,
SQL Server 2022, and optional --mariadb profile with mariadb:11).

    python scripts/sql_servers.py up             # generate test TLS certs if missing, start, wait healthy
    python scripts/sql_servers.py up --mariadb  # also start optional mariadb:11 container (port 53307)
    python scripts/sql_servers.py down           # stop + remove containers (images kept)
    python scripts/sql_servers.py status         # TLS cert status + container health + connection status
    python scripts/sql_servers.py certs          # generate test-only CA + server TLS certs (in tests/sql_servers/certs/)

Never needed by the default test suite: live tests skip when a backend is unavailable.
"""
import argparse
import base64
import datetime
import hashlib
import ipaddress
import json
import os
import secrets
import shutil
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tests"))
import sql_backends  # noqa: E402

COMPOSE = ["docker", "compose", "-f", sql_backends.COMPOSE_FILE]
CERT_FILES = ("ca.crt", "ca.key", "server.crt", "server.key")


def compose(*args, profiles=(), timeout=900):
    cmd = list(COMPOSE)
    for prof in profiles:
        cmd.extend(["--profile", prof])
    cmd.extend(args)
    try:
        return subprocess.run(cmd, capture_output=True, text=True, timeout=timeout, check=False)
    except (OSError, subprocess.TimeoutExpired) as exc:
        return subprocess.CompletedProcess(cmd, 1, "", str(exc))


def certs_ready():
    return all(os.path.isfile(os.path.join(sql_backends.CERTS_DIR, name)) for name in CERT_FILES)


def _write_pem(path, label, der_bytes, mode=0o644):
    b64 = base64.encodebytes(der_bytes).decode("ascii")
    pem = f"-----BEGIN {label}-----\n{b64}-----END {label}-----\n"
    with open(path, "w", encoding="ascii", newline="\n") as fh:
        fh.write(pem)
    try:
        os.chmod(path, mode)
    except OSError:
        pass


def _gen_certs_openssl(openssl, certs_dir):
    with tempfile.TemporaryDirectory(prefix="crux-sql-certs-") as td:
        ca_key = os.path.join(td, "ca.key")
        ca_crt = os.path.join(td, "ca.crt")
        srv_key = os.path.join(td, "server.key")
        srv_csr = os.path.join(td, "server.csr")
        srv_crt = os.path.join(td, "server.crt")
        ext_cfg = os.path.join(td, "server.ext")
        with open(ext_cfg, "w", encoding="ascii", newline="\n") as fh:
            fh.write(
                "basicConstraints=CA:FALSE\n"
                "keyUsage=digitalSignature,keyEncipherment\n"
                "extendedKeyUsage=serverAuth\n"
                "subjectAltName=DNS:localhost,IP:127.0.0.1,DNS:postgres,DNS:mysql,DNS:mssql\n"
            )
        steps = [
            [openssl, "genpkey", "-algorithm", "RSA", "-pkeyopt", "rsa_keygen_bits:2048", "-out", ca_key],
            [openssl, "req", "-x509", "-new", "-nodes", "-key", ca_key, "-sha256", "-days", "3650",
             "-subj", "/CN=Crux SQL Test CA", "-out", ca_crt],
            [openssl, "genpkey", "-algorithm", "RSA", "-pkeyopt", "rsa_keygen_bits:2048", "-out", srv_key],
            [openssl, "req", "-new", "-key", srv_key, "-subj", "/CN=localhost", "-out", srv_csr],
            [openssl, "x509", "-req", "-in", srv_csr, "-CA", ca_crt, "-CAkey", ca_key,
             "-CAcreateserial", "-out", srv_crt, "-days", "3650", "-sha256", "-extfile", ext_cfg],
        ]
        for cmd in steps:
            res = subprocess.run(cmd, capture_output=True, text=True, timeout=60, check=False)
            if res.returncode != 0:
                raise RuntimeError(f"{' '.join(cmd)} failed: {res.stderr.strip()}")
        for name in CERT_FILES:
            dst = os.path.join(certs_dir, name)
            shutil.copyfile(os.path.join(td, name), dst)
            try:
                os.chmod(dst, 0o644)
            except OSError:
                pass


def _gen_certs_cryptography(certs_dir):
    from cryptography import x509
    from cryptography.hazmat.primitives import hashes, serialization
    from cryptography.hazmat.primitives.asymmetric import rsa
    from cryptography.x509.oid import ExtendedKeyUsageOID, NameOID

    now = datetime.datetime.now(datetime.timezone.utc)
    delta = datetime.timedelta(days=3650)

    ca_key = rsa.generate_private_key(public_exponent=65537, key_size=2048)
    ca_name = x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, "Crux SQL Test CA")])
    ca_cert = (
        x509.CertificateBuilder()
        .subject_name(ca_name)
        .issuer_name(ca_name)
        .public_key(ca_key.public_key())
        .serial_number(x509.random_serial_number())
        .not_valid_before(now - datetime.timedelta(minutes=5))
        .not_valid_after(now + delta)
        .add_extension(x509.BasicConstraints(ca=True, path_length=None), critical=True)
        .add_extension(
            x509.KeyUsage(
                digital_signature=True, content_commitment=False, key_encipherment=False,
                data_encipherment=False, key_agreement=False, key_cert_sign=True,
                crl_sign=True, encipher_only=False, decipher_only=False,
            ),
            critical=True,
        )
        .sign(ca_key, hashes.SHA256())
    )

    srv_key = rsa.generate_private_key(public_exponent=65537, key_size=2048)
    srv_name = x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, "localhost")])
    san = x509.SubjectAlternativeName([
        x509.DNSName("localhost"),
        x509.IPAddress(ipaddress.ip_address("127.0.0.1")),
        x509.DNSName("postgres"),
        x509.DNSName("mysql"),
        x509.DNSName("mssql"),
    ])
    srv_cert = (
        x509.CertificateBuilder()
        .subject_name(srv_name)
        .issuer_name(ca_name)
        .public_key(srv_key.public_key())
        .serial_number(x509.random_serial_number())
        .not_valid_before(now - datetime.timedelta(minutes=5))
        .not_valid_after(now + delta)
        .add_extension(x509.BasicConstraints(ca=False, path_length=None), critical=True)
        .add_extension(san, critical=False)
        .add_extension(
            x509.KeyUsage(
                digital_signature=True, content_commitment=False, key_encipherment=True,
                data_encipherment=False, key_agreement=False, key_cert_sign=False,
                crl_sign=False, encipher_only=False, decipher_only=False,
            ),
            critical=True,
        )
        .add_extension(x509.ExtendedKeyUsage([ExtendedKeyUsageOID.SERVER_AUTH]), critical=False)
        .sign(ca_key, hashes.SHA256())
    )

    files = {
        "ca.key": ca_key.private_bytes(
            serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8, serialization.NoEncryption()
        ),
        "ca.crt": ca_cert.public_bytes(serialization.Encoding.PEM),
        "server.key": srv_key.private_bytes(
            serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8, serialization.NoEncryption()
        ),
        "server.crt": srv_cert.public_bytes(serialization.Encoding.PEM),
    }
    for name, data in files.items():
        dst = os.path.join(certs_dir, name)
        with open(dst, "wb") as fh:
            fh.write(data)
        try:
            os.chmod(dst, 0o644)
        except OSError:
            pass


# Minimal pure-Python ECDSA P-256 + ASN.1 DER X.509 v3 fallback (used only when neither
# `openssl` nor `cryptography` is installed).
_P256_P = 0xFFFFFFFF00000001000000000000000000000000FFFFFFFFFFFFFFFFFFFFFFFF
_P256_A = _P256_P - 3
_P256_N = 0xFFFFFFFF00000000FFFFFFFFFFFFFFFFBCE6FAADA7179E84F3B9CAC2FC632551
_P256_G = (
    0x6B17D1F2E12C4247F8BCE6E563A440F277037D812DEB33A0F4A13945D898C296,
    0x4FE342E2FE1A7F9B8EE7EB4A7C0F9E162BCE33576B315ECECBB6406837BF51F5,
)


def _ec_add(p1, p2):
    if p1 is None:
        return p2
    if p2 is None:
        return p1
    x1, y1 = p1
    x2, y2 = p2
    if x1 == x2:
        if (y1 + y2) % _P256_P == 0:
            return None
        lam = ((3 * x1 * x1 + _P256_A) * pow(2 * y1, -1, _P256_P)) % _P256_P
    else:
        lam = ((y2 - y1) * pow(x2 - x1, -1, _P256_P)) % _P256_P
    x3 = (lam * lam - x1 - x2) % _P256_P
    y3 = (lam * (x1 - x3) - y1) % _P256_P
    return (x3, y3)


def _ec_mul(k, pt):
    res = None
    cur = pt
    while k:
        if k & 1:
            res = _ec_add(res, cur)
        cur = _ec_add(cur, cur)
        k >>= 1
    return res


def _der_len(n):
    if n < 0x80:
        return bytes([n])
    b = n.to_bytes((n.bit_length() + 7) // 8, "big")
    return bytes([0x80 | len(b)]) + b


def _der_tlv(tag, val):
    return bytes([tag]) + _der_len(len(val)) + val


def _der_int(v):
    if v == 0:
        b = b"\x00"
    else:
        b = v.to_bytes((v.bit_length() + 7) // 8, "big")
        if b[0] & 0x80:
            b = b"\x00" + b
    return _der_tlv(0x02, b)


def _der_oid(nums):
    out = bytearray([40 * nums[0] + nums[1]])
    for n in nums[2:]:
        parts = [n & 0x7F]
        n >>= 7
        while n:
            parts.append(0x80 | (n & 0x7F))
            n >>= 7
        out.extend(reversed(parts))
    return _der_tlv(0x06, bytes(out))


def _der_bitstring(data):
    return _der_tlv(0x03, b"\x00" + data)


def _der_seq(*items):
    return _der_tlv(0x30, b"".join(items))


def _der_set(*items):
    return _der_tlv(0x31, b"".join(items))


def _der_name(cn):
    return _der_seq(_der_set(_der_seq(_der_oid((2, 5, 4, 3)), _der_tlv(0x0C, cn.encode("utf-8")))))


def _der_time(dt):
    return _der_tlv(0x18, dt.strftime("%Y%m%d%H%M%SZ").encode("ascii"))


def _ecdsa_sign_der(priv_d, msg):
    z = int.from_bytes(hashlib.sha256(msg).digest(), "big")
    while True:
        k = secrets.randbelow(_P256_N - 1) + 1
        r = _ec_mul(k, _P256_G)[0] % _P256_N
        if r == 0:
            continue
        s = (pow(k, -1, _P256_N) * (z + r * priv_d)) % _P256_N
        if s != 0:
            return _der_seq(_der_int(r), _der_int(s))


def _gen_certs_pure_python(certs_dir):
    oid_ec_pub = _der_oid((1, 2, 840, 10045, 2, 1))
    oid_p256 = _der_oid((1, 2, 840, 10045, 3, 1, 7))
    oid_sha256_ecdsa = _der_oid((1, 2, 840, 10045, 4, 3, 2))
    alg_sig = _der_seq(oid_sha256_ecdsa)
    alg_pub = _der_seq(oid_ec_pub, oid_p256)

    def make_key():
        d = secrets.randbelow(_P256_N - 1) + 1
        x, y = _ec_mul(d, _P256_G)
        pub_raw = b"\x04" + x.to_bytes(32, "big") + y.to_bytes(32, "big")
        ec_priv = _der_seq(
            _der_int(1),
            _der_tlv(0x04, d.to_bytes(32, "big")),
            _der_tlv(0xA1, _der_bitstring(pub_raw)),
        )
        pkcs8 = _der_seq(_der_int(0), alg_pub, _der_tlv(0x04, ec_priv))
        spki = _der_seq(alg_pub, _der_bitstring(pub_raw))
        return d, pkcs8, spki

    now = datetime.datetime.now(datetime.timezone.utc)
    validity = _der_seq(_der_time(now - datetime.timedelta(minutes=5)),
                        _der_time(now + datetime.timedelta(days=3650)))

    def sign_cert(issuer_cn, subject_cn, spki, exts, signer_d):
        serial = secrets.randbits(63) | 1
        tbs = _der_seq(
            _der_tlv(0xA0, _der_int(2)),  # v3
            _der_int(serial),
            alg_sig,
            _der_name(issuer_cn),
            validity,
            _der_name(subject_cn),
            spki,
            _der_tlv(0xA3, _der_seq(*exts)),
        )
        sig = _ecdsa_sign_der(signer_d, tbs)
        return _der_seq(tbs, alg_sig, _der_bitstring(sig))

    ca_d, ca_pkcs8, ca_spki = make_key()
    ca_exts = [
        _der_seq(_der_oid((2, 5, 29, 19)), _der_tlv(0x01, b"\xFF"), _der_tlv(0x04, _der_seq(_der_tlv(0x01, b"\xFF")))),
        _der_seq(_der_oid((2, 5, 29, 15)), _der_tlv(0x01, b"\xFF"), _der_tlv(0x04, _der_tlv(0x03, b"\x01\x06"))),
    ]
    ca_cert = sign_cert("Crux SQL Test CA", "Crux SQL Test CA", ca_spki, ca_exts, ca_d)

    srv_d, srv_pkcs8, srv_spki = make_key()
    san_seq = _der_seq(
        _der_tlv(0x82, b"localhost"),
        _der_tlv(0x87, ipaddress.ip_address("127.0.0.1").packed),
        _der_tlv(0x82, b"postgres"),
        _der_tlv(0x82, b"mysql"),
        _der_tlv(0x82, b"mssql"),
    )
    srv_exts = [
        _der_seq(_der_oid((2, 5, 29, 19)), _der_tlv(0x01, b"\xFF"), _der_tlv(0x04, _der_seq())),
        _der_seq(_der_oid((2, 5, 29, 15)), _der_tlv(0x01, b"\xFF"), _der_tlv(0x04, _der_tlv(0x03, b"\x07\x80"))),
        _der_seq(_der_oid((2, 5, 29, 37)), _der_tlv(0x04, _der_seq(_der_oid((1, 3, 6, 1, 5, 5, 7, 3, 1))))),
        _der_seq(_der_oid((2, 5, 29, 17)), _der_tlv(0x04, san_seq)),
    ]
    srv_cert = sign_cert("Crux SQL Test CA", "localhost", srv_spki, srv_exts, ca_d)

    _write_pem(os.path.join(certs_dir, "ca.key"), "PRIVATE KEY", ca_pkcs8)
    _write_pem(os.path.join(certs_dir, "ca.crt"), "CERTIFICATE", ca_cert)
    _write_pem(os.path.join(certs_dir, "server.key"), "PRIVATE KEY", srv_pkcs8)
    _write_pem(os.path.join(certs_dir, "server.crt"), "CERTIFICATE", srv_cert)


def ensure_certs(force=False):
    os.makedirs(sql_backends.CERTS_DIR, exist_ok=True)
    if certs_ready() and not force:
        return "cached"
    openssl = shutil.which("openssl")
    if openssl:
        _gen_certs_openssl(openssl, sql_backends.CERTS_DIR)
        return "openssl"
    try:
        import cryptography  # noqa: F401
        _gen_certs_cryptography(sql_backends.CERTS_DIR)
        return "cryptography"
    except ImportError:
        _gen_certs_pure_python(sql_backends.CERTS_DIR)
        return "python-ecdsa"


def health(profiles=()):
    """{service: health or state} from `docker compose ps`."""
    r = compose("ps", "--all", "--format", "json", profiles=profiles, timeout=60)
    out = {}
    if r.returncode != 0:
        return out
    text = r.stdout.strip()
    if not text:
        return out
    rows = []
    try:
        if text.startswith("["):
            rows = json.loads(text)
        else:
            rows = [json.loads(line) for line in text.splitlines() if line.strip()]
    except ValueError:
        return out
    for row in rows:
        out[row.get("Service", "?")] = row.get("Health") or row.get("State", "?")
    return out


def up(wait_s, with_mariadb=False):
    how = ensure_certs(force=False)
    print(f"tls certs: {how} ({os.path.relpath(sql_backends.CERTS_DIR, ROOT)})")
    profiles = ("mariadb",) if with_mariadb else ()
    r = compose("up", "-d", profiles=profiles)
    if r.returncode != 0:
        print(r.stdout + r.stderr, file=sys.stderr)
        return 1
    deadline = time.monotonic() + wait_s
    while True:
        h = health(profiles=profiles)
        if h and all(v == "healthy" for v in h.values()):
            print("healthy:", ", ".join(sorted(h)))
            return 0
        if time.monotonic() > deadline:
            print("timed out waiting for healthy containers:", h, file=sys.stderr)
            return 1
        time.sleep(2)


def status():
    h = health(profiles=("mariadb",))
    cert_state = "ready" if certs_ready() else "missing (generated on 'up' or 'certs')"
    print(f"tls certs:     {cert_state} ({os.path.relpath(sql_backends.CERTS_DIR, ROOT)})")
    for backend in sql_backends.BACKENDS:
        s, reason = sql_backends.conn_str(backend)
        server = sql_backends.SERVER_OF.get(backend)
        state = h.get(server, "-") if server else "-"
        if s is not None:
            detail = f"ready ({s})" if backend in sql_backends.NATIVE_BACKENDS else "ready"
        else:
            detail = f"skip: {reason}"
        print(f"{backend:14} container={state:10} {detail}")
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("action", choices=("up", "down", "status", "certs"))
    ap.add_argument("--wait", type=int, default=300, help="seconds to wait for healthy containers (up)")
    ap.add_argument("--force", action="store_true", help="regenerate TLS certificates even if present (certs)")
    ap.add_argument("--mariadb", action="store_true", help="include optional MariaDB 11 service (port 53307)")
    args = ap.parse_args()
    if args.action == "certs":
        how = ensure_certs(force=args.force)
        print(f"tls certs: {how} ({os.path.relpath(sql_backends.CERTS_DIR, ROOT)})")
        return 0
    if args.action == "up":
        return up(args.wait, with_mariadb=args.mariadb)
    if args.action == "down":
        r = compose("down", profiles=("mariadb",))
        sys.stdout.write(r.stdout + r.stderr)
        return r.returncode
    return status()


if __name__ == "__main__":
    sys.exit(main())
