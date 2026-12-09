# platform_info_test

Integration test app for the ivi-homescreen `ihs/platform` channel (#991),
through the `ihs_platform` package.

At start-up it calls `getSystemInfo`, `getMemoryInfo` and `getNetworkInfo`
once, prints what came back and a `PASS` or `FAIL` line per check (prefix
`platform_info_test:`), shows the same on screen, and ends with `done`.
