# std::crypto::x509 Design (G3.1)

Scope: `stdlib/std/crypto/x509.cx` facade and leaves `stdlib/std/crypto/x509/{error,sys,system_roots,cert,verify,csr,generate}.cx`, plus missing `X509` / `X509_STORE` / `X509_REQ` / `ASN1_TIME` / `GENERAL_NAME` bindings in `third_party/vendor/aws-lc/bind.toml` (`stdlib/std/sys/vendor/awslc.cx`).
Follows Clynx stdlib idioms (`fails`/`try`, RAII `drop fn` guards, `ref struct` borrows, `<ref T: Text>` parameters, `eq`/`describe` errors, reuse of `std::encoding::pem`, `std::net::addr::IpAddr`, `std::time::{Duration, SystemTime}`, and strict pay-for-what-you-use linkage).

---

## 1. Module Structure & Pay-For-What-You-Use

```
stdlib/std/crypto/x509.cx               # facade: re-exports all public X.509 types, constants, and functions (Layer: os)
stdlib/std/crypto/x509/error.cx         # X509Error, KeyAlgorithm, trust-boundary size/depth constants (Layer: core)
stdlib/std/crypto/x509/sys.cx           # internal RAII guards (BioGuard, PkeyGuard, StoreCtxGuard, StackGuard, BnGuard), SAN/CN/key helpers (Layer: os)
stdlib/std/crypto/x509/system_roots.cx  # OS root store loader: Windows ROOT via crypt32, POSIX CA paths via aws-lc (Layer: os)
stdlib/std/crypto/x509/cert.cx          # Certificate RAII X509* wrapper: parse, serialize, metadata inspection (Layer: os)
stdlib/std/crypto/x509/verify.cx        # TrustStore, VerifyOptions, verify_chain (Layer: os)
stdlib/std/crypto/x509/csr.cx           # Csr (CertificateRequest) RAII X509_REQ* wrapper: generate, parse, serialize, verify, inspect (Layer: os)
stdlib/std/crypto/x509/generate.cx      # SelfSignedParams, GeneratedCert, IssueParams, generate_self_signed, generate_dev_cert, sign_csr (Layer: os)
```

### Linkage Isolation
- `stdlib/std/crypto.cx` is unchanged and does **not** import `std::crypto::x509`. Callers import `std::crypto::x509` directly.
- Programs that do not import `std::crypto::x509` (or other `aws-lc`-backed crypto leaves / `std::net::tls`) link **zero** `aws-lc` archives and **zero** `crypt32` symbols.
- `std::crypto::x509::system_roots` is the only leaf that declares the Windows `crypt32` system-library link (`CertOpenSystemStoreW`, `CertEnumCertificatesInStore`, `CertCloseStore`), mapped in `src/modules.cpp`. It does **not** depend on `std::net::tls` or `aws-lc-ssl`.
- `std::crypto::x509` reuses `std::encoding::pem` for all RFC 7468 PEM parsing and encoding (`"CERTIFICATE"`, `"CERTIFICATE REQUEST"`, `"NEW CERTIFICATE REQUEST"`), avoiding duplicated Base64/PEM scanners.

---

## 2. Error Model, Algorithms & Trust-Boundary Limits

### 2.1 `X509Error` & `KeyAlgorithm`

```crux
pub enum X509Error impl ops::Eq, fmt::Describe {
    invalid_der,
    invalid_pem,
    invalid_key,
    invalid_config,
    verification_failed,
    expired,
    not_yet_valid,
    hostname_mismatch,
    untrusted_root,
    bad_signature,
    unsupported,
    limit_exceeded,
    out_of_memory,
    io,
}

pub enum KeyAlgorithm impl ops::Eq, fmt::Describe {
    ecdsa_p256,
    ed25519,
}
```

### 2.2 DoS & Input Bounds

