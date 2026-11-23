# Standard-library implementation plan and portable contracts

The compiler is ready for a small standard-library foundation alongside remaining M2 work. Start with ordinary Crux modules, public error types and allocation-free text support, then one real filesystem operation. Library code must exercise the existing frontend, ownership rules, results, imports and target selection; it must not acquire a second semantic implementation. Collections need additional generic/type infrastructure. Full v0 completion is not a prerequisite for beginning these smaller modules.

No filesystem API/backend is implemented yet. This document settles the first operation's intended contract before its implementation; it is not a support or conformance claim. The target-selection checkpoint alone does not complete the platform milestone.

## Packaging and layers

Use one source package exposed through dependency alias `std`. Initially consume it through the existing explicit local dependency/source-plan mechanism. Automatic installed sysroot discovery is separate work; import resolution must not download or discover undeclared dependencies. Package-internal logical module names follow the existing package resolver, while consumers use public `std::...` paths.

Allocation-free definitions must check without allocating/OS modules or an allocator being present. Keep text/view types and error values separate from native filesystem code. Public paths remain `std::string`, `std::io`, `std::fs`, `std::path` and `std::collection`; no new `core`/`alloc` public roots. Imports do not re-export other modules' declarations.

Initial order (user follow-up prioritizes strings and encoding before filesystem work):

1. Immutable static UTF-8 literals and safe text/view representation. Literal creation must not allocate. General borrowed views require explicit provenance support before they can refer to caller-owned buffers; no forged pointers or relaxed borrowed-aggregate rules. Distinguish byte access, Unicode-scalar iteration and checked scalar-boundary slicing. Add owned `String` with explicit copying/conversion and checked UTF-8 construction before filesystem integration; do not couple its public representation to one OS path API. Preserve the existing allocator/panic policy. Grapheme segmentation, normalization and locale behavior remain later library capabilities.
2. Ordinary Crux `std::io` error types, with public semantic categories and preserved native identity.
3. `std::fs::file_size_utf8`, with a shared public wrapper/policy, narrow native metadata adapters, conditional backend imports, conformance tests and opt-in controlled fault injection.
4. Owned text/collections and full `Path`, then byte reads using one shared read loop. Broaden only after the required compiler foundations exist.

## Portable I/O errors

Landed (R6a.2a, r6a-os-interop.md D843): `std::io::Error { pub kind: ErrorKind, pub code: i32 }`; the native
domain is the target's (errno / Win32), code 0 = std's own failure. The model below is the fuller target.

The initial public model is a copyable ordinary value:

```c
pub enum IoErrorKind {
    NotFound, PermissionDenied, AlreadyExists, Unsupported,
    InvalidInput, NotADirectory, NameTooLong, Busy, Interrupted, Other,
}

pub enum NativeErrorDomain { None, PosixErrno, Win32 }

pub struct IoError {
    pub kind: IoErrorKind;
    pub native_domain: NativeErrorDomain;
    pub native_code: u32;
}
```

Categories describe semantics, not portable numeric discriminants or identical native messages. Native-origin failures retain their domain and exact code, including unrecognized failures mapped to `Other`. Library validation/policy failures use domain `None`, code zero. A successful operation never returns an error value with a success native code masquerading as failure. Error values do not own an open handle or allocate a formatted message.

Native mappings belong to each backend and use that platform's named constants, rather than assuming errno numbers match. Map definite missing-path errors to `NotFound`, denied access to `PermissionDenied`, existing destinations to `AlreadyExists`, explicit unsupported operations to `Unsupported`, and classified path/length/interruption/busy cases to their matching category. Preserve unknown errors as `Other`. In particular, Windows sharing/lock failures are `Busy`, not misleading permission failures. Kernel/native resource failures retain their native errors; Crux's own allocator failures retain the existing panic policy.

Each implemented operation must publish and test its exact mapping table. This initial value model does not settle a future multi-error cleanup representation: operations that acquire closeable resources must define primary/secondary failure precedence before implementation, and must not silently discard a cleanup failure after apparent success.

## First filesystem operation: file_size_utf8

Intended public signature:

```c
pub fn file_size_utf8(path: StringView): u64 fails IoError;
```

