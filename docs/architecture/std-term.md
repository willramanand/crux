# std::term Design (G4.1)

Scope: `stdlib/std/term.cx` facade and leaves `stdlib/std/term/{ansi,style,tty,sys_win32,sys_posix}.cx`.
Follows Clynx stdlib idioms (`fails`/`try`, RAII `drop fn` guards, `ref struct` borrows, `<ref T: Text>`
string parameters, `std::io::Write` zero-alloc streaming, `Eq` + `fmt::Describe`, and pay-for-what-you-use
module layering so pure ANSI/style callers pay zero OS or environment linkage).

---

## 1. Module Structure & Pay-For-What-You-Use

```
stdlib/std/term.cx              # facade: re-exports public types and functions from ansi, style, tty (Layer: os)
stdlib/std/term/ansi.cx         # pure ANSI/VT SGR & CSI constants and zero-alloc io::Write writers (Layer: core)
stdlib/std/term/style.cx        # Color, Style, StyledText, write_styled, to_string (Layer: coll)
stdlib/std/term/tty.cx          # Stream, TermSize, is_terminal, size, enable_virtual_terminal, RawModeGuard, should_color (Layer: os)
stdlib/std/term/sys_win32.cx    # @target::os("windows") Win32 console FFI (GetFileType, GetConsoleMode, SetConsoleMode, GetConsoleScreenBufferInfo)
stdlib/std/term/sys_posix.cx    # @target::family("posix") POSIX FFI (isatty, ioctl(TIOCGWINSZ), tcgetattr, cfmakeraw, tcsetattr) + TermiosLayout
```

### Linkage Isolation
- `std::term::ansi` is `Layer: core`: zero heap allocation, zero `std::env`, zero OS console/TTY FFI.
- `std::term::style` is `Layer: coll`: only depends on `std::term::ansi`, `std::io`, `std::ops`, `std::slice`,
  `std::string`, and `std::collection` (only when `to_string` is called). A program formatting ANSI styles
  into an `io::Write` sink pays zero `std::env` or terminal syscall linkage.
- `std::term::tty` imports `sys_win32` only behind `@target::os("windows")` and `sys_posix` only behind
  `@target::family("posix")`, plus `std::env` for `should_color`.

---

## 2. Terminal Detection & Dimensions (`Stream`, `TermSize`)

```crux
pub enum Stream impl ops::Eq, fmt::Describe {
    stdin,
    stdout,
    stderr,
}

pub struct TermSize impl ops::Eq {
    pub cols: u16;
    pub rows: u16;
}

pub fn is_terminal(stream: Stream): bool
@target::family("posix")
pub fn is_terminal_fd(fd: i32): bool
@target::os("windows")
pub fn is_terminal_handle(handle: usize): bool

pub fn size(): TermSize?
pub fn size_of(stream: Stream): TermSize?
@target::family("posix")
pub fn size_of_fd(fd: i32): TermSize?
```

### Platform Semantics
- **Windows (`sys_win32`)**:
  - Resolves `STD_INPUT_HANDLE` (`-10`), `STD_OUTPUT_HANDLE` (`-11`), or `STD_ERROR_HANDLE` (`-12`) via `GetStdHandle`.
  - Rejects `0` (`NULL`) and `INVALID_HANDLE_VALUE` (`~0 as usize`).
  - Checks **both** `GetFileType(handle) == FILE_TYPE_CHAR` (`2`) **and** `GetConsoleMode(handle, &mode) != 0`.
    Checking `GetFileType == FILE_TYPE_CHAR` excludes pipes/files early, and `GetConsoleMode` excludes `NUL`
    (which is `FILE_TYPE_CHAR` but not a console).
  - `size_of(stream)` calls `GetConsoleScreenBufferInfo(handle, &csbi)` (`sizeof = 22`, `srWindow` at offset `10`:
    `Left`, `Top`, `Right`, `Bottom` as `i16`). Computes:
    `cols = (srWindow.Right - srWindow.Left + 1) as u16`,
    `rows = (srWindow.Bottom - srWindow.Top + 1) as u16`,
    returning `null` if the handle is not a console screen buffer (including `stdin`) or if dimensions are `<= 0`.