| Constant | Default | Purpose |
| --- | --- | --- |
| `DEFAULT_MAX_DER_BYTES` | `1048576` (1 MiB) | Rejects empty (`0`) or oversized DER certificates / CSRs before FFI parsing |
| `DEFAULT_MAX_PEM_BYTES` | `4194304` (4 MiB) | Matches `pem::DEFAULT_MAX_INPUT_BYTES` for single PEMs and trust bundles |
| `DEFAULT_MAX_BUNDLE_CERTS` | `1024` | Caps certificates parsed from a single PEM bundle |
| `DEFAULT_MAX_CHAIN_DEPTH` | `16` | Default maximum chain verification depth (`VerifyOptions.max_depth`) |
| `MAX_CHAIN_DEPTH_LIMIT` | `64` | Hard cap on `VerifyOptions.max_depth` and `intermediates.len()` |

Additional input-validation invariants:
- `Certificate.from_der` and `Csr.from_der` reject trailing garbage bytes after the ASN.1 `SEQUENCE` (`cur != start.add(der.len())` -> `X509Error.invalid_der`).
- Common Name (`ub-common-name` / DNS-sized CN) must be non-empty, `<= 253` bytes, and free of NUL bytes (`invalid_config`).
- DNS SAN entries must be `1..=253` bytes of `[A-Za-z0-9._-*]`, with `*` allowed only as a standalone leftmost label (`*.example.com`, never `*.*.example.com` or `a*b.example.com`). This blocks OpenSSL `X509V3_EXT_conf_nid` extension-string injection (commas, colons, `=`, whitespace, or NUL bytes).
- `PEM_read_bio_PrivateKey` passes a rejecting password callback (`return -1`) so encrypted private keys fail immediately without ever blocking on stdin.

---

## 3. `Certificate` (RAII `X509*` Wrapper)

```crux
pub struct Certificate impl unsafe Transfer, unsafe Share {
    raw: sys::X509*?;
}

drop fn Certificate(self: &mut Certificate)          // frees via X509_free
pub fn Certificate.clone(self: &Self): Certificate    // increments atomic refcount via X509_up_ref

pub fn Certificate.from_der(der: Slice<u8>): Certificate fails X509Error
pub fn Certificate.from_pem<ref T: Text>(pem_text: T): Certificate fails X509Error
pub fn Certificate.from_pem_bundle<ref T: Text>(pem_text: T): ArrayList<Certificate> fails X509Error
pub fn Certificate.to_der(self: &Self): ArrayList<u8> fails X509Error
pub fn Certificate.to_pem(self: &Self): String fails X509Error

pub fn Certificate.subject_cn(self: &Self): String? fails X509Error
pub fn Certificate.issuer_cn(self: &Self): String? fails X509Error
pub fn Certificate.serial_bytes(self: &Self): ArrayList<u8> fails X509Error
pub fn Certificate.not_before(self: &Self): SystemTime fails X509Error
pub fn Certificate.not_after(self: &Self): SystemTime fails X509Error
pub fn Certificate.san_dns_names(self: &Self): ArrayList<String> fails X509Error
pub fn Certificate.san_ip_addrs(self: &Self): ArrayList<IpAddr> fails X509Error
pub fn Certificate.is_ca(self: &Self): bool
pub fn Certificate.fingerprint_sha256(self: &Self): u8[32] fails X509Error
```

### Thread-Safety & Metadata Notes
- On construction (`from_der` / `from_native`), `X509_get_extension_flags(x509)` is called once eagerly so AWS-LC's cached `ex_flags` are initialized before `Certificate` can be shared across threads via `unsafe Share`.
- `is_ca` checks `(X509_get_extension_flags(x509) & EXFLAG_CA) != 0` (strictly requires BasicConstraints `CA:TRUE`; X.509v3 leaf certs and extensionless certs return `false`).
- `not_before` / `not_after` decode via `ASN1_TIME_to_posix(&t, &mut secs)` and return `SystemTime.from_unix_secs(secs, 0)`.
- `serial_bytes` reads `X509_get0_serialNumber` via `ASN1_STRING_get0_data` / `ASN1_STRING_length` (returning `[0]` if length is zero).
- `subject_cn` / `issuer_cn` query `X509_NAME_get_index_by_NID(..., NID_commonName, -1)` and decode via `ASN1_STRING_to_UTF8`, always freeing the returned buffer with `OPENSSL_free`.
- `san_dns_names` / `san_ip_addrs` decode `NID_subject_alt_name` via `X509_get_ext_d2i` into `GENERAL_NAMES*`, inspect `GEN_DNS` (IA5String) and `GEN_IPADD` (4-byte IPv4 or 16-byte IPv6), and always free via `GENERAL_NAMES_free`.

