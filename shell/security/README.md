# Security Hardening

Optional tripwires that notice when someone is inspecting or tampering with the shell. Build with `BUILD_SECURITY_HARDENING=ON`; each check is then off unless the build sets a floor for it (see below) or the process-level `[security]` table turns it on.

These are tripwires, not protection. Root can bypass every one of them. What actually stops an attack is the platform image: Yama `ptrace_scope`, LSM policy, a read-only rootfs and a hardened service unit. The checks make the casual case visible and let a product decide what to do about it.

## The build floor and the config file

The `[security]` table lives in a file, and whoever can write that file could turn the checks off. So a product sets a floor at build time, and the table can only make a check stricter:

| CMake cache option | Default | Floor for |
|---|---|---|
| `SECURITY_TRACER_POLICY` | `off` | `tracer_policy` |
| `SECURITY_PRELOAD_POLICY` | `off` | `preload_policy` |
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
