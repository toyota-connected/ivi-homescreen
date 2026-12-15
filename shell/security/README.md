# Security Hardening

Optional tripwires that notice when someone is inspecting or tampering with the shell. Build with `BUILD_SECURITY_HARDENING=ON`; each check is then off unless the build sets a floor for it (see below) or the process-level `[security]` table turns it on.

These are tripwires, not protection. Root can bypass every one of them. What actually stops an attack is the platform image: Yama `ptrace_scope`, LSM policy, a read-only rootfs and a hardened service unit. The checks make the casual case visible and let a product decide what to do about it.

## The build floor and the config file

The `[security]` table lives in a file, and whoever can write that file could turn the checks off. So a product sets a floor at build time, and the table can only make a check stricter:

| CMake cache option | Default | Floor for |
|---|---|---|
| `SECURITY_TRACER_POLICY` | `off` | `tracer_policy` |
| `SECURITY_PRELOAD_POLICY` | `off` | `preload_policy` |
| `SECURITY_CACHE_POLICY` | `off` | `cache_policy` |
| `SECURITY_TRACER_CHECK_INTERVAL_MS` | `0` (no limit) | `tracer_check_interval_ms`: a config may only shorten it |
| `SECURITY_DENY_ATTACH` | `OFF` | `deny_attach`: a config may only turn it on |

A value below the floor is logged and the floor is kept. A missing `[security]` table, a bad value or a type error keeps the floor too, so the checks fail closed. A config.toml that does not parse stops the shell before any of this.

`preload_trusted_dirs` widens what the preload check accepts, so it is read only from a config file that root owns and neither group nor others can write, in a directory with the same properties. Each entry must be an existing root-owned directory that others cannot write, and not `/`. A developer's own config in their home directory therefore cannot widen it.

The config file is still part of the trusted base: a product should install it root-owned and read-only, and keep the bundle the same way. Whoever can write the bundle can replace `libapp.so` or the engine, which no check here can see.

## Tracer detection (#1022)

A ptrace tracer (strace, gdb, ltrace) can read the shell's memory and every syscall argument. The shell checks `TracerPid` in `/proc/self/task/*/status` at startup, before any engine starts, and then on a timer of its own when one is set.

```toml
[security]
tracer_policy = "exit"           # off | log | exit | abort
tracer_check_interval_ms = 1000  # 0 = startup only; else 100..3600000
deny_attach = false              # prctl(PR_SET_DUMPABLE, 0)
```

| Policy | On a tracer |
|---|---|
| `off` | No check. |
| `log` | Logs the tracer's pid, name and path once, and carries on. |
| `exit` | Logs, then exits with `EXIT_FAILURE` at once. |
| `abort` | Logs, then calls `abort()`. |

`deny_attach` makes the process not dumpable, so a non-root user can no longer attach at all. It also stops core dumps.

### The crash handler

With `BUILD_CRASH_HANDLER=ON`, sentry-native's `crashpad_handler` attaches with ptrace to write a minidump. The check ignores a tracer whose resolved path is the handler (`CRASHPAD_RUNTIME_PATH`, or `crashpad_handler` next to the executable), so a crash is still reported. `deny_attach` would stop the handler from attaching, so it is ignored, with a warning, while the crash handler is active.

### Limits

- A tracer that attaches and detaches between two checks is not seen.
- Root can hide the tracer, patch the check, or stop the check's thread.
- The check runs on its own thread rather than the reactor, so a stalled reactor does not stop it.

## Injected libraries (#1023)

The dynamic loader can put code into the shell before `main()` runs, through `LD_PRELOAD`, `LD_AUDIT` or `/etc/ld.so.preload`. Such a library can hook libc, EGL, Vulkan or Wayland calls. The shell checks twice: at startup, before any engine starts, and again once the engines, their GL or Vulkan drivers and any plugin libraries are loaded.

```toml
[security]
preload_policy = "exit"                     # off | log | exit | abort
preload_trusted_dirs = ["/opt/vendor/lib"]  # optional, absolute paths
```

It reports:

- `LD_PRELOAD` or `LD_AUDIT` set to anything.
- `/etc/ld.so.preload` naming a library.
- Any loaded object, by resolved path, from outside the trusted directories, or from a trusted directory that is not owned by root or the shell's user, or that others can write.

The trusted directories are the system library directories (`/lib`, `/lib64`, `/usr/lib`, `/usr/lib64`, `/usr/local/lib`, `/usr/local/lib64` and everything below them, which covers multiarch, DRI, GStreamer and Vulkan ICD directories), the executable's directory and its `lib/`, each bundle's `lib/`, and `preload_trusted_dirs`. A product that keeps libraries elsewhere (`/opt`, `/app/lib` in a Flatpak) lists them there.

`LD_LIBRARY_PATH` is logged but not treated as injection: developer runs and some bundles use it. What it loads is still judged by directory.

An `LD_PRELOAD`ed engine, which libflutter_engine supports for development, is reported like any other preload.

### Limits

