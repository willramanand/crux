# std::archive, std::hash::crc32, and Raw Deflate Design (G2.5)

Scope: `stdlib/std/hash.cx` (`crc32` / `Crc32`), `stdlib/std/compress/gzip.cx` (`raw_deflate_*`),
`stdlib/std/archive.cx` facade, and `stdlib/std/archive/{error,path,tar,zip}.cx`.
Follows Clynx stdlib idioms (`fails`/`try`, `ref struct` borrows, `<ref T: Text>` / `<ref P: PathLike>`
parameters, `std::io::{Read, Write, Seek}` streaming, `Eq` + `fmt::Describe` errors, and
pay-for-what-you-use linkage so `std::hash` stays `Layer: core` and `std::archive::tar` links zero
`zlib-ng`).

---

## 1. Module Structure & Pay-For-What-You-Use

```
stdlib/std/hash.cx               # re-exports `crc32`, `Crc32` (satisfies V32; Layer: core)
stdlib/std/hash/crc32.cx         # IEEE 802.3 CRC-32 slicing-by-8 implementation (Layer: core)
stdlib/std/compress/gzip.cx      # adds `raw_deflate_compress` / `raw_deflate_decompress` (wbits = -15; Layer: os)
stdlib/std/archive.cx            # facade: re-exports shared types, tar/zip readers & writers, + tar.gz helpers (Layer: os)
stdlib/std/archive/error.cx      # ArchiveError, ArchiveErrorKind, ArchiveLimits, EntryKind, ExtractOptions (Layer: os)
stdlib/std/archive/path.cx       # validate_archive_path, safe path normalization, symlink/parent confinement (Layer: os)
stdlib/std/archive/tar.cx        # USTAR + PAX TarReader<ref R: io::Read>, TarWriter<ref W: io::Write>, TarEntry (Layer: os; no zlib-ng)
stdlib/std/archive/zip.cx        # ZipReader<ref R: io::Read + io::Seek>, ZipWriter<ref W: io::Write>, ZipEntry (Layer: os)
```

### Linkage Isolation
- `std::hash` and `std::hash::crc32` remain `Layer: core` with zero allocations, zero OS calls, and
  zero vendor C linkage.
- `std::archive::tar` imports only `std::{collection, fmt, io, fs, path, slice, string, time}` and
  `std::archive::{error, path}` — **zero** `std::compress::gzip` / `zlib-ng` linkage. Programs using
  plain `.tar` archives do not link `zlib-ng`, `zstd`, `lz4`, or `aws-lc`.
- `std::archive::zip` and the `tar.gz` helpers in `std::archive` import `std::compress::gzip`
  (`zlib-ng`) and `std::hash::crc32`.

---

## 2. `std::hash::crc32` (V32)

IEEE 802.3 CRC-32 (polynomial `0x04C11DB7`, reflected `0xEDB88320`, initial state `0xFFFFFFFF`,
final XOR `0xFFFFFFFF`):
- Reference vector: `crc32("".bytes()) == 0x00000000`, `crc32("123456789".bytes()) == 0xCBF43926`.
- Uses a static 8x256 `const` lookup table (slicing-by-8) in pure Clynx for multi-GiB/s throughput
  on bulk payloads without C FFI.

```crux
pub struct Crc32 impl ops::Eq {
    state: u32;
}

pub fn Crc32.new(): Self
pub fn Crc32.from_initial(crc: u32): Self
pub fn Crc32.update(self: &mut Self, bytes: Slice<u8>)
pub fn Crc32.update_byte(self: &mut Self, b: u8)
pub fn Crc32.finish(self: &Self): u32
pub fn Crc32.reset(self: &mut Self)

pub fn crc32(bytes: Slice<u8>): u32
```

`Crc32.finish()` is non-consuming and non-mutating (matching `SipHash13.finish()`), returning
`~self.state`. `Crc32.from_initial(crc)` initializes `state = ~crc` to continue a prior checksum.

---

## 3. `std::compress::gzip` Raw Deflate Helpers

Over existing `compress_with_wbits` / `decompress_with_wbits` in `stdlib/std/compress/gzip.cx`:

