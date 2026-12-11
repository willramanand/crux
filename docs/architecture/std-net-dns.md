# std::net::dns Design (G3.3)

Scope: pure-Clynx cancellable DNS wire resolver (`stdlib/std/net/dns.cx` facade + `stdlib/std/net/dns/{error,wire,hosts,config,resolver}.cx`), replacing blocking `getaddrinfo` usage for cancellable lookups with `Context`-bounded UDP/TCP resolution. Zero C++ compiler or runtime changes (`src/modules.cpp` untouched). Follows Clynx stdlib idioms (`fails`/`try`, `&Context` first non-self parameter per Rule R-ctx, `<ref T: Text>`, `std::net::{udp, tcp, wait, addr}`, `std::random::os`, `fmt::Describe`, `ops::Eq`, strict pay-for-what-you-use linkage).

---

## 1. Module Structure, Re-Exports & Pay-For-What-You-Use

```
stdlib/std/net/dns.cx            # facade: re-exports public DNS types, limits, and Resolver (Layer: os)
stdlib/std/net/dns/error.cx      # DnsError, DnsErrorKind, RecordType, trust-boundary limits (Layer: core)
stdlib/std/net/dns/wire.cx       # pure RFC 1035/2782/3596/6844/6891 encoder & decoder (Layer: coll)
stdlib/std/net/dns/hosts.cx      # bounded /etc/hosts and Windows hosts parser (Layer: os)
stdlib/std/net/dns/config.cx     # DnsConfig + OS discovery (resolv.conf / System32 dynamic load) (Layer: os)
stdlib/std/net/dns/resolver.cx   # Resolver: UDP + Context wait, TCP TC=1 fallback, CNAME/search/hosts (Layer: os)
```

### `std::net` Re-Export Decision & Linkage Isolation
- **`stdlib/std/net.cx` is unchanged**: callers import `std::net::dns` explicitly (matching `std::crypto::x509` isolation from `std::crypto`). Reasons:
  1. **Zero compile/link impact on non-DNS networking**: programs using `std::net::tcp`, `std::net::udp`, `std::net::tls`, or `std::http` pay zero extra imports (`std::fs`, `std::sys::windows::dylib_open`, `std::random::os`) unless they import `std::net::dns`.
  2. **Clean symbol namespace**: avoids polluting `std::net::*` with DNS-specific types (`Record`, `RData`, `Resolver`).
  3. **Backwards compatibility**: `std::net::tcp::resolve_host` remains intact for legacy callers until HTTP/TLS integration replaces blocking `getaddrinfo` calls under `&Context`.
- **`std::net::dns::wire` has zero OS/socket dependencies (`Layer: coll`)**: supports pure in-memory unit tests, parser fuzzing, and offline Release `-O2` wire benchmarks.
- **Zero `src/modules.cpp` edits on Windows**: `std::net::dns::config` dynamically loads System32 DLLs via `std::sys::windows::dylib_open` (`LoadLibraryExW(..., LOAD_LIBRARY_SEARCH_SYSTEM32)`, never CWD/PATH per D-C68), avoiding new default linker inputs for all `std::net` users.

---

## 2. Error Model, Record Types & Limits

### 2.1 `DnsErrorKind` & `DnsError`

```crux
pub enum DnsErrorKind: u8 impl ops::Eq, fmt::Describe {
    nxdomain = 0,       // RCODE 3: domain name does not exist
    servfail,           // RCODE 2: upstream server failure
    refused,            // RCODE 5: query refused
    format_error,       // RCODE 1: server rejected query format
    not_implemented,    // RCODE 4: server does not support query type/opcode
    no_records,         // NOERROR (RCODE 0) with zero matching records (NODATA)
    invalid_name,       // malformed domain, empty/overlong label (>63), wire name >255, NUL
    malformed_packet,   // truncated/corrupt wire header, label loop, invalid RDATA length
    truncated,          // response still TC=1 after TCP fallback
    cancelled,          // Context cancelled (Reason.cancelled)
    timed_out,          // Context deadline or upstream DNS retry attempts exhausted
    io,                 // underlying socket or OS config I/O error
    no_nameservers,     // DnsConfig has 0 nameservers or OS config found none
    cname_loop,         // CNAME chain exceeded MAX_CNAME_HOPS or revisited a canonical name
    limit_exceeded,     // response RR count, TCP frame, or config file exceeded hard cap
}

pub struct DnsError impl fmt::Describe {
    pub kind: DnsErrorKind;
    pub rcode: u16?;          // raw wire / EDNS0 extended RCODE when failure originated from a DNS response
    pub io_error: io::Error?; // underlying OS/socket cause when kind == .io (or mapped cancel/timeout)
    pub detail: String;
}

pub fn DnsError.of(kind: DnsErrorKind): DnsError
pub fn DnsError.with_detail(kind: DnsErrorKind, detail: StringView): DnsError
pub fn DnsError.from_io(e: io::Error): DnsError       // .cancelled -> .cancelled, .timed_out -> .timed_out, else .io (preserving io_error)
pub fn DnsError.from_reason(r: context::Reason): DnsError
```

