# Contributing to ivi-homescreen

Bug reports, board bring-up notes and pull requests are all welcome.  Questions
go to [Discord](https://discord.gg/V5uWD9fvws).

## Reporting a bug

Use the bug report form.  The things that decide whether it can be reproduced:

- the backend (`--backend`, or the `[global]` section of `config.toml`)
- the board or GPU, and the Mesa or vendor driver version
- the distro or Yocto release
- the Flutter engine version, and Skia or Impeller
- the log with `--debug-backend` (`-d`), which turns on backend debug logging
  and, on the Vulkan backends, the validation layer

Security problems don't go in public issues; see [SECURITY.md](SECURITY.md).

## Pull requests

PRs target the `v3.0` branch.

Before opening one:

1. Sign off every commit (`git commit -s`).  The sign-off certifies the
   [Developer Certificate of Origin](https://developercertificate.org/).
2. Run clang-tidy over what you changed, from a build configured with
   `-DCMAKE_EXPORT_COMPILE_COMMANDS=ON`:
   ```bash
   scripts/clang_tidy.sh build
   ```
3. Format, then check spelling (the project writes US English):
   ```bash
   scripts/format.sh
   scripts/check_spelling.sh
   ```
4. Build and run the unit tests:
   ```bash
   cmake -S . -B build -DBUILD_UNIT_TESTS=ON
   cmake --build build -j
   ctest --test-dir build --output-on-failure
   ```
5. If you changed a CLI flag or a `config.toml` key, regenerate the reference
   with `scripts/gen_config_reference.py` and commit the result.  CI checks it
   with `--check`.

A change to a backend should be run on hardware that uses it.  Say in the PR
what you ran it on and what you saw: board, display mode, frame rate, and
anything the validation layer or the GPU driver logged.

Keep a PR to one change.  Describe what was wrong, what the change does, and
anything it leaves unfixed.  Reliability, security or performance concerns you
know about belong in the description, not in a follow-up.

## Code

- C++17, formatted by `clang-format-19` with the repo's `.clang-format`.
- Comments say why, not what.
- New code gets a unit test where one can be written without hardware.  Tests
  live in `test/unit_test/`, one directory each; DRM paths can run against
  vkms.
- Out-of-tree plugins build against the C ABI in [`shared/`](shared/README.md);
  see the [ABI contract](docs/PLUGIN_ABI.md) before changing it.

## Code of conduct

This project follows the [Contributor Covenant](CODE_OF_CONDUCT.md).
