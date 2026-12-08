# OS and files: `std::env`, `std::path`, `std::fs`

The process's surroundings: its arguments, environment and working directory (`std::env`), paths as
bytes with Windows and POSIX rules (`std::path`), and files and directories (`std::fs`). Every call that
reaches the operating system fails with an `io::Error` ([chapter 20](20-io.md)) whose kind reads as
text (`not found`, `permission denied`, ..). Input the OS would misread is refused before the call, as
`invalid_input`: a NUL byte inside a path or variable name, and on Windows path bytes that are not
WTF-8 (the OS would see U+FFFD there, so two different paths would name one file). The last section
covers standard output next to C code.

## Arguments, environment, current directory: `std::env`

`env::args()` returns the command-line arguments, the program name first, as an
`ArrayList<ffi::OsString>`. `env::var_os(name)` returns a variable's value or `null` when it is unset
(`var` is a keyword); set but empty is an empty `OsString`. `env::current_dir()` returns the working
directory. Both fail with an `io::Error`; a NUL byte in a name is `invalid_input`. A name with `=` past
its first byte names no variable and is always unset (C `getenv("A=B")` would find part of variable
`A`).

```crux run expect-exit=0
module io::environment;

import std::env;
import std::ffi::OsString;

fn main(): i32 {
    let args = env::args();
    if (args.len() == 0) {
        return 1;
    }
    match env::var_os("CRUX_MANUAL_SURELY_UNSET") {
        ok(value) => {
            if let v = move value {
                return 2;
            }
        },
        err(e) => {
            return 3;
        },
    }
    match env::current_dir() {
        ok(dir) => {
            if (dir.is_empty()) {
                return 4;
            }
            return 0;
        },
        err(e) => {
            return 5;
        },
    }
}
```

An `OsString` keeps what the operating system gave, byte for byte: raw bytes on Linux and macOS, WTF-8
on Windows (UTF-8, plus a three-byte form for an unpaired UTF-16 surrogate), so nothing is lost or
replaced. `as_bytes()` gives the bytes; `to_str()` gives a `StringView` only when they are well-formed
UTF-8 and fails with the first bad sequence otherwise; `to_string_lossy()` copies with U+FFFD for each bad
sequence.

On Windows std splits the command line (`GetCommandLineW`) itself with the rules of shell32
`CommandLineToArgvW`: spaces and tabs separate arguments outside double quotes; `2n` backslashes before a
quote give `n` backslashes, `2n + 1` give `n` and a literal quote; other backslashes are literal. On Linux
and macOS the arguments are `argv` as the program received it; the startup code keeps it only for programs
that import `std::env`, so others pay nothing.

## Paths: `std::path`

A `PathView` borrows path bytes; a `Path` owns them (an `OsString` inside). Build a view from text,
`PathView.new("src/main.cx")` (or `.posix(..)` / `.windows(..)` for a fixed style), from OS bytes,
`PathView.from_bytes(os_string.as_bytes())`, or from a `Path`, `path.view()`. Each borrows its input; no
copy. Functions that take a path (`join`, `push`, `fs::read_file`, `File.open`, ..) accept any
`PathLike`: a `StringView`, `PathView` or `Path`, or a reference to one, so `dir.join("lib.cx")`,
`fs::exists("out")` and `fs::exists(&path)` need no wrapper. Everything in `std::path` is lexical: no call reaches the file system.

The rules follow Rust's `std::path`. `next_component` walks prefix, root, a leading `.`, then names and
`..` (repeated separators and inner `.` skipped); `parent()`, `file_name()`, `extension()` and
`file_stem()` return `null` when there is none; `join` / `push` replace the path when the other one is
absolute. `normalize()` drops `.`, removes `name/..` pairs and writes the style's own separator; it does
not look at symlinks, so `a/link/..` may name another place than `a`.

```crux run expect-exit=0
module io::paths;

import std::path::Path;
import std::path::PathView;

fn main(): i32 {
    let p = PathView.posix("src/fmt/main.cx");
    if let ext = p.extension() {
        if (ext.len() != 2) {
            return 1;
        }
    }
    if let parent = p.parent() {
        let joined = parent.join("lib.cx");
        if (joined.len() != 14) { // src/fmt/lib.cx
            return 2;
        }
    }
    let n = PathView.posix("a/./b/../c/").normalize();
    if (n.len() != 3) { // a/c
        return 3;
    }
    let w = PathView.windows("C:\\work\\x.txt");
    if (!w.is_absolute() || PathView.windows("\\work").is_absolute()) {
        return 4;
    }
    return 0;
}
```