### 2.2 Record Types & Structured RDATA

```crux
pub enum RecordType impl ops::Eq, fmt::Describe {
    a,      // 1   (RFC 1035)
    ns,     // 2   (RFC 1035)
    cname,  // 5   (RFC 1035)
    ptr,    // 12  (RFC 1035)
    mx,     // 15  (RFC 1035)
    txt,    // 16  (RFC 1035)
    aaaa,   // 28  (RFC 3596)
    srv,    // 33  (RFC 2782)
    caa,    // 257 (RFC 6844 / 8659)
    other { pub code: u16 },
}

pub fn RecordType.code(self: &Self): u16
pub fn RecordType.from_code(code: u16): RecordType

pub struct MxRecord impl ops::Eq {
    pub preference: u16;
    pub exchange: String;
}

pub struct SrvRecord impl ops::Eq {
    pub priority: u16;
    pub weight: u16;
    pub port: u16;
    pub target: String;
}

pub struct CaaRecord impl ops::Eq {
    pub flags: u8;        // bit 7 = issuer critical
    pub tag: String;      // 1..=255 ASCII alphanumeric tag per RFC 8659 §4.1.1 (e.g. "issue", "issuewild", "iodef")
    pub value: ArrayList<u8>;
}

pub fn CaaRecord.is_critical(self: &Self): bool
pub fn CaaRecord.value_str(self: &Self): StringView?

pub enum RData {
    a { pub addr: Ipv4Addr },
    aaaa { pub addr: Ipv6Addr },
    cname { pub target: String },
    ptr { pub target: String },
    ns { pub target: String },
    txt { pub chunks: ArrayList<ArrayList<u8>> }, // RFC 1035 <character-string> sequence (0..=255B each)
    mx { pub value: MxRecord },
    srv { pub value: SrvRecord },
    caa { pub value: CaaRecord },
    unknown { pub rtype: u16, pub data: ArrayList<u8> },
}

pub struct Record {
    pub name: String;     // normalized owner domain (no trailing root dot unless ".")
    pub rtype: RecordType;
    pub rclass: u16;      // 1 = IN
    pub ttl: u32;         // raw wire TTL in seconds
    pub rdata: RData;
}

pub struct Question {
    pub name: String;
    pub rtype: RecordType;
    pub qclass: u16;
}

pub struct Response {
    pub id: u16;
    pub rcode: u16;           // 4-bit header RCODE combined with EDNS0 OPT upper-8-bit EXTENDED-RCODE
    pub authoritative: bool;
    pub truncated: bool;
    pub recursion_desired: bool;
    pub recursion_available: bool;
    pub questions: ArrayList<Question>;
    pub answers: ArrayList<Record>;
    pub authorities: ArrayList<Record>;
    pub additionals: ArrayList<Record>;
}
```

### 2.3 Security & DoS Trust-Boundary Limits