---

## 4. `TrustStore`, `VerifyOptions`, & `verify_chain`

```crux
pub struct TrustStore impl unsafe Transfer, unsafe Share {
    store: sys::X509_STORE*?;
}

drop fn TrustStore(self: &mut TrustStore)             // frees via X509_STORE_free
pub fn TrustStore.new(): TrustStore fails X509Error
pub fn TrustStore.add_cert(self: &mut Self, cert: &Certificate) fails X509Error
pub fn TrustStore.add_pem_bundle<ref T: Text>(self: &mut Self, pem_text: T): usize fails X509Error
pub fn TrustStore.system(): TrustStore fails X509Error

pub ref struct VerifyOptions {
    pub hostname: StringView?;
    pub ip: IpAddr?;
    pub at_time: SystemTime?;
    pub allow_self_signed: bool;
    pub max_depth: u32;
}

pub fn VerifyOptions.defaults(): VerifyOptions
pub fn VerifyOptions.for_host(hostname: StringView): VerifyOptions from hostname
pub fn VerifyOptions.for_ip(ip: IpAddr): VerifyOptions
pub fn VerifyOptions.with_hostname(self: Self, hostname: StringView): VerifyOptions from self, hostname
pub fn VerifyOptions.with_ip(self: Self, ip: IpAddr): VerifyOptions from self
pub fn VerifyOptions.with_time(self: Self, at_time: SystemTime): VerifyOptions from self
pub fn VerifyOptions.with_allow_self_signed(self: Self, allow: bool): VerifyOptions from self
pub fn VerifyOptions.with_max_depth(self: Self, max_depth: u32): VerifyOptions from self

pub fn verify_chain(
    leaf: &Certificate,
    intermediates: Slice<Certificate>,
    store: &TrustStore,
    options: &VerifyOptions
) fails X509Error
```

### Verification Guarantees
- `allow_self_signed` defaults to `false` in `VerifyOptions.defaults()`, `for_host`, and `for_ip`.
- `X509_VERIFY_PARAM_set_flags` sets `X509_V_FLAG_CHECK_SS_SIGNATURE | X509_V_FLAG_X509_STRICT`, and `X509_STORE` enables `X509_V_FLAG_PARTIAL_CHAIN | X509_V_FLAG_TRUSTED_FIRST`.
- When `options.hostname` is set, `X509_VERIFY_PARAM_set_hostflags(param, X509_CHECK_FLAG_NEVER_CHECK_SUBJECT)` disables deprecated CN fallback so only SubjectAltName DNS entries match, and `X509_VERIFY_PARAM_set1_host` enforces RFC 6125 hostname/wildcard matching.
- When `options.ip` is set, `X509_VERIFY_PARAM_set1_ip` checks the exact 4-byte IPv4 or 16-byte IPv6 binary representation against SAN `iPAddress` entries.
- When `options.at_time` is set, `X509_VERIFY_PARAM_set_time_posix(param, t.unix_secs())` evaluates certificate validity at the exact caller timestamp.
- When `options.allow_self_signed == true` and `X509_verify_cert` fails specifically with `X509_V_ERR_DEPTH_ZERO_SELF_SIGNED_CERT`, `verify_chain` constructs a scoped temporary `X509_STORE` containing only `leaf` (no intermediates) with `X509_V_FLAG_CHECK_SS_SIGNATURE` and runs full `X509_verify_cert` again so expiry, hostname/IP, and self-signature integrity are still strictly verified. An unknown-CA leaf (`UNABLE_TO_GET_ISSUER_CERT_LOCALLY`) is never accepted even with `allow_self_signed: true`.
- AWS-LC `X509_V_ERR_*` codes map cleanly to `X509Error`:
  - `CERT_HAS_EXPIRED` -> `.expired`
  - `CERT_NOT_YET_VALID` -> `.not_yet_valid`
  - `HOSTNAME_MISMATCH`, `IP_ADDRESS_MISMATCH` -> `.hostname_mismatch`
  - `CERT_SIGNATURE_FAILURE`, `UNABLE_TO_DECRYPT_CERT_SIGNATURE` -> `.bad_signature`
  - `DEPTH_ZERO_SELF_SIGNED_CERT`, `SELF_SIGNED_CERT_IN_CHAIN`, `UNABLE_TO_GET_ISSUER_CERT`, `UNABLE_TO_GET_ISSUER_CERT_LOCALLY`, `UNABLE_TO_VERIFY_LEAF_SIGNATURE`, `CERT_UNTRUSTED` -> `.untrusted_root`
  - `OUT_OF_MEM` -> `.out_of_memory`
  - `INVALID_CA`, `INVALID_NON_CA`, `PATH_LENGTH_EXCEEDED`, `CERT_CHAIN_TOO_LONG`, `KEYUSAGE_NO_CERTSIGN`, etc. -> `.verification_failed`