- **POSIX (`sys_posix`, Linux + macOS)**:
  - Maps `Stream` to fd `0`, `1`, `2`.
  - `is_terminal` / `is_terminal_fd` returns `fd >= 0 && isatty(fd) == 1`.
  - `size_of` / `size_of_fd` invokes variadic `ioctl(fd, TIOCGWINSZ, &winsize)` (retrying `EINTR`), where:
    - Linux (`x86_64`, `aarch64`): `TIOCGWINSZ = 0x5413`.
    - macOS (`x86_64`, `aarch64`): `TIOCGWINSZ = 0x40087468` (`_IOR('t', 104, struct winsize)`).
    - `struct winsize` (`8` bytes): `ws_row: u16` @ `0`, `ws_col: u16` @ `2`, `ws_xpixel: u16` @ `4`, `ws_ypixel: u16` @ `6`.
    - Returns `null` on failure or if `cols == 0 || rows == 0`.
- **`size()` fallback**: queries `Stream.stdout`, then `Stream.stderr`, and on POSIX also `Stream.stdin`, returning
  the first non-`null` `TermSize`.

---

## 3. Virtual Terminal Enable & RAII `RawModeGuard`

### 3.1 `enable_virtual_terminal`

```crux
pub fn enable_virtual_terminal() fails io::Error
pub fn enable_virtual_terminal_for(stream: Stream): bool fails io::Error
```

- **Windows**:
  - `enable_virtual_terminal_for(stream)` returns `ok(false)` if `!is_terminal(stream)` (safe no-op for pipes/files).
  - For `.stdout` / `.stderr`: reads current mode via `GetConsoleMode`, enables `ENABLE_VIRTUAL_TERMINAL_PROCESSING` (`0x0004`) via `SetConsoleMode`, and returns `ok(true)`.
  - For `.stdin`: reads current mode via `GetConsoleMode`, enables `ENABLE_VIRTUAL_TERMINAL_INPUT` (`0x0200`) via `SetConsoleMode`, and returns `ok(true)`.
  - `enable_virtual_terminal()` enables VT output on `.stdout` and `.stderr` and VT input on `.stdin` whenever each is a console (no-op on redirected/piped streams).
- **POSIX**:
  - `enable_virtual_terminal()` is a no-op returning `ok()`.
  - `enable_virtual_terminal_for(stream)` returns `ok(is_terminal(stream))`.

### 3.2 `RawModeGuard` (RAII `drop fn` + explicit `restore`)

```crux
pub struct RawModeGuard {
    active: bool;
    state: sys::RawState;
}

pub fn RawModeGuard.enter(): Self fails io::Error
@target::family("posix")
pub fn RawModeGuard.enter_fd(fd: i32): Self fails io::Error
@target::os("windows")
pub fn RawModeGuard.enter_handle(handle: usize): Self fails io::Error

pub fn RawModeGuard.is_active(self: &Self): bool
pub fn RawModeGuard.restore(self: Self) fails io::Error
drop fn RawModeGuard(self: &mut Self)

pub fn enable_raw_mode(): RawModeGuard fails io::Error
```

- **Guarantee**: `drop fn RawModeGuard` checks `self.active`; if still active, it sets `self.active = false` and restores the saved `termios` (`tcsetattr(fd, TCSAFLUSH, &orig)`) or Win32 console mode (`SetConsoleMode(handle, orig_mode)`). Early `return` or `try` error propagation automatically restores the terminal.
- **Explicit fallible restore**: `guard.restore()` consumes `self`, sets `active = false` before calling the OS restore (so `drop fn` never double-restores on error), and surfaces any OS error as `io::Error`.
- **Non-TTY failure**: Entering raw mode on a non-terminal stream (pipe, file, `NUL`) fails immediately with `io::Error { kind: ErrorKind.invalid_input, ... }` without mutating anything.
- **Windows raw mode**: Saves original `stdin` console mode via `GetConsoleMode`; clears `ENABLE_PROCESSED_INPUT` (`0x0001`), `ENABLE_LINE_INPUT` (`0x0002`), and `ENABLE_ECHO_INPUT` (`0x0004`); sets `ENABLE_VIRTUAL_TERMINAL_INPUT` (`0x0200`) via `SetConsoleMode`.
- **POSIX raw mode**:
  - Saves original `struct termios` via `tcgetattr(fd, &orig)`.
  - Copies `orig` to `raw`, transforms `raw` (via `cfmakeraw` / `TermiosLayout` flag transform: clears `IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR | ICRNL | IXON`, clears `OPOST`, clears `ECHO | ECHONL | ICANON | ISIG | IEXTEN`, sets `CS8` without parity, sets `c_cc[VMIN] = 1`, `c_cc[VTIME] = 0`), and applies via `tcsetattr(fd, TCSAFLUSH, &raw)` (`TCSAFLUSH = 2` on both Linux and macOS, retrying `EINTR`).