| Constant | Value | Purpose |
| --- | ---: | --- |
| `DEFAULT_DNS_PORT` | `53` | Standard UDP/TCP DNS port |
| `DEFAULT_EDNS_UDP_PAYLOAD` | `1232` | RFC 6891 / DNS Flag Day IP-fragmentation-safe EDNS0 UDP payload size |
| `MAX_UDP_RECV_BYTES` | `4096` | Fixed stack buffer size for `UdpSocket.recv_from` |
| `MAX_TCP_MESSAGE_BYTES` | `65535` | Hard cap on RFC 1035 2-byte length-prefixed TCP responses |
| `MAX_LABEL_BYTES` | `63` | RFC 1035 single DNS label length cap |
| `MAX_NAME_WIRE_BYTES` | `255` | RFC 1035 wire domain name octet cap (including trailing root `0`) |
| `MAX_COMPRESSION_HOPS` | `16` | Hard cap on compression pointer (`0xC0`) dereferences per decoded domain name |
| `MAX_RR_COUNT` | `256` | Total RRs permitted across `ANCOUNT + NSCOUNT + ARCOUNT` in a single packet |
| `MAX_CNAME_HOPS` | `8` | Default cap on CNAME redirections (`DnsConfig.max_cname_hops` bounded `<= 16`) |
| `MAX_NAMESERVERS` | `8` | Cap on configured upstream nameservers |
| `MAX_SEARCH_DOMAINS` | `6` | Cap on search suffixes (`resolv.conf` / Windows adapter suffix list) |
| `MAX_NDOTS` | `15` | Cap on `DnsConfig.ndots` (per glibc `RES_MAXNDOTS`) |
| `MAX_CONFIG_FILE_BYTES` | `65536` | Cap on `/etc/resolv.conf` read size (64 KiB) |
| `MAX_HOSTS_FILE_BYTES` | `1048576` | Cap on OS `hosts` file read size (1 MiB) |

---

## 3. Configuration & `Resolver` Public API

### 3.1 `DnsConfig` & `HostEntry`

```crux
pub struct HostEntry {
    pub ip: IpAddr;
    pub names: ArrayList<String>; // lowercase canonical hostnames & aliases
}

pub struct DnsConfig {
    pub nameservers: ArrayList<SocketAddr>; // default port 53 when parsed without port
    pub search: ArrayList<String>;
    pub ndots: u8;                          // default 1
    pub timeout: Duration;                  // per-attempt UDP/TCP timeout (default 5s)
    pub attempts: u8;                       // rounds across nameservers (default 2)
    pub edns0: bool;                        // advertise EDNS0 OPT UDP=1232 (default true)
    pub use_hosts: bool;                    // consult OS hosts table before network (default true)
    pub hosts: ArrayList<HostEntry>;        // populated by system() or explicit test overrides
    pub max_cname_hops: u8;                 // default 8
}

pub fn DnsConfig.defaults(): DnsConfig
pub fn DnsConfig.system(): DnsConfig fails DnsError
pub fn DnsConfig.with_nameserver(self: Self, addr: SocketAddr): DnsConfig
pub fn DnsConfig.with_nameservers(self: Self, addrs: Slice<SocketAddr>): DnsConfig
pub fn DnsConfig.with_search(self: Self, domains: Slice<StringView>): DnsConfig
pub fn DnsConfig.with_ndots(self: Self, ndots: u8): DnsConfig
pub fn DnsConfig.with_timeout(self: Self, timeout: Duration): DnsConfig
pub fn DnsConfig.with_attempts(self: Self, attempts: u8): DnsConfig
pub fn DnsConfig.with_edns0(self: Self, enabled: bool): DnsConfig
pub fn DnsConfig.with_hosts(self: Self, enabled: bool): DnsConfig
pub fn DnsConfig.with_host_entries(self: Self, entries: ArrayList<HostEntry>): DnsConfig
```

### 3.2 `Resolver` (Rule R-ctx: `&Context` First Non-Self Parameter)