The explicit `_utf8` suffix describes an initial path subset; it does not pretend to implement full native `Path`. Inputs are valid UTF-8 relative or absolute paths, nonempty and without NUL. Relative paths use the process working directory at the native query. Do not normalize, canonicalize, expand environment variables, create a file or convert file contents as text. Native filename rules and path limits still apply. POSIX filenames not representable as UTF-8 remain outside this API; Windows conversion must be lossless and reject invalid input.

Success returns the observed logical byte size of a regular filesystem file as `u64`. Empty files return zero; binary contents and sparse allocation do not alter the byte-size meaning. No data read, contents validation or read-permission proof is implied. Final symbolic links/reparse points, directories and special file kinds are unsupported and return `Unsupported`, never a successful fabricated size. Intermediate links follow native path resolution. The API is not a sandbox and does not promise race-free path confinement.

The operation queries metadata once. The file may change, disappear or be replaced before/after the query; the returned size is an observation, not a stable identity, a subsequent-read guarantee or an atomic contents snapshot. Expected native failures return `IoError`. An unrepresentable/invalid native size must fail, not wrap. Validation and unsupported-kind failures have no native failure code; native query failures retain their actual codes.

Ownership of the supplied view remains with the caller. Temporary path-conversion storage, if required, is released on every ordinary success/error return. This metadata adapter should not acquire a file handle, so no close-failure precedence is needed for this first operation. Crux allocation failure still panics according to the existing policy; it is not reclassified as an expected I/O error. The query does not deliberately mutate file data, permissions or the working directory; native lookup/remote filesystem side effects are outside that guarantee.

Candidate native primitives are Windows `GetFileAttributesExW` and POSIX `lstat`, preserving final-link classification. Windows documents that the query returns a symbolic link's own attributes, and native failure details come from `GetLastError`. [Windows API contract](https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-getfileattributesexw).

Linux `lstat` reports the final link itself, while normal path prefixes still resolve through native lookup. The native status record provides file kind and logical byte size. [Linux syscall contract](https://man7.org/linux/man-pages/man2/stat.2.html), [native size fields](https://man7.org/linux/man-pages/man3/stat.3type.html).

## Conformance gate for the first operation

Use one behavioral suite calling the public Crux API against every claimed backend, at O0/O2. Fixtures include known binary bytes, empty and larger files, relative/absolute/Unicode paths, missing files, invalid NUL/empty inputs, directories, final links, intermediate links and documented special-file cases. Check returned sizes/categories/native domains and codes, unchanged contents and working directory, and repeated success/error resource accounting. Metadata testing does not claim short-read coverage because no bytes are read.

Test native error translation independently with named native codes, then exercise the same translations through the public API using an explicit test-only injected native-query seam. Cover controlled access denial, busy/unsupported/unknown errors, invalid size and cleanup of temporary conversion storage on ordinary failures. Production operation must not change behavior based on ambient fault-injection environment variables. Real platform fixtures supplement injection; neither fixture-only cross checks nor injected adapters certify a native backend. Environment-specific omissions must report their exact reason.

Windows x64 and Linux x64 are the first runtime targets. macOS/ARM64 remain unsupported until their native and applicable platform-specific suite passes on those platforms. POSIX family membership alone does not certify a backend.

## Contract required before byte-read implementation

`std::fs::read` will return file bytes without text conversion; empty input returns an empty array. One shared high-level loop must handle short native reads, checked lengths/growth, EOF, interruption policy and mid-operation errors. Native adapters provide operations/results and translate native errors; no runtime vtable is required solely for testing.

After a read error, discard partially accumulated output and return the documented error. Never turn a failed read into successful truncated contents. Ordinary success/error returns release internally owned buffers and file handles. Preserve allocator panic policy. State supported file kinds and whether growth/truncation is followed or bounded; do not imply an atomic snapshot or trust an initial size as a complete-read guarantee.

Before code is written, settle resource-acquisition/close behavior, read-error versus cleanup-error precedence, and representation of secondary cleanup details. Add shared public-API tests for binary/empty/larger contents, injected short reads, interrupted reads, mid-read failure, close failure, partial-output disposal, concurrent-change expectations and resource release. Platform-specific path, permissions, sharing and link differences need explicit expectations. Unsupported operations must return an error, never succeed as no-ops.