A path's style is the target's (`/` on Linux and macOS; `\` and `/` on Windows) unless built with
`PathView.posix`, `PathView.windows` or `PathView.with_style`. Windows paths know the drive (`C:`), UNC
(`\\server\share`), device (`\\.\name`) and verbatim (`\\?\..`) prefixes; in a verbatim path only `\`
separates and `.` / `..` are plain names. `C:a` and `\a` are relative on Windows (they depend on the
current drive or directory).

## Files: `std::fs`

`File.open(path)` opens for reading, `File.create(path)` creates or truncates for writing, and
`File.open_with(path, &options)` takes an `OpenOptions` (`read`, `write`, `append`, `truncate`, `create`,
`create_new`). A `File` is an `io::Read` and `io::Write`; the handle closes when the `File` is dropped.
Whole-file helpers: `fs::read_file(path, allocator)` reads to end of file into an `ArrayList<u8>`,
`fs::write_file(path, bytes)`, `fs::write_atomic(path, bytes)`, `fs::write_atomic_durable(path, bytes)`,
and `fs::remove_file(path)`.

```crux run expect-exit=0
module io::files;

import std::fs;
import std::io;
import std::memory::AllocRef;
import std::path::PathView;

fn run(): i32 fails io::Error {
    let path = PathView.new("manual-fs-demo.txt");
    try fs::write_atomic(path, "old".bytes());
    try fs::write_atomic(path, "new text".bytes());
    let data = try fs::read_file(path, AllocRef.heap());
    try fs::remove_file(path);
    match (fs::read_file(path, AllocRef.heap())) {
        ok(gone) => {
            return ok(1);
        },
        err(e) => {
            match (e.kind) {
                .not_found => {},
                _ => {
                    return ok(2);
                },
            }
        },
    }
    if (data.len() != 8) {
        return ok(3);
    }
    return ok(0);
}

fn main(): i32 {
    match run() {
        ok(code) => {
            return code;
        },
        err(e) => {
            return 10;
        },
    }
}
```

`write_atomic` writes a new file beside the target (`.<name>.<random>.tmp`, created exclusively so an
existing file or symlink of that name is never followed), then renames it over the target, so a reader
sees the old or the new content, never a mix; on any failure the temporary file is removed and the old
file stays. It does not flush to disk: after a power cut the new content may be missing, never half
written. When crash durability is required, use `fs::write_atomic_durable(path, bytes)`, which
flushes the temporary file via `File.sync_all()`, renames it over the target (with write-through on
Windows), and calls `fs::sync_dir` on the parent directory (on POSIX, `open(O_DIRECTORY)` +
`fsync(2)`; on Windows, validates that the directory exists and is a directory). When a file is already there, the new one gets its permissions before any byte is written,
through the open handle (best effort: a file system that refuses the change keeps the defaults):
POSIX mode bits 0777 (a private 0600 file stays 0600, a script keeps +x;
setuid / setgid / sticky are dropped), Windows hidden / system / archive / not-indexed attributes. Not
carried over: owner and group, a Windows ACL set on the file itself (the new file inherits the
directory's), and read-only (a read-only file cannot be replaced: `permission_denied`). `write_file` is
not atomic.

A NUL byte inside a path fails `invalid_input` before any OS call (the OS would read a shorter path). On
Windows a path of 248 bytes or more is passed in the verbatim `\\?\` form (an absolute one after
`normalize`, a relative one after `GetFullPathNameW`), so long paths work without the process-wide
long-path setting. Handles are never inherited by child
processes. File errors carry the kinds `not_found`, `already_exists`, `permission_denied`,
`is_a_directory`, `not_a_directory`, `directory_not_empty`, `storage_full`, `read_only_filesystem`,
`invalid_filename`, `busy` and `device_error` (the device failed a read or write), plus the OS number in
`code`.

## Directories and metadata

`fs::metadata(path)` gives a `Metadata`: `kind` (`file`, `directory`, `symlink`, `other`), `size` and the
raw modification time (`modified_sec` / `modified_nsec` since the Unix epoch). It follows symlinks;
`fs::symlink_metadata` describes a link itself (on Windows junctions count as symlinks too).
`fs::exists(path)` is false only for `not_found`; any other failure stays an error, so "cannot tell" never
reads as "missing". Its answer can be stale by the time you act on it: to create a file only when it is
missing, open it with `create_new`.

`fs::create_dir` makes one directory; `fs::create_dir_all` makes every missing parent too and succeeds
when the directory is already there, also when another process creates it at the same moment.
`fs::remove_dir` removes an empty directory. `fs::read_dir(path)` returns an `ArrayList<DirEntry>`
(`name` as an `OsString`, `kind` not following symlinks), without `.` and `..`, in the order the OS gives.

```crux run expect-exit=0
module io::dirs;

import std::fs;
import std::io;
import std::path::PathView;

fn run(): i32 fails io::Error {
    let top = PathView.new("manual-dirs-demo");
    let deep = PathView.new("manual-dirs-demo/a/b");
    try fs::create_dir_all(deep);
    try fs::create_dir_all(deep); // already there: fine
    try fs::write_file("manual-dirs-demo/a/note.txt", "hi".bytes());
    let info = try fs::metadata("manual-dirs-demo/a/note.txt");
    if (!info.is_file() || info.size != 2) {
        return ok(1);
    }
    let entries = try fs::read_dir("manual-dirs-demo/a");
    if (entries.len() != 2) {
        return ok(2);
    }
    try fs::remove_file("manual-dirs-demo/a/note.txt");
    try fs::remove_dir(deep);
    try fs::remove_dir("manual-dirs-demo/a");
    try fs::remove_dir(top);
    if (try fs::exists(top)) {
        return ok(3);
    }
    return ok(0);
}

fn main(): i32 {
    match run() {
        ok(code) => {
            return code;
        },
        err(e) => {
            return 10;
        },
    }
}
```

`fs::canonical(path)` is the absolute path with every symlink and junction resolved (realpath /
`GetFinalPathNameByHandleW`); the path must exist. Windows answers in verbatim form (`\\?\C:\..`); std
drops the prefix when the plain form names the same file (D849: drive or UNC path under 260 bytes, no
reserved device name like `CON` or `nul.txt`, no name ending in `.` or a space), else keeps it. The
answer describes the moment of the call; it is no access check, since a symlink can change right after.
`fs::absolute(path)` only joins to the current directory, without resolving symlinks (Windows:
`GetFullPathNameW`, which also folds `..`; POSIX keeps `..`, Rust's rule).

Not yet: child processes.

## Waiting on OS objects: `std::os`

`os::WaitHandle` owns one waitable OS object: a Win32 `HANDLE` (event, waitable timer, process,
thread, a swapchain's frame-latency object) or a POSIX file descriptor (eventfd, pipe, timerfd,
socket). `unsafe WaitHandle.from_raw(raw)` takes ownership of a handle C code made (`usize` on
Windows, the `i32` descriptor on POSIX); `as_raw()` lends it back. `wait(timeout)` blocks until the
object is signalled (a descriptor: ready to read) or the timeout runs out, and says which as a
`WaitResult`; `wait_forever()` has no timeout. Timeouts round up to whole milliseconds. Dropping the
handle closes it.

```crux run expect-exit=0
module os::wait;

import std::os::WaitHandle;
import std::os::WaitResult;
import std::time::Duration;

@target::os("windows")
extern C fn CreateEventW(attributes: c_size, manual: c_int, initial: c_int, name: c_size): c_size;
@target::os("linux")
extern C fn eventfd(initial: c_uint, flags: c_int): c_int;

// A fresh, unsignalled event; the handle owns it.
@target::os("windows")
fn new_event(): WaitHandle {
    unsafe {
        return WaitHandle.from_raw(CreateEventW(0, 1, 0, 0));
    }
}

@target::os("linux")
fn new_event(): WaitHandle {
    unsafe {
        return WaitHandle.from_raw(eventfd(0, 0));
    }
}

fn main(): i32 {
    let event = new_event();
    match event.wait(Duration.from_millis(10)) {
        ok(result) => {
            if (result == WaitResult.timeout) {
                return 0;
            }
            return 1;
        },
        err(e) => {
            return 2;
        },
    }
}
```

## Standard output next to C code

`print` / `println` collect output in one 8 KiB buffer when standard output is a file or a pipe
([chapter 20](20-io.md)): a reader of the pipe gets it in 8 KiB blocks, not line by line, until the
program flushes or ends. C's `printf` / `putchar` in the same program keep their own, separate buffer,
so the order between the two is not kept. Flush at each hand-off: `io::stdout().flush()` before C code
prints, C `fflush(stdout)` before Crux prints again. A hard crash (killed, aborted, a fault outside a
panic) loses whatever is still in either buffer; a panic, `process::exit` and the end of `main` write
the Crux buffer out first.

```crux run expect-output
module os::handoff;

import std::io;

fn main() fails io::Error {
    try io::print("before the C call, ");
    var out = io::stdout();
    try out.flush(); // C code may print from here on
    try io::println("after it");
    return ok();
}
```

```output
before the C call, after it
```