```crux
pub struct Resolver {
    config: DnsConfig;
}

pub fn Resolver.system(): Resolver fails DnsError
pub fn Resolver.with_config(config: DnsConfig): Resolver fails DnsError
pub fn Resolver.config(self: &Self): &DnsConfig

// High-level typed lookups (honor IP literals where applicable, hosts table, ndots/search, CNAME follow)
pub fn Resolver.lookup_ip<ref T: Text>(self: &Self, ctx: &Context, host: T): ArrayList<IpAddr> fails DnsError
pub fn Resolver.lookup_a<ref T: Text>(self: &Self, ctx: &Context, host: T): ArrayList<Ipv4Addr> fails DnsError
pub fn Resolver.lookup_aaaa<ref T: Text>(self: &Self, ctx: &Context, host: T): ArrayList<Ipv6Addr> fails DnsError
pub fn Resolver.lookup_cname<ref T: Text>(self: &Self, ctx: &Context, host: T): String fails DnsError
pub fn Resolver.lookup_ns<ref T: Text>(self: &Self, ctx: &Context, host: T): ArrayList<String> fails DnsError
pub fn Resolver.lookup_txt<ref T: Text>(self: &Self, ctx: &Context, host: T): ArrayList<String> fails DnsError
pub fn Resolver.lookup_mx<ref T: Text>(self: &Self, ctx: &Context, host: T): ArrayList<MxRecord> fails DnsError
pub fn Resolver.lookup_srv<ref S: Text, ref P: Text, ref D: Text>(self: &Self, ctx: &Context, service: S, proto: P, domain: D): ArrayList<SrvRecord> fails DnsError
pub fn Resolver.lookup_srv_name<ref T: Text>(self: &Self, ctx: &Context, name: T): ArrayList<SrvRecord> fails DnsError
pub fn Resolver.lookup_caa<ref T: Text>(self: &Self, ctx: &Context, domain: T): ArrayList<CaaRecord> fails DnsError
pub fn Resolver.lookup_ptr(self: &Self, ctx: &Context, ip: IpAddr): ArrayList<String> fails DnsError

// Mid-level & raw wire entry points
pub fn Resolver.resolve<ref T: Text>(self: &Self, ctx: &Context, name: T, rtype: RecordType): ArrayList<Record> fails DnsError
pub fn Resolver.query<ref T: Text>(self: &Self, ctx: &Context, name: T, rtype: RecordType): Response fails DnsError
```

#### Behavioral Contracts
- **Validation**: `Resolver.with_config` rejects `nameservers.len() == 0` (`DnsErrorKind.no_nameservers`), clamps/validates `attempts >= 1`, `timeout > Duration.zero()`, `ndots <= MAX_NDOTS`, `max_cname_hops <= 16`.
- **IP literal fast-path & `lookup_ip` dual-stack merge**: `lookup_ip`, `lookup_a`, and `lookup_aaaa` parse literal IP strings (`IpAddr.parse`) before consulting `hosts`, `search`, or sockets (`lookup_a` filters IPv4, `lookup_aaaa` filters IPv6, returning `no_records` on family mismatch). For hostnames, `lookup_ip` first checks `config.hosts` (when `use_hosts == true`) across the search-candidate list; on the first candidate yielding any host-table IP (`A` and/or `AAAA`), returns those addresses immediately without network queries. Otherwise, for each search candidate in order, queries `A` and `AAAA` (respecting `&ctx`): succeeds with merged `[A..., AAAA...]` if either family returns >= 1 address (ignoring `.nxdomain`/`.no_records`/transient failure on the other family), propagates `.cancelled` immediately if cancelled, and advances to the next search candidate when both families yield `.nxdomain` or `.no_records`.
- **Ordering**: `lookup_mx` sorts ascending by `preference`; `lookup_srv` / `lookup_srv_name` construct `_<service>._<proto>.<domain>` (stripping optional leading `_`) and sort ascending by `priority` (descending `weight` tie-break).
- **Reverse PTR**: `lookup_ptr(ip)` formats `d.c.b.a.in-addr.arpa` for IPv4 and 32-nibble `.ip6.arpa` for IPv6, checking `config.hosts` (when `use_hosts` is true) before issuing a `PTR` query.
- **Lossless TXT**: `lookup_txt` concatenates each TXT RR's `<character-string>` chunks as UTF-8 `String` (failing `.malformed_packet` if invalid UTF-8); callers needing raw non-UTF-8 TXT octets use `query` / `resolve` and inspect `RData.txt.chunks`.

---

## 4. Wire Protocol, Resolution & `Context` Cancellation

### 4.1 Wire Codec (`std::net::dns::wire`)
- **Encode (`encode_query`)**:
  - Validates domain labels (`1..=63` octets each, total wire length `<= 255`, no empty internal labels, trailing `.` allowed for FQDN root, no NUL bytes).
  - Writes 12-byte big-endian RFC 1035 header (`ID`, `RD=1`, `QDCOUNT=1`, `ARCOUNT=1` when EDNS0 enabled), QNAME wire labels, `QTYPE`, `QCLASS=1`, and optional EDNS0 `OPT` RR (root name `0x00`, `TYPE=41`, `CLASS=DEFAULT_EDNS_UDP_PAYLOAD (1232)`, `TTL=0`, `RDLEN=0`).