### System Trust Roots (`TrustStore.system`)
- **Windows**: enumerates the `"ROOT"` system store via `CertOpenSystemStoreW` / `CertEnumCertificatesInStore` / `CertCloseStore`, parsing each DER certificate and inserting into `X509_STORE`.
- **Linux / macOS (POSIX)**: calls `X509_STORE_set_default_paths` and loads standard bundle files (`/etc/ssl/certs/ca-certificates.crt`, `/etc/pki/tls/certs/ca-bundle.crt`, `/etc/ssl/cert.pem`) and `/etc/ssl/certs` directory via `X509_STORE_load_locations`.

---

## 5. `Csr` (`CertificateRequest`)

```crux
pub struct Csr impl unsafe Transfer, unsafe Share {
    raw: awslc::X509_REQ*?;
}

pub type CertificateRequest = Csr;

drop fn Csr(self: &mut Csr)                            // frees via X509_REQ_free

pub struct CsrParams {
    pub common_name: String;
    pub dns_names: ArrayList<String>;
    pub ip_addrs: ArrayList<IpAddr>;
    pub key_algorithm: KeyAlgorithm;
}

pub fn CsrParams.defaults<ref T: Text>(common_name: T): CsrParams
pub fn CsrParams.with_dns<ref T: Text>(self: Self, name: T): CsrParams
pub fn CsrParams.with_dns_names(self: Self, names: Slice<StringView>): CsrParams
pub fn CsrParams.with_ip(self: Self, ip: IpAddr): CsrParams
pub fn CsrParams.with_key_algorithm(self: Self, alg: KeyAlgorithm): CsrParams

pub struct GeneratedCsr {
    pub csr: Csr;
    pub csr_pem: String;
    pub key_pem: String;
}

pub fn Csr.generate(params: &CsrParams): GeneratedCsr fails X509Error
pub fn Csr.from_der(der: Slice<u8>): Csr fails X509Error
pub fn Csr.from_pem<ref T: Text>(pem_text: T): Csr fails X509Error
pub fn Csr.to_der(self: &Self): ArrayList<u8> fails X509Error
pub fn Csr.to_pem(self: &Self): String fails X509Error
pub fn Csr.verify_signature(self: &Self) fails X509Error
pub fn Csr.subject_cn(self: &Self): String? fails X509Error
pub fn Csr.san_dns_names(self: &Self): ArrayList<String> fails X509Error
pub fn Csr.san_ip_addrs(self: &Self): ArrayList<IpAddr> fails X509Error
```

- `Csr.generate` supports both `.ecdsa_p256` (signed with `EVP_sha256()`) and `.ed25519` (generated via `std::random::os` + `EVP_PKEY_new_raw_private_key`, signed with `md = null` per PureEdDSA).
- Temporary `EVP_PKEY*` and key-export `BIO*` memory buffers are wiped via `OPENSSL_cleanse` before freeing.
- `Csr.verify_signature` checks `X509_REQ_get0_pubkey` and `X509_REQ_verify(req, pubkey)`: returns `ok()` on `1`, `err(X509Error.bad_signature)` on `0`, and `err(X509Error.invalid_key)` if no valid public key is present.

---

## 6. Self-Signed Generation & CSR Signing

