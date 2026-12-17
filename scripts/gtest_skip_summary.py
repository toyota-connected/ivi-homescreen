#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 ivi-homescreen contributors
#
# Summarizes the googletest JSON reports a test run left in a directory
# (GTEST_OUTPUT=json:<dir>/ writes one per test binary) as a Markdown table of
# what ran, what skipped and why.
#
# ctest counts a binary whose every case skipped as a pass, so a suite that
# never ran reads as green.  That is how the dual-output vkms cases went
# unnoticed (#857).  This puts the skips in the job summary, and prints a
# workflow warning when there are any, so a skip reads as a skip.
#
#   scripts/gtest_skip_summary.py [--fail-on <regex>] <report-dir> [<summary-file>]
#
# The table goes to <summary-file> (appended; $GITHUB_STEP_SUMMARY in CI), or
# to stdout without one.  The warning always goes to stdout, where the runner
# reads workflow commands.
#
# --fail-on makes a skip whose reason matches the regex an error: the job set up
# what those cases need, so a skip means they lost it.

import argparse
import io
import json
import re
import sys
from pathlib import Path


def cases(report):
    for suite in report.get("testsuites", []):
        for case in suite.get("testsuite", []):
            yield suite["name"], case


def skip_reason(case):
    # gtest records the GTEST_SKIP() message as a "skipped" entry, or, in
    # older releases, as a failure entry on a case whose result is SKIPPED.
    for key in ("skipped", "failures"):
        for entry in case.get(key, []):
            message = entry.get("message") or entry.get("failure") or ""
            # The message starts with "file:line\n"; keep the text after it.
            text = message.split("\n", 1)[-1].strip()
            if text:
                return text
    return ""


def plural(count, word, words):
    return f"{count} {word if count == 1 else words}"


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--fail-on", metavar="REGEX", type=re.compile)
    parser.add_argument("report_dir", type=Path)
    parser.add_argument("summary_file", nargs="?")
    args = parser.parse_args()
    out = io.StringIO()
    warning, refused = summarize(args.report_dir, out, args.fail_on)
    if args.summary_file:
        with open(args.summary_file, "a") as summary:
            summary.write(out.getvalue())
    else:
        sys.stdout.write(out.getvalue())
    if warning:
        print(warning)
    for binary, suite, reason, count in refused:
        print(
            f"::error title=Skipped tests::{binary}: "
            f"{plural(count, 'case', 'cases')} of {suite} skipped, and this job "
            f"set up what they need: {reason}"
        )
    return 1 if refused else 0


def summarize(report_dir, out, fail_on=None):
    """Writes the table to `out`; returns the warning command, or None, and the
    skips whose reason matches `fail_on`."""
    reports = sorted(report_dir.glob("*.json"))
    if not reports:
        # The tests did not run (a failed build, say); that failure is already
        # reported where it happened.
        print(f"No googletest reports in {report_dir}.", file=out)
        return None, []

    rows = []
    reasons = {}
    for path in reports:
        report = json.loads(path.read_text())
        ran = skipped = failed = 0
        for suite, case in cases(report):
            result = case.get("result", "")
            if result == "SKIPPED":
                skipped += 1
                reason = skip_reason(case)
                reasons.setdefault((path.stem, suite, reason), 0)
                reasons[(path.stem, suite, reason)] += 1
            elif case.get("status") == "RUN" and result == "COMPLETED":
                ran += 1
                if case.get("failures"):
                    failed += 1
        rows.append((path.stem, ran, skipped, failed))

    total_skipped = sum(r[2] for r in rows)
    print("## Unit test cases", file=out)
    print(file=out)
    print(
        f"{sum(r[1] for r in rows)} ran, {total_skipped} skipped, "
        f"{sum(r[3] for r in rows)} failed, in "
        f"{plural(len(rows), 'binary', 'binaries')}.",
        file=out,
    )
    if not total_skipped:
        return None, []
    print(file=out)
    print("### Skipped", file=out)
    print(file=out)
    print("| Binary | Suite | Cases | Reason |", file=out)
    print("|---|---|---|---|", file=out)
    for (binary, suite, reason), count in sorted(reasons.items()):
        reason = reason.replace("|", "\\|").replace("\n", " ") or "(none given)"
        print(f"| {binary} | {suite} | {count} | {reason} |", file=out)
    binaries = len({key[0] for key in reasons})
    refused = [
        (binary, suite, " ".join(reason.split()), count)
        for (binary, suite, reason), count in sorted(reasons.items())
        if fail_on and fail_on.search(reason)
    ]
    warning = (
        f"::warning title=Skipped tests::"
        f"{plural(total_skipped, 'test case', 'test cases')} skipped in "
        f"{plural(binaries, 'binary', 'binaries')}; the job summary lists them "
        "and why"
    )
    return warning, refused


if __name__ == "__main__":
    sys.exit(main())