- **Decode (`decode_response`)**:
  - Requires `bytes.len() >= 12`, `QR == 1`, `QDCOUNT <= 1`, `ANCOUNT + NSCOUNT + ARCOUNT <= MAX_RR_COUNT`.
  - Reads compression pointers (`(b & 0xC0) == 0xC0`) with strict invariants:
    - Non-pointer label lengths must be `1..=63`; `(b & 0xC0)` values `0x40` and `0x80` are rejected (`malformed_packet`).
    - Pointer target offset must satisfy `offset >= 12 && offset < packet.len()`.
    - Pointer dereferences per decoded name are capped at `MAX_COMPRESSION_HOPS = 16`, and total decoded wire length at `MAX_NAME_WIRE_BYTES = 255`, eliminating infinite/exponential decompression loops.
  - Parses every section, extracts EDNS0 `OPT` (`TYPE=41`) upper-8-bit `EXTENDED-RCODE` from the `TTL` field `(opt_ttl >> 24) & 0xFF` into `Response.rcode: u16 = (ext << 4) | (flags & 0x0F)`, and verifies `rdlength` stays within `packet.len()` and record-specific RDATA matches wire length (4B `A`, 16B `AAAA`, exact name consumption for `CNAME`/`PTR`/`NS`, `2B + name` for `MX`, `6B + name` for `SRV`, `<character-string>` sum `== rdlength` for `TXT`, `1B + tag_len + tag + value` for `CAA` with `1 <= tag_len <= 255` ASCII alphanumeric per RFC 8659 §4.1.1).

### 4.2 Transport, EDNS0 Fallback & `Context` Propagation
1. **Up-front cancellation check**: `try check_context(ctx)` runs before any socket allocation; expired/cancelled contexts fail immediately with zero network traffic.
2. **UDP path**:
   - Picks local bind family matching nameserver (`0.0.0.0:0` or `[::]:0`), assigning an OS ephemeral source port.
   - Generates a fresh CSPRNG 16-bit `txid` via `std::random::os::try_fill` before `send_to`.
   - Narrows deadline per attempt: `let attempt_ctx = ctx.with_timeout(config.timeout)`.
   - Loops waiting on `sock.wait_readable(&attempt_ctx)` (`std::net::wait`, `< 50 ms` wake latency on cancel — typically `< 1 ms`), calling `sock.recv_from(&mut buf)` (`MAX_UDP_RECV_BYTES = 4096`).
   - **Spoof/noise filtering**: datagrams from a different peer `SocketAddr`, with `id != txid`, `QR == 0`, or mismatched echoed `(QNAME ASCII-icase, QTYPE, QCLASS)` are discarded and the wait loop continues until `attempt_ctx` expires or a valid reply arrives.
3. **EDNS0 `FORMERR`/`NOTIMP`/`BADVERS` fallback**: if an EDNS0 query receives `FORMERR` (`RCODE 1`), `NOTIMP` (`RCODE 4`), or `BADVERS` (extended `RCODE 16`), retries that attempt once without the `OPT` record.
4. **TCP fallback (`TC == 1`)**:
   - Connects using `attempt_ctx = ctx.with_timeout(config.timeout)`: `TcpStream.connect(&attempt_ctx, ns)` (never bypassing `config.timeout`).
   - Binds context via `stream.set_context(&attempt_ctx)` so `write_all` / `read_exact` abort in `< 50 ms` on cancel or timeout; clears via `stream.clear_context()` before drop.
   - Sends 2-byte big-endian length + query packet; reads 2-byte big-endian response length (`12..=MAX_TCP_MESSAGE_BYTES`) + exact payload; validates `(txid, question)`.