```crux
const RAW_DEFLATE_WBITS: i32 = -15;

pub fn raw_deflate_compress(src: Slice<u8>, level: i32): ArrayList<u8> fails Error
pub fn raw_deflate_decompress(src: Slice<u8>, max_out: usize): ArrayList<u8> fails Error
```

- Uses `windowBits = -15` (RFC 1951 raw deflate without zlib or gzip header/trailer).
- `raw_deflate_decompress` retains the strict `max_out` streaming cap (checked in 32 KiB scratch
  chunks before `ArrayList` growth, returning `Error.limit_exceeded` prior to OOM) and rejects
  empty, truncated, or trailing-garbage streams with `Error.corrupt`.

---

## 4. Security & Trust Boundaries

Archive parsing and extraction are critical security boundaries (zip-slip, symlink escape,
archive/zip bombs, spoofed headers, integer overflow). All defaults are fail-closed.

### 4.1 Archive / Zip-Bomb Bounds (`ArchiveLimits`)

```crux
pub const DEFAULT_MAX_ENTRIES: usize = 65536;
pub const DEFAULT_MAX_ENTRY_BYTES: u64 = 67108864;       // 64 MiB
pub const DEFAULT_MAX_TOTAL_BYTES: u64 = 536870912;      // 512 MiB
pub const DEFAULT_MAX_HEADER_BYTES: usize = 65536;       // 64 KiB
pub const DEFAULT_MAX_PATH_BYTES: usize = 4096;          // 4 KiB
pub const DEFAULT_MAX_COMPRESSION_RATIO: u32 = 0;        // 0 = disabled by default; streaming byte caps always active

pub struct ArchiveLimits impl ops::Eq {
    /// Maximum number of archive entries processed (default 65,536).
    pub max_entries: usize;
    /// Maximum uncompressed byte size of any single entry (default 64 MiB).
    pub max_entry_bytes: u64;
    /// Maximum cumulative uncompressed bytes across all entries (default 512 MiB).
    pub max_total_bytes: u64;
    /// Maximum per-entry metadata / PAX / extra / comment bytes (default 64 KiB).
    pub max_header_bytes: usize;
    /// Maximum byte length of an entry path or link target (default 4 KiB).
    pub max_path_bytes: usize;
    /// Optional maximum uncompressed/compressed ratio for compressed entries (0 = disabled).
    pub max_compression_ratio: u32;
}

pub fn ArchiveLimits.defaults(): Self
pub fn ArchiveLimits.new(): Self
```

Mandatory bomb & overflow invariants:
1. **Invalid config rejection**: Any `max_entries == 0`, `max_entry_bytes == 0`,
   `max_total_bytes == 0`, `max_header_bytes == 0`, or `max_path_bytes == 0` fails with
   `ArchiveErrorKind.invalid_config`.
2. **Pre-allocation and streaming caps**:
   - Archive headers are **never** trusted for blind `with_capacity(header_size)` allocations.
   - Before reading/decompressing an entry, `entry_size > limits.max_entry_bytes` and
     `entry_size > limits.max_total_bytes - total_bytes` fail immediately with `.limit_exceeded`.
   - Decompression (`raw_deflate_decompress`, `gzip_decompress`) receives
     `cap = min(limits.max_entry_bytes, limits.max_total_bytes - total_bytes)` so a lying header
     (claiming `uncompressed_size = 10` for a 1 GiB bomb) aborts inside the 32 KiB inflate loop
     with `.limit_exceeded` before allocating.
   - In ZIP, `compressed_size` is bounded by both remaining archive bytes (`payload_end <= cd_offset`)
     and `limits.max_entry_bytes` (+ deflate stored-block overhead), preventing huge compressed-buffer
     allocations on forged headers.
   - When `max_compression_ratio > 0`, `uncompressed > compressed * max_compression_ratio`
     (checked with overflow-safe division/multiplication) fails with `.limit_exceeded`.
3. **ZIP Header vs Central Directory Consistency**:
   - Every ZIP entry read verifies Local File Header (`0x04034b50`) against its Central Directory
     (`0x02014b50`) record: `method`, `flags` (bit-compatible), `name` bytes, and (when bit 3 data
     descriptor is unset) exact equality of `crc32`, `compressed_size`, and `uncompressed_size`.
     When bit 3 is set, LFH fields must be `0` or match CD, and the trailing data descriptor must
     match CD. Any mismatch fails immediately with `.corrupt` (spoofing rejected).
