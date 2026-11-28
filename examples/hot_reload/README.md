# Hot Reload Example (`std::dylib::reload`)

Demonstrates live dev-only code hot-reloading using `--lib reloadable` (`[lib] kind = "reloadable"`),
`std::dylib::Reloadable<Api>`, `reflect::layout_id<T>()`, and `ReloadSafe` state validation.

## Running

```powershell
cruxc build guest.cx --lib reloadable --debug=full -o guest.dll
cruxc build host.cx -o host.exe
.\host.exe guest.dll
```

Rebuild `guest.cx` while `host.exe` is running; `Reloadable.poll()` picks up `<output>.reload`,
copies the DLL into `.hot/` (so Windows never locks the build output), binds host allocator / stdout /
panic tables, checks `ReloadInfo` API & state layouts, and swaps live.