5. **Retry, answer filtering, `search`/`ndots`, CNAME resolution & error precedence**:
   - **Retry loop**: runs up to `config.attempts` passes over `config.nameservers`, stopping immediately on `.cancelled`, parent `ctx` deadline expiry, `NXDOMAIN`, or successful `NOERROR` response. Upstream `.timed_out` / transient `.io` / `SERVFAIL` / `REFUSED` advance to the next nameserver/attempt.
   - **Answer validation**: answers are filtered strictly to records whose owner `name` matches the active queried name or followed CNAME target (ASCII case-insensitive, trailing `.` normalized) AND whose `rclass == 1` (`IN`); mismatched or non-`IN` RRs in `ANCOUNT` are ignored.
   - **Search expansion**: trailing `.` suppresses search suffixes. Otherwise, names with label dots `>= ndots` try `<name>` first then `<name>.<suffix>`; names with dots `< ndots` try `<name>.<suffix>` first then `<name>`. Candidate advance continues ONLY on `.nxdomain` or `.no_records`; `.cancelled`, expired parent deadline, `.invalid_name`, `.no_nameservers`, or `.cname_loop` stop search immediately.
   - **Final error precedence**: across candidates/attempts, final error selection follows deterministic precedence: `.cancelled` > parent-deadline `.timed_out` > `.cname_loop` > `.no_records` > `.nxdomain` > last transient transport/server error (`.timed_out` / `.servfail` / `.refused` / `.io` / `.malformed_packet`).
   - **CNAME chasing**: if an answer contains `CNAME` for the current queried name (`rclass == 1`) without the target `rtype`, `Resolver` first checks remaining matching RRs in the same `Response.answers` for the chain target before issuing a follow-up query, tracking visited lowercase names to detect loops (`cname_loop`) and enforcing `config.max_cname_hops`.

---

## 5. OS Configuration Discovery (`config.cx` & `hosts.cx`)

### 5.1 POSIX (`@target::family("posix")`)
- **`/etc/resolv.conf`** (read capped at `MAX_CONFIG_FILE_BYTES`):
  - `nameserver <ip>` -> `SocketAddr.new(ip, 53)` (skipping zone-ID link-local tokens if unparseable, capping at `MAX_NAMESERVERS`).
  - `search <d1> <d2> ...` / `domain <d>` -> populates `search` (last `search`/`domain` directive wins per POSIX `resolv.conf`, capped at `MAX_SEARCH_DOMAINS`).
  - `options ndots:<N> timeout:<N> attempts:<N>` -> updates `ndots` (`0..=15`), `timeout` (seconds `1..=30`), `attempts` (`1..=5`).
  - Fallback when `nameserver` is absent: `127.0.0.1:53` (matching glibc `INADDR_LOOPBACK` fallback).
- **`/etc/hosts`**: parses IPv4/IPv6 + whitespace-separated aliases, ignoring `#` comments and inline `%scope` stripping only where invalid, capped at `MAX_HOSTS_FILE_BYTES`.

### 5.2 Windows (`@target::os("windows")`)
- **Zero C++ linker edits**: loads `iphlpapi.dll` and (for optional suffix fallback) `advapi32.dll` dynamically from System32 via `std::dylib::Library.open` (`LOAD_LIBRARY_SEARCH_SYSTEM32`, RAII `drop fn Library` -> `FreeLibrary`), and wraps registry `HKEY` handles in an RAII `RegKeyGuard` (`drop fn` -> `RegCloseKey`):
  1. `iphlpapi.dll` -> `GetAdaptersAddresses(AF_UNSPEC, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_FRIENDLY_NAME, ...)`: overflow retries (`ERROR_BUFFER_OVERFLOW == 111`) are capped at `MAX_ADAPTERS_RETRIES = 4` and buffer growth is capped at `MAX_ADAPTERS_BUF_BYTES = 4 MiB` (`DnsErrorKind.limit_exceeded` if exceeded). Inspects adapters with `OperStatus == IfOperStatusUp (1)` (preferring non-loopback unless only loopback exists), extracts `FirstDnsServerAddress` IPv4/IPv6 `SOCKADDR` entries (skipping `fec0:0:0:ffff::*` deprecated site-local DNS servers unless nothing else is available), and collects `DnsSuffix` search entries.
  2. Fallback to `iphlpapi.dll` -> `GetNetworkParams` (`FIXED_INFO.DnsServerList` + `DomainName`) and `advapi32.dll` (`RegOpenKeyExW` / `RegQueryValueExW` on `HKLM\SYSTEM\CurrentControlSet\Services\Tcpip\Parameters` `SearchList`, bounded at 64 KiB via `RegKeyGuard`) when `GetAdaptersAddresses` yields no suffixes or servers.
  3. **`hosts` path**: reads `%SystemRoot%\System32\drivers\etc\hosts` (resolving `%SystemRoot%` via `std::env::var_os("SystemRoot")` or `kernel32` `GetWindowsDirectoryW` fallback).

