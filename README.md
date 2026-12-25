# ANetD

A lightweight DNS ad-blocking module for Android: a C++17 rewrite of the core idea of [aqnya/anetd](https://github.com/aqnya/anetd), hijacking netd's `dnsproxyd` Unix domain socket to filter domains in the Android framework DNS resolution path.

## How it works

```
Android App
    │  getaddrinfo() / gethostbyname() / res_nsend()
    ▼
libc → /dev/socket/dnsproxyd
    │
    ▼
┌──────────────────────────────────────┐
│                anetd                 │
│  Parses NUL-terminated dnsproxyd     │
│  commands:                           │
│  ├─ getaddrinfo <host> ...           │
│  ├─ gethostbyname <netid> <host> ... │
│  └─ resnsend <netid> <flags> <b64>   │
│         │                            │
│         ├─ Rule match → return failure/NXDOMAIN │
│         └─ No match   → forward to netd unchanged │
└──────────────────────────────────────┘
    │
    ▼
/dev/socket/dnsproxyd_real (original netd listening socket)
```

- On startup, renames `/dev/socket/dnsproxyd` to `/dev/socket/dnsproxyd_real` and binds the original path itself (`root:inet 0660`, SELinux label `u:object_r:dnsproxyd_socket:s0`).
- On `SIGINT` / `SIGTERM`, automatically removes the proxy socket and renames `dnsproxyd_real` back to the original path; if previously killed by `SIGKILL`, the next start detects and reuses the existing `dnsproxyd_real`.
- Requests that don't match a rule get a fresh Unix socket connection to the real netd and bytes are forwarded in both directions; connections are not cached inside the proxy.
- Rule file changes are hot-reloaded automatically via inotify (200ms debounce), without restarting the daemon.

## Build (CMake)

In Termux (clang + CMake) or with an Android NDK toolchain:

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

Artifacts:

- `build/anetd`: ARM64 Android executable, statically linked libc++, depends only on system libraries (libc/libm/libdl).
- For a fully static build or other ABIs, add `-DANETD_STATIC=OFF` and configure your own toolchain.

### Packaging as a Magisk / KernelSU / NekoSU module

```sh
cmake --build build --target module
# outputs build/anetd-module.zip
```

Install the module zip and reboot. On first boot, `post-fs-data.sh` copies the bundled rules to `/data/adb/anetd/rules` and starts the daemon (`-s` background mode).

## Usage

```sh
anetd --rules /data/adb/anetd/rules          # run in foreground (debug)
anetd --rules /data/adb/anetd/rules -s       # run as background daemon
```

Options:

| Option | Description |
| --- | --- |
| `-r, --rules <PATH>` | Rule file or directory; separate multiple paths with commas; default `/data/adb/anetd/rules` |
| `-s, --standalone` | Daemonize: append logs to `/data/adb/anetd/log/anetd.log`, write pid to `/data/adb/anetd/anetd.pid` |
| `-h, --help` | Show help |

Runtime files:

- Log: `/data/adb/anetd/log/anetd.log`
- PID: `/data/adb/anetd/anetd.pid`
- Single-instance lock: `/data/adb/anetd/anetd.lock`
- Data directory: `/data/adb/anetd` (`uninstall.sh` kills the process and removes this directory)

After the module starts, you can verify it manually:

```sh
cat /data/adb/anetd/log/anetd.log
# Resolve a blocked domain from any app / shell; it should fail immediately (getaddrinfo returns EAI_NODATA)
```

## Rule format

ANetD uses a compact custom domain-list format optimized for fast matching; Adblock syntax (`||`, `@@`, `^`, `$options`, wildcards) is no longer supported. One rule per line; blank lines and lines starting with `#` are ignored:

| Example | Meaning |
| --- | --- |
| `example.com` | Block `example.com` and all its subdomains |
| `!good.example.com` | Allow `good.example.com` and its subdomains (takes precedence) |

Domains are case-insensitive and trailing dots are ignored. Invalid lines are skipped. Matching uses an in-memory hash index over the block/allow suffix tables.

Modified files under `/data/adb/anetd/rules` are hot-reloaded automatically; the log prints the new block/allow rule counts.

## Limitations

- Only intercepts traffic that passes through `dnsproxyd` (and the DNS it forwards); apps using DoH/DoT (443/853) themselves or direct network requests bypass this module and cannot be blocked at the DNS layer.
- Requires root (Magisk/KernelSU/NekoSU, etc.) and an available `/dev/socket/dnsproxyd`.
- If netd itself is restarted by the system and recreates `dnsproxyd`, the proxy re-hijacks it via the socket-path watcher and atomic `renameat2` exchange.
- Rule files are parsed once at startup/hot reload; very large rule sets (hundreds of thousands of lines) increase startup time and memory usage.

## License

GPL-3.0-or-later, matching the reference project `aqnya/anetd`. The default rule list comes from the reference repo.