```crux
pub struct SelfSignedParams {
    pub common_name: String;
    pub dns_names: ArrayList<String>;
    pub ip_addrs: ArrayList<IpAddr>;
    pub valid_for: Duration;
    pub not_before: SystemTime?;
    pub is_ca: bool;
    pub key_algorithm: KeyAlgorithm;
}

pub fn SelfSignedParams.defaults<ref T: Text>(common_name: T): SelfSignedParams
pub fn SelfSignedParams.with_dns<ref T: Text>(self: Self, name: T): SelfSignedParams
pub fn SelfSignedParams.with_dns_names(self: Self, names: Slice<StringView>): SelfSignedParams
pub fn SelfSignedParams.with_ip(self: Self, ip: IpAddr): SelfSignedParams
pub fn SelfSignedParams.with_valid_for(self: Self, valid_for: Duration): SelfSignedParams
pub fn SelfSignedParams.with_not_before(self: Self, not_before: SystemTime): SelfSignedParams
pub fn SelfSignedParams.with_is_ca(self: Self, is_ca: bool): SelfSignedParams
pub fn SelfSignedParams.with_key_algorithm(self: Self, alg: KeyAlgorithm): SelfSignedParams

pub struct GeneratedCert {
    pub cert: Certificate;
    pub cert_pem: String;
    pub key_pem: String;
}

pub fn generate_self_signed(params: &SelfSignedParams): GeneratedCert fails X509Error
pub fn generate_dev_cert<ref T: Text>(host: T, valid_for: Duration): GeneratedCert fails X509Error

pub struct IssueParams {
    pub valid_for: Duration;
    pub not_before: SystemTime?;
    pub is_ca: bool;
    pub path_len: u32?;
}

pub fn IssueParams.leaf(valid_for: Duration): IssueParams
pub fn IssueParams.ca(valid_for: Duration, path_len: u32?): IssueParams

pub fn sign_csr<ref T: Text>(
    csr: &Csr,
    issuer_cert: &Certificate,
    issuer_key_pem: T,
    params: &IssueParams
): Certificate fails X509Error
```

### Security & Cleanup Invariants
- `generate_self_signed` generates a fresh ECDSA P-256 or Ed25519 key pair, sets X.509v3 (`version = 2`), assigns a 128-bit positive CSPRNG serial number (`std::random::os`), sets `notBefore` (default `now - 60s` for clock skew) and `notAfter` (`notBefore + valid_for`), sets `BasicConstraints` (`critical,CA:TRUE` or `critical,CA:FALSE`), `KeyUsage`, `ExtendedKeyUsage` (`serverAuth,clientAuth` for leaves), optional `SubjectAltName`, signs the certificate, exports PEM cert and PKCS#8 PEM private key, and cleanses/frees all temporary `EVP_PKEY*`, seed buffers, and `BIO*` buffers on every return path.
- `generate_dev_cert(host, valid_for)` provides a one-line dev/test path, placing `host` in `ip_addrs` when it parses as an `IpAddr` or in `dns_names` otherwise.
- `sign_csr` verifies the CSR proof-of-possession signature (`csr.verify_signature()`) and checks that `issuer_key_pem` matches `issuer_cert` (`X509_check_private_key`) before issuing, copying subject and SAN extensions from the CSR and cleansing/freeing the issuer `EVP_PKEY*` on every path.

---

## 7. Benchmarks (Release `-O2`)

Measured with `cruxc build --release` on Windows `windows-x64` (`aws-lc` vendored static build, `CRUX_INTERNAL_VENDOR_ROOT=C:/repos/cairn/build/vendor-stage`):

| Operation | Iterations | Total Time | Per-Op Latency | Throughput |
| --- | ---: | ---: | ---: | ---: |
| Self-signed ECDSA P-256 (`generate_self_signed`) | 500 | 45,098 us | 90.2 us/op | ~11,087 ops/s |
| Self-signed Ed25519 (`generate_self_signed`) | 500 | 61,978 us | 124.0 us/op | ~8,067 ops/s |
| DER certificate parse (`Certificate.from_der`) | 10,000 | 195,309 us | 19.5 us/op | ~51,201 ops/s |
| 3-tier chain verify (`verify_chain`, root -> inter -> leaf + SAN host) | 2,000 | 458,769 us | 229.4 us/op | ~4,359 ops/s |