---

## 6. Verification & Benchmark Plan

### 6.1 Test Suite (`tests/std_os/net/dns_*.cx` + `tests/test_compiler.py`)
1. **Pure Wire Unit Tests (`dns_wire.cx`, no sockets)**:
   - Round-trip encode/decode for `A`, `AAAA`, `CNAME`, `PTR`, `NS`, `TXT` (multi-chunk & empty), `MX`, `SRV`, `CAA`, plus EDNS0 `OPT`.
   - Malformed/DoS vectors: compression self-loop (`0xC0 0x0C`), mutual 2-node loop, 20-hop pointer chain (`> MAX_COMPRESSION_HOPS`), pointer `< 12` or `>= len`, invalid label type (`0x40`/`0x80`), label `> 63`, name `> 255`, truncated header (`< 12B`), truncated RDATA, `ANCOUNT` exceeding `MAX_RR_COUNT`.
   - `resolv.conf` & `hosts` parser unit tests (`ndots`, `search`/`domain`, comments, invalid lines, size cap).
2. **Local Loopback UDP+TCP Mock DNS Server Tests (`dns_resolver.cx`)**:
   - **UDP happy paths**: typed lookups (`lookup_ip`, `lookup_a`, `lookup_aaaa`, `lookup_cname`, `lookup_ns`, `lookup_txt`, `lookup_mx` sort order, `lookup_srv` priority/weight sort, `lookup_caa`, `lookup_ptr`).
   - **Security spoofing defense**: mock sends wrong-TXID packet and wrong-question packet before legitimate reply -> resolver ignores spoofed datagrams and succeeds on authentic reply; also verifies non-matching peer source is ignored.
   - **Protocol fallbacks**: `TC=1` triggers TCP 2-byte length-prefixed query and returns large RR set; EDNS0 `FORMERR` triggers plain-DNS retry; multi-hop `CNAME` chase (in-packet and multi-round) + `CNAME` loop detection (`DnsErrorKind.cname_loop`).
   - **`search` + `ndots` + `hosts`**: `ndots=2` search ordering vs trailing `.` FQDN bypass; `hosts` table precedence over network queries.
   - **Context cancellation & deadline (< 50 ms SLA)**:
     - Pre-cancelled `Context` fails `.cancelled` immediately with zero UDP packets sent.
     - Background thread cancels `CancelSource` after ~30 ms while resolver is blocked on silent UDP mock -> returns `DnsErrorKind.cancelled` within `< 50 ms` (scaled via `CRUX_TEST_SCALE_PCT`).
     - Background thread cancels during silent TCP `TC=1` fallback after length/header stall -> `TcpStream` aborts within `< 50 ms`.
     - Tight `Context.with_timeout` overrides longer `DnsConfig.timeout` and returns `DnsErrorKind.timed_out`.
3. **Compiler / Cross-Target / Pay-For-What-You-Use Checks**:
   - `cruxc check` on `--target windows-x64`, `--target linux-x64`, and `--target macos-arm64`.
   - `--doc-check`, `scripts/gen_std_index.py --check`, and IR check confirming non-DNS programs (`std::net::tcp` / `std::net::udp`) import zero `std::net::dns` or `iphlpapi` symbols.
   - Guarded live OS test (`Resolver.system()` verification kept opt-in or local-config-only so CI sandboxes remain deterministic offline).

### 6.2 Release `-O2` Benchmark Results (`cruxc build --release`, Windows x64)
Measured in Release (`--release` / LLVM `-O2`) warm steady-state loops:

| Benchmark | Iterations | Total Time | Latency | Throughput | Target |
|---|---:|---:|---:|---:|---|
| `wire::encode_query` (20B QNAME + EDNS0 OPT) | 200,000 | 24,203 us | 0.121 us/op (121 ns) | ~8.26M ops/s | `< 0.5 us/op` |
| `wire::decode_response` (compressed A+AAAA+CNAME+MX+TXT+SRV+CAA+OPT) | 100,000 | 222,397 us | 2.223 us/op | ~450K ops/s | `< 3 us/op` |
| Loopback UDP `Resolver.lookup_a` (20 warmup + 500 measured) | 500 | — | p50 141 us / p99 257 us | — | p50 `< 200 us` |