### 3.3 POSIX `struct termios` ABI Layout

`TermiosBuf` is an `@layout::align(8)` 80-byte buffer (`u8[80]`), large enough and suitably aligned for both 64-bit Linux and 64-bit macOS:

| Target | `sizeof(termios)` | `tcflag_t` / `speed_t` | `c_iflag`, `c_oflag`, `c_cflag`, `c_lflag` | `c_line` | `c_cc` (`NCCS`) | `VMIN` / `VTIME` |
| --- | --- | --- | --- | --- | --- | --- |
| Linux `x86_64` (glibc) | `60` bytes | `u32` (4 B) | offsets `0, 4, 8, 12` | offset `16` (1 B) | offset `17` (`32` B) | `6` / `5` |
| Linux `aarch64` (glibc) | `60` bytes | `u32` (4 B) | offsets `0, 4, 8, 12` | offset `16` (1 B) | offset `17` (`32` B) | `6` / `5` |
| macOS `aarch64` / `x86_64` | `72` bytes | `u64` (8 B) | offsets `0, 8, 16, 24` | none | offset `32` (`20` B) | `16` / `17` |

Flag values also differ between Linux and macOS (for example `IXON` is `0x0400` on Linux vs `0x0200` on macOS; `ICANON` is `0x0002` on Linux vs `0x0100` on macOS; `ISIG` is `0x0001` on Linux vs `0x0080` on macOS; `IEXTEN` is `0x8000` on Linux vs `0x0400` on macOS; `ECHONL` is `0x0040` on Linux vs `0x0010` on macOS). `sys_posix` models both `TermiosLayout` tables explicitly (tested directly in unit tests) and uses libc `cfmakeraw` on live TTYs.

---

## 4. ANSI/VT Sequences, Colors, & Styles

### 4.1 `std::term::ansi`

Zero-alloc CSI/SGR helpers onto any `<ref W: io::Write>`:
- Constants: `ESC` (`0x1B`), `RESET` (`"\x1b[0m"`), `CLEAR_SCREEN` (`"\x1b[2J"`), `CLEAR_LINE` (`"\x1b[2K"`),
  `CLEAR_TO_EOL` (`"\x1b[0K"`), `CLEAR_TO_EOS` (`"\x1b[0J"`), `CURSOR_HIDE` (`"\x1b[?25l"`),
  `CURSOR_SHOW` (`"\x1b[?25h"`), `CURSOR_HOME` (`"\x1b[H"`), `ALT_SCREEN_ENTER` (`"\x1b[?1049h"`),
  `ALT_SCREEN_LEAVE` (`"\x1b[?1049l"`).
- Writers: `write_reset`, `write_cursor_to(w, col, row)` (1-based `\x1b[<row>;<col>H`),
  `write_cursor_up`, `write_cursor_down`, `write_cursor_right`, `write_cursor_left`,
  `write_clear_screen`, `write_clear_line`, `write_hide_cursor`, `write_show_cursor`, `write_alt_screen`.

### 4.2 `Color`, `Style`, `StyledText`

