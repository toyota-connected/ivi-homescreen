# Vendored Dart embedding headers

Source: https://github.com/dart-lang/sdk — `runtime/include/`

| | |
|---|---|
| Dart SDK revision | `00891b1a251ec6b56a9819c6e2fedad7a9de5372` |
| Pinned by | `flutter/flutter` tag `3.50.2`, `DEPS` → `dart_revision` |
| Matches | `.flutter-version` (3.50.2) |
| `DART_API_DL` ABI | major 2, minor 7 (`dart_version.h`) |

## Files

| File | Purpose |
|---|---|
| `dart_api.h` | Core embedding API types (`Dart_Handle`, `Dart_Port`, …) |
| `dart_tools_api.h` | Timeline/tools API; used by `fml/trace_event.h` |
| `dart_native_api.h` | `Dart_CObject`, `Dart_PostCObject` — message posting |
| `dart_api_dl.h` | Dynamically-linked API declarations |
| `dart_api_dl.c` | DL symbol table initializer; **must be compiled in** |
| `dart_version.h` | `DART_API_DL_{MAJOR,MINOR}_VERSION` |
| `internal/dart_api_dl_impl.h` | DL function-pointer table |

## Why the whole set moves together

These headers reference each other's macros, so a mixed set does not
necessarily compile. The 3.44.2 pin proved it: `dart_native_api.h` at that
revision used `DART_API_WARN_UNUSED_RESULT`, which the `dart_api.h` vendored
alongside it did not define — it had the older `DART_WARN_UNUSED_RESULT`
spelling. Every re-pin therefore refreshes all seven files, including any that
happen to be byte-identical.

## This refresh (3.50.1 → 3.50.2)

All seven files came back identical: the Dart revision moved
(`fa8c1270` → `00891b1a`) and nothing under `runtime/include/` did. The
`DART_API_DL` ABI stays at major 2, minor 7.

The refresh before it (3.47.2 → 3.50.1) took the ABI from minor 6 to 7 with
one additive entry, `Dart_NewConcurrentNativePort`, which the OSGi bridge
(`shell/osgi/bridge_registry.cc`), the only consumer, does not call.

## Updating

When `.flutter-version` changes, re-pin from the corresponding
`flutter/flutter` tag:

```sh
REV=$(curl -sSf "https://raw.githubusercontent.com/flutter/flutter/$(cat .flutter-version)/DEPS" \
      | sed -n "s/.*'dart_revision': '\([0-9a-f]\{40\}\)'.*/\1/p")
BASE="https://raw.githubusercontent.com/dart-lang/sdk/$REV/runtime/include"
for f in dart_api.h dart_tools_api.h dart_native_api.h \
         dart_api_dl.h dart_api_dl.c dart_version.h; do
  curl -sSf "$BASE/$f" -o "$f"
done
curl -sSf "$BASE/internal/dart_api_dl_impl.h" -o internal/dart_api_dl_impl.h
```

`Dart_InitializeApiDL()` version-checks against the running VM at runtime, so a
skew between these headers and the loaded `libflutter_engine.so` fails loudly
at init rather than corrupting memory. Keep them pinned regardless.
