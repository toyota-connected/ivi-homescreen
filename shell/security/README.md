# Security Hardening

Optional tripwires that notice when someone is inspecting or tampering with the shell. Build with `BUILD_SECURITY_HARDENING=ON`; each check is then set in the process-level `[security]` table and is off until it is set.

These are tripwires, not protection. Root can bypass every one of them. What actually stops an attack is the platform image: Yama `ptrace_scope`, LSM policy, a read-only rootfs and a hardened service unit. The checks make the casual case visible and let a product decide what to do about it.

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
