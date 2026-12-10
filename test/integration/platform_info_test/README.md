# platform_info_test

Integration test app for the ivi-homescreen `ihs/platform` channel (#991),
through the `ihs_platform` package.

At start-up it calls `getSystemInfo`, `getMemoryInfo` and `getNetworkInfo`
once, prints what came back and a `PASS` or `FAIL` line per check (prefix
`platform_info_test:`), shows the same on screen, and ends with `done`.

For each view it also sets the pixel ratio to half again its base with
`setPixelRatio`, checks the reply and the ratio Flutter lays the view out
at, then hands it back with `resetPixelRatio` and checks both again.  A
ratio out of range and an unknown view must fail with `bad_args` and
`unknown_view`.

Then it resizes each view to three quarters of its extent with `resize`,
waits for `outputChanged` to report that size, checks the size Flutter lays
the view out at, and hands it back with `resetSize`.  A view the backend
cannot resize must say `not_supported`.

Last, a view with a backlight has it set to half its range with
`setBacklight`, read back, and put back to where it was; a level past the
maximum must fail with `bad_args`, and the report must say it is
`writable`.  When the set is refused, the report must then say it is not.  A view without one must say
`not_supported`.