```crux
pub enum Color impl ops::Eq {
    black,
    red,
    green,
    yellow,
    blue,
    magenta,
    cyan,
    white,
    bright_black,
    bright_red,
    bright_green,
    bright_yellow,
    bright_blue,
    bright_magenta,
    bright_cyan,
    bright_white,
    indexed { pub index: u8 },
    rgb { pub r: u8, pub g: u8, pub b: u8 },
}

pub fn Color.from_index(index: u8): Color
pub fn Color.from_rgb(r: u8, g: u8, b: u8): Color

pub struct Style impl ops::Eq {
    pub fg_color: Color?;
    pub bg_color: Color?;
    pub is_bold: bool;
    pub is_dim: bool;
    pub is_italic: bool;
    pub is_underline: bool;
    pub is_blink: bool;
    pub is_reverse: bool;
    pub is_strikethrough: bool;
}

pub fn Style.new(): Self
pub fn Style.fg(self: Self, color: Color): Self
pub fn Style.bg(self: Self, color: Color): Self
pub fn Style.bold(self: Self): Self
pub fn Style.dim(self: Self): Self
pub fn Style.italic(self: Self): Self
pub fn Style.underline(self: Self): Self
pub fn Style.blink(self: Self): Self
pub fn Style.reverse(self: Self): Self
pub fn Style.strikethrough(self: Self): Self
pub fn Style.reset(self: Self): Self
pub fn Style.is_empty(self: &Self): bool

pub fn Style.prefix_to(self: &Self, dst: SliceMut<u8>): usize?
pub fn Style.write_prefix<ref W: io::Write>(self: &Self, w: &mut W) fails io::Error
pub fn Style.write_suffix<ref W: io::Write>(self: &Self, w: &mut W) fails io::Error
pub fn Style.write_styled<ref W: io::Write>(self: &Self, w: &mut W, text: StringView) fails io::Error
pub fn Style.write_styled_text<ref W: io::Write, ref T: Text>(self: &Self, w: &mut W, text: T) fails io::Error
pub fn Style.to_string<ref T: Text>(self: &Self, text: T): String
pub fn Style.paint(self: &Self, text: StringView): StyledText from text

pub ref struct StyledText {
    pub style: Style;
    pub text: StringView;
}

pub fn StyledText.new(style: Style, text: StringView): Self from text
pub fn StyledText.write_to<ref W: io::Write>(self: &Self, w: &mut W) fails io::Error
pub fn StyledText.write_to_if_colored<ref W: io::Write>(self: &Self, w: &mut W, colored: bool) fails io::Error
pub fn StyledText.to_string(self: &Self): String
```

- **Zero-alloc writer path**: `Style.write_styled` encodes the SGR prefix (`\x1b[...m`) directly into a
  64-byte stack buffer using inline ASCII decimal encoding. When `prefix_len + text.len() + 4 <= 256`,
  it combines prefix, text, and `\x1b[0m` into a single 256-byte stack buffer so unbuffered `Stdout`
  takes a single OS write; for larger payloads it writes prefix, `text.bytes()`, and `"\x1b[0m"` directly
  with zero heap allocations. Empty styles emit `text.bytes()` directly without escapes.

### 4.3 `should_color(Stream)`

```crux
pub fn should_color(stream: Stream): bool
pub fn should_color_with(
    no_color: StringView?,
    force_color: StringView?,
    term_env: StringView?,
    is_tty: bool
): bool
```

Precedence (matching `no-color.org` and `force-color.org`):
1. `NO_COLOR` present and non-empty -> `false` (overrides `FORCE_COLOR`).
2. `FORCE_COLOR` present, non-empty, and `!= "0"` -> `true`.
3. `TERM` equals `"dumb"` -> `false`.
4. Otherwise `is_terminal(stream)`.

---

## 5. Easy Default Path

```crux
import std::io;
import std::term;
import std::term::Color;
import std::term::Stream;
import std::term::Style;

fn run() fails io::Error {
    try term::enable_virtual_terminal();
    var out = io::stdout();
    let ok_style = Style.new().fg(.green).bold();
    if (term::should_color(.stdout)) {
        try ok_style.write_styled(&mut out, "ready");
    } else {
        try out.write_str("ready");
    }
    try out.write_str("\n");

    if (term::is_terminal(.stdin)) {
        let _raw = try term::enable_raw_mode();
        if let sz = term::size() {
            try io::println($"terminal {sz.cols}x{sz.rows}");
        }
        // _raw restores the original console / termios mode on drop (even on early return or try error)
    }
    return ok();
}
```

---

## 6. Cross-Platform & Performance Targets

- **Cross-platform**: Tested on Windows x64 and Linux x64 (WSL), and compile-checked for `macos-arm64` (`--target macos-arm64 --emit-obj`).
- **Performance target & measured results (Release `--release --opt-level=2`, Windows x64, `std::time::Instant`)**:

| Workload | Target (Release `-O2`) | Measured (Release `-O2`) |
| --- | --- | --- |
| `Style.write_styled` (RGB + bold + bg, 24-byte label x 1,000,000 into copying `io::Write` sink; 62.0 MB) | >= 200 MiB/s | **1,611.5 MiB/s** (36.7 ms) |
| `Style.write_styled` (RGB + bold + bg, 24-byte label x 1,000,000 into `io::buffered::ByteWriter`; 62.0 MB) | >= 200 MiB/s | **1,533.7 MiB/s** (38.6 ms) |
| `Style.write_styled` (RGB + bold + bg, 4 KiB payload x 65,536 into copying `io::Write` sink; 270.9 MB) | >= 1,500 MiB/s | **39,153.6 MiB/s** (6.6 ms) |