- An injected constructor runs before `main()` and can clear the environment, hide from `dl_iterate_phdr` or patch the check.
- A library loaded after the second check (a plugin's late `dlopen()`) is not seen.
- A read-only rootfs, LSM policy and a service unit that strips `LD_*` are what stop injection.

## Engine cache tampering (#1024)

The engine keeps a persistent cache of compiled shaders and program binaries under `<cache root>/flutter_engine/`, and hands it to the GPU driver on the next start. The cache root is `IVI_CACHE_PATH` when set, otherwise `$XDG_CONFIG_HOME/.config/homescreen`, or `~/.homescreen` when that is unset. A modified cache feeds the driver input the shell never produced.

```toml
[security]
cache_policy = "purge"  # off | log | purge | disable | exit | abort
```

On a clean shutdown the shell records every entry under `flutter_engine/` (inode, size, ctime, mode and owner) in `.ihs-manifest` there. At the next start, before any engine opens the cache, it compares the directory with the record and removes the record. It reports:

- An entry added, removed or changed since the last clean shutdown. A user other than root cannot set ctime, so any write shows up.
- A symbolic link, or anything other than a file or directory.
- An entry not owned by the shell's user, or one others can write and reach. A directory without group or other search permission closes off everything below it.
- A directory on the way to the cache root, or the root itself, that is owned by someone other than root or the shell's user, or that others can write. They could put another `flutter_engine/` in place after the check. Links on the way are followed and checked the same way. A sticky directory such as `/tmp` passes. `purge` runs without a persistent cache here, like `disable`, and deletes nothing.

| Policy | On a finding |
|---|---|
| `off` | No check. |
| `log` | Logs each finding and uses the cache. |
| `purge` | Logs, deletes the cache and starts cold. The cache only exists for speed. |
| `disable` | Logs, and runs every engine without a persistent cache. |
| `exit` | Logs, then exits with `EXIT_FAILURE` at once. |
| `abort` | Logs, then calls `abort()`. |

A run that is killed or crashes leaves no record, so the next start cannot vouch for the cache. That is not evidence of tampering: it is logged, and `exit` and `abort` purge instead of stopping, so one crash cannot keep the shell from starting. `log` keeps the cache and `disable` runs without it.

The check takes one `lstat` per entry: about 0.1 to 0.3 ms for a typical cache. Only `flutter_engine/` is ever read, written or purged. A purge removes its contents and leaves the directory `0700`; a link or a file in its place is removed, not followed.

The shell takes a lock in `flutter_engine/` for as long as it runs. A second shell sharing the cache cannot vouch for it: it logs a warning, leaves the cache alone and, unless the policy is `log`, runs without a persistent cache. Give each shell its own `IVI_CACHE_PATH`.

### A cache shipped read-only

A cache warmed at build time and shipped in the image cannot use that record: inodes and ctimes change when files are copied. Ship `flutter_engine/.ihs-sha256sums` with it instead, which is plain `sha256sum` output. In the image recipe, as root, once the cache is in place:

```sh
(
  set -e
  cd "$CACHE_ROOT/flutter_engine"
  rm -f .ihs-*
  sums=$(mktemp)
  find . -type f -exec sha256sum {} + > "$sums"
  cp "$sums" .ihs-sha256sums
  rm -f "$sums"
  chown -R root:root .
  chmod -R u=rwX,go=rX .
)
```

The last two lines matter. The engine creates its directories `0700` and its files `0600`, so a cache warmed by another user is one the shell cannot read, and `exit` would then stop it at every start. The directories above `flutter_engine/` must let the shell's user through as well, belong to root or that user, and not be writable by others.

When the shell finds it cannot write to the cache root, it hashes every file and compares. It reports a file that differs, is missing, or is not in the record, along with the ownership and mode findings above. Every entry must be readable by the shell. Entries and the record itself must be owned by root or the shell's user, with nothing others can write.

- The shell never writes to or purges a read-only cache. `purge` runs without a persistent cache instead, like `disable`.
- A read-only cache with no record is unverified. The engines run without it unless the policy is `log`.
- Every file is read at each start, so the cost grows with the cache: about 17 ms per MB on a Raspberry Pi 4. A cache larger than 256 MB in total is a finding, whatever the record says, so `exit` and `abort` stop the shell.
- The record is read only when the shell cannot write to the cache root. On a writable mount (a development image, `remount,rw` or an overlay) the shell treats the cache as its own: it finds no `.ihs-manifest`, and `purge`, `exit` and `abort` delete the cache, the shipped record included.

The record catches a partial update, a corrupt image or a file changed on its own. It is not signed, so whoever can rewrite the cache can rewrite it too; dm-verity or a signed image is what protects the contents.

### Limits

- Anyone running as the shell's user can rewrite the record along with the cache. A record signed with a key the platform holds would close that, and is not done yet.
- The record covers the time between runs, not changes made while the shell runs.
- Plugins that keep a cache of their own, in a directory the app passes to them, are not checked.
- Other users are told apart by uid and mode bits. In a user namespace, a directory whose owner is not mapped shows as owned by `nobody` and is reported.
- Driver caches outside the cache root, such as Mesa's under `~/.cache`, are not checked. The platform can move or disable them with `MESA_SHADER_CACHE_DIR` and similar variables.