4. **Overflow-safe integer & offset arithmetic**:
   - Tar octal and base-256 sizes, 512-byte padding round-up (`(size + 511) & ~511`), PAX record
     lengths, and ZIP EOCD/CD/LFH offsets use checked subtraction / division before arithmetic.
   - Truncated or malformed archives fail deterministically with `.unexpected_eof`, `.corrupt`, or
     `.checksum_mismatch` with zero out-of-bounds panics.

### 4.2 Zip-Slip & Path Traversal Prevention (`validate_archive_path` & `extract_to`)

```crux
pub struct ExtractOptions impl ops::Eq {
    /// Archive resource bounds (default `ArchiveLimits.defaults()`).
    pub limits: ArchiveLimits;
    /// Allow extracting symbolic links whose targets stay confined inside `dest_dir` (default `false`).
    pub allow_symlinks: bool;
    /// Allow extracting hard links whose targets stay confined inside `dest_dir` (default `false`).
    pub allow_hardlinks: bool;
    /// Allow overwriting existing regular files (never overwrites symlinks/directories; default `false`).
    pub overwrite: bool;
}

pub fn ExtractOptions.defaults(): Self
pub fn ExtractOptions.new(): Self

pub fn validate_archive_path<ref T: Text>(raw: T, max_bytes: usize): String fails ArchiveError
```

`validate_archive_path` enforces:
1. Valid UTF-8, non-empty, `<= max_bytes`, and zero NUL (`\0`) bytes.
2. Refuses any backslash `\` anywhere in the path (prevents Windows/cross-platform `..\evil`).
3. Refuses leading `/` (`path_traversal`).
4. Refuses Windows drive prefixes (`C:...`), UNC (`//server/share` / `\\...`), and colon in drive
   position (`seg[0]` ASCII alpha and `seg[1] == ':'` in any `/` segment) on **all** platforms.
5. Splits on `/`:
   - Refuses any `..` segment (`path_traversal`) — never collapses `a/../b`.
   - Collapses `.` and empty repeated `/` segments (trailing `/` stripped after recording directory
     nature in entry metadata).
   - Rejects paths that normalize to empty (such as `""`, `"."`, `"./"`), returning `.invalid_path`.
     (In `extract_to`, an explicit `.directory` entry literally named `"."` or `"./"` is safely
     skipped as the archive root directory; any non-directory `"."` fails `.invalid_path`.)

Safe extraction (`extract_to` / `extract_to_with`) additionally enforces:
1. **Default link refusal**: `.symlink` and `.hardlink` entries fail immediately with
   `ArchiveErrorKind.unsafe_link` unless `allow_symlinks` / `allow_hardlinks` is explicitly `true`.
2. **Symlink & parent confinement**:
   - Canonicalizes `dest_dir` (`fs::create_dir_all` + `fs::canonical`).
   - Walks every intermediate directory component under `dest_dir`, checking `fs::symlink_metadata`
     at each step and refusing any pre-existing symlink (`unsafe_link`) or non-directory.
   - Verifies `fs::canonical(parent)` starts with `canonical_dest` (`PathView.starts_with`).
   - Opens output files with `OpenOptions { write: true, create_new: true, ... }` by default
     (which never follows an existing symlink at the target path). When `overwrite: true`, checks
     `symlink_metadata` first (refusing symlinks/directories) before removing and re-creating with
     `create_new: true`.
   - When `allow_symlinks == true`, validates the symlink target is relative (no leading `/`, no `\`,
     no Windows prefix, no NUL) and lexically never escapes `dest_dir` when resolved from the link's
     parent directory.

---

## 5. Error Model

```crux
pub enum ArchiveErrorKind impl ops::Eq, fmt::Describe {
    io_error,
    invalid_config,
    unexpected_eof,
    corrupt,
    checksum_mismatch,
    limit_exceeded,
    invalid_path,
    path_traversal,
    unsafe_link,
    unsupported,
    already_exists,
    out_of_memory,
}

pub struct ArchiveError impl ops::Eq, fmt::Describe {
    pub kind: ArchiveErrorKind;
    pub entry_index: usize;
    pub offset: u64;
    pub io: io::Error?;
}
```

```crux
pub enum EntryKind impl ops::Eq, fmt::Describe {
    file,
    directory,
    symlink,
    hardlink,
    other,
}
```

---

## 6. `std::archive::tar` API (USTAR + PAX)

- Supports reading and writing POSIX.1-1988 USTAR headers and POSIX.1-2001 PAX (`'x'` per-file,
  `'g'` global) extended headers (`path`, `linkpath`, `size`, `mtime`, `uid`, `gid`), plus read
  support for GNU long name/linkname (`'L'` / `'K'`) and base-256 sizes.
- Header checksum (`chksum`) verified on every block (unsigned byte sum with checksum field as spaces).
- Two consecutive 512-byte all-zero blocks terminate the archive; short trailing blocks or abrupt EOF
  inside a header, payload, or 512-byte padding fail `.unexpected_eof`.
- `TarWriter` uses USTAR directly when `name` fits in `prefix` (<= 155) + `name` (<= 100), `link_name`
  <= 100, and `size <= 0x1_FFFFFFFF`, and automatically emits a PAX `'x'` extended header otherwise.

```crux
pub struct TarEntry impl ops::Eq {
    pub name: String;
    pub link_name: String;
    pub kind: EntryKind;
    pub size: u64;
    pub mode: u32;
    pub mtime: i64;
    pub uid: u64;
    pub gid: u64;
}

pub ref struct TarReader<ref R: io::Read> impl io::Read { ... }

pub fn TarReader.new(inner: R): Self from inner
pub fn TarReader.with_limits(inner: R, limits: ArchiveLimits): Self fails ArchiveError from inner
pub fn from_bytes(bytes: Slice<u8>): TarReader<io::SliceReader> from bytes
pub fn from_bytes_with(bytes: Slice<u8>, limits: ArchiveLimits): TarReader<io::SliceReader> fails ArchiveError from bytes
pub fn TarReader.from_bytes(bytes: Slice<u8>): TarReader<io::SliceReader> from bytes
pub fn TarReader.from_bytes_with(bytes: Slice<u8>, limits: ArchiveLimits): TarReader<io::SliceReader> fails ArchiveError from bytes

pub fn TarReader.next_entry(self: &mut Self): TarEntry? fails ArchiveError
pub fn TarReader.read_entry_bytes(self: &mut Self): ArrayList<u8> fails ArchiveError
pub fn TarReader.read_entry_to<ref W: io::Write>(self: &mut Self, out: &mut W): u64 fails ArchiveError
pub fn TarReader.extract_to<ref P: PathLike>(self: &mut Self, dest_dir: P) fails ArchiveError
pub fn TarReader.extract_to_with<ref P: PathLike>(self: &mut Self, dest_dir: P, opts: ExtractOptions) fails ArchiveError
pub fn TarReader.limits(self: &Self): ArchiveLimits
pub fn TarReader.entry_count(self: &Self): usize
pub fn TarReader.total_bytes_read(self: &Self): u64

pub ref struct TarWriter<ref W: io::Write> { ... }

pub fn TarWriter.new(inner: W): Self from inner
pub fn writer_to(out: &mut io::Write): TarWriter<io::WriteRef> from out
pub fn TarWriter.into_inner(self: Self): W from self.inner
pub fn TarWriter.add_bytes(self: &mut Self, name: StringView, data: Slice<u8>) fails ArchiveError
pub fn TarWriter.add_file_entry(self: &mut Self, name: StringView, data: Slice<u8>, mode: u32, mtime: i64) fails ArchiveError
pub fn TarWriter.add_dir(self: &mut Self, name: StringView) fails ArchiveError
pub fn TarWriter.add_dir_with(self: &mut Self, name: StringView, mode: u32, mtime: i64) fails ArchiveError
pub fn TarWriter.add_symlink(self: &mut Self, name: StringView, target: StringView) fails ArchiveError
pub fn TarWriter.add_entry_from(
    self: &mut Self, name: StringView, size: u64, mode: u32, mtime: i64, r: &mut io::Read
) fails ArchiveError
pub fn TarWriter.finish(self: &mut Self) fails ArchiveError
```

Convenience `tar.gz` helpers and facade re-exports in `std::archive`:
```crux
// Re-exported from std::archive::{error, path, tar, zip}:
//   ArchiveError, ArchiveErrorKind, ArchiveLimits, DEFAULT_*, EntryKind, ExtractOptions,
//   validate_archive_path, TarEntry, TarReader, TarWriter, tar_from_bytes, tar_from_bytes_with,
//   tar_writer_to, CompressionMethod, ZipEntry, ZipReader, ZipWriter, zip_from_bytes,
//   zip_from_bytes_with, zip_writer_to, zip_writer_to_with

pub fn tar_gz_from_bytes(gz_bytes: Slice<u8>): ArrayList<u8> fails ArchiveError
pub fn tar_gz_from_bytes_with(gz_bytes: Slice<u8>, limits: ArchiveLimits): ArrayList<u8> fails ArchiveError
pub fn tar_gz_to_bytes(tar_bytes: Slice<u8>, level: i32): ArrayList<u8> fails ArchiveError
pub fn extract_tar_gz<ref P: PathLike>(gz_bytes: Slice<u8>, dest_dir: P) fails ArchiveError
pub fn extract_tar_gz_with<ref P: PathLike>(gz_bytes: Slice<u8>, dest_dir: P, opts: ExtractOptions) fails ArchiveError
```
(Note: `tar_gz_from_bytes` decompresses via `gzip_decompress` bounded by `limits.max_total_bytes` + header allowance, and `extract_tar_gz` extracts safely through `TarReader.extract_to_with`.)

---

## 7. `std::archive::zip` API (ZIP32 Stored & Deflate)

- **Scope & 4 GiB / 65,535-Entry Cap**:
  - Targets standard 32-bit ZIP (PKWARE APPNOTE): Stored (`0`) and Deflate (`8`), CRC-32,
    Local File Header (`0x04034b50`), Central Directory (`0x02014b50`), and End of Central
    Directory (`0x06054b50`).
  - Documented ZIP32 cap: maximum `65,535` entries, maximum `4 GiB - 1` (`0xFFFFFFFF`) bytes per
    entry and total archive offset/size. `ZipWriter` rejects exceeding these caps with
    `.limit_exceeded`; `ZipReader` rejects ZIP64 sentinel markers (`0xFFFF` / `0xFFFFFFFF`),
    ZIP64 EOCD locators (`0x07064b50`), encrypted entries, and multi-disk archives cleanly with
    `.unsupported`.

```crux
pub enum CompressionMethod impl ops::Eq, fmt::Describe {
    stored,
    deflate,
}

pub struct ZipEntry impl ops::Eq {
    pub name: String;
    pub kind: EntryKind;
    pub method: CompressionMethod;
    pub crc32: u32;
    pub compressed_size: u64;
    pub uncompressed_size: u64;
    pub mode: u32;
    pub mtime: i64;
    pub is_utf8: bool;
}

pub ref struct ZipReader<ref R: io::Read + io::Seek> { ... }

pub fn ZipReader.new(inner: R): Self fails ArchiveError from inner
pub fn ZipReader.with_limits(inner: R, limits: ArchiveLimits): Self fails ArchiveError from inner
pub fn from_bytes(bytes: Slice<u8>): ZipReader<io::SliceReader> fails ArchiveError from bytes
pub fn from_bytes_with(bytes: Slice<u8>, limits: ArchiveLimits): ZipReader<io::SliceReader> fails ArchiveError from bytes
pub fn ZipReader.from_bytes(bytes: Slice<u8>): ZipReader<io::SliceReader> fails ArchiveError from bytes
pub fn ZipReader.from_bytes_with(bytes: Slice<u8>, limits: ArchiveLimits): ZipReader<io::SliceReader> fails ArchiveError from bytes

pub fn ZipReader.len(self: &Self): usize
pub fn ZipReader.is_empty(self: &Self): bool
pub fn ZipReader.entry(self: &Self, idx: usize): ZipEntry?
pub fn ZipReader.find(self: &Self, name: StringView): usize?
pub fn ZipReader.read_entry(self: &mut Self, idx: usize): ArrayList<u8> fails ArchiveError
pub fn ZipReader.read_by_name(self: &mut Self, name: StringView): ArrayList<u8> fails ArchiveError
pub fn ZipReader.extract_to<ref P: PathLike>(self: &mut Self, dest_dir: P) fails ArchiveError
pub fn ZipReader.extract_to_with<ref P: PathLike>(self: &mut Self, dest_dir: P, opts: ExtractOptions) fails ArchiveError

pub ref struct ZipWriter<ref W: io::Write> { ... }

pub fn ZipWriter.new(inner: W): Self from inner
pub fn ZipWriter.with_compression_level(inner: W, level: i32): Self fails ArchiveError from inner
pub fn writer_to(out: &mut io::Write): ZipWriter<io::WriteRef> from out
pub fn writer_to_with(out: &mut io::Write, level: i32): ZipWriter<io::WriteRef> fails ArchiveError from out
pub fn ZipWriter.into_inner(self: Self): W from self.inner
pub fn ZipWriter.add_bytes(
    self: &mut Self, name: StringView, data: Slice<u8>, method: CompressionMethod
) fails ArchiveError
pub fn ZipWriter.add_file_entry(
    self: &mut Self, name: StringView, data: Slice<u8>, method: CompressionMethod, mode: u32, mtime: i64
) fails ArchiveError
pub fn ZipWriter.add_dir(self: &mut Self, name: StringView) fails ArchiveError
pub fn ZipWriter.add_symlink(self: &mut Self, name: StringView, target: StringView) fails ArchiveError
pub fn ZipWriter.finish(self: &mut Self) fails ArchiveError
```

---

## 8. Easy Default Path

```crux
import std::archive;
import std::archive::tar;
import std::archive::zip;
import std::archive::zip::CompressionMethod;
import std::io::buffered::ByteWriter;

// Write a tar archive in memory and wrap as .tar.gz
var tar_bw = ByteWriter.new();
{
    var tw = tar::writer_to(&mut tar_bw);
    try tw.add_bytes("hello.txt", "hello world\n".bytes());
    try tw.add_dir("sub/");
    let data: u8[4] = [1, 2, 3, 4];
    try tw.add_bytes("sub/data.bin", &data);
    try tw.finish();
}
let tgz = try archive::tar_gz_to_bytes(tar_bw.as_bytes(), 6);
try archive::extract_tar_gz(tgz.as_slice(), "out_dir");

// Write and safely extract a ZIP archive
var zip_bw = ByteWriter.new();
{
    var zw = zip::writer_to(&mut zip_bw);
    try zw.add_bytes("notes.txt", "safe zip".bytes(), .deflate);
    try zw.finish();
}
var zr = try archive::zip_from_bytes(zip_bw.as_bytes());
try zr.extract_to("zip_out");
```

---

## 9. Cross-Platform & Performance Targets

- **Cross-platform**: Works identically on Windows and Linux. Archive entry paths always use `/`
  on the wire; `validate_archive_path` rejects `\` and Windows drive/UNC prefixes on every OS so
  malicious archives are caught portably before touching the filesystem. File permissions (`mode`)
  apply on POSIX where supported and remain safe no-ops on Windows.
- **Performance targets & measured results (Release `--release --opt-level=2`, Windows x64, `std::time::Instant`)**:

| Workload | Target (Release `-O2`) | Measured (Release `-O2`) |
| --- | --- | --- |
| `hash::crc32` (64 KiB buffer x 4,096 = 256 MiB, slicing-by-8) | >= 1,000 MiB/s | **2,235.2 MiB/s** (256 MiB in 114.5 ms) |
| `tar` write + read round-trip (64 KiB x 512 = 32 MiB, in-memory) | >= 250 MiB/s | **1,748.8 MiB/s** (32 MiB in 18.3 ms) |
| `zip` Stored write + read + CRC-32 verify (64 KiB x 512 = 32 MiB) | >= 250 MiB/s | **348.7 MiB/s** (32 MiB in 91.8 ms) |
| `zip` Deflate (level 6) write + read + CRC-32 verify (64 KiB x 256 = 16 MiB) | >= 50 MiB/s | **157.9 MiB/s** (16 MiB in 101.3 ms) |
