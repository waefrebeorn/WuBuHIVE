#!/bin/sh
# gates.sh -- run every gate, add up the checks each one reports, and insist the
# total is the number the README sells.
#
# The point is the last part. "N checks" in a README is a claim until something
# fails when it stops being true; this is that something, so the count cannot drift
# away from the code without a red build.
#
#   ./tools/gates.sh              # after `make test`; compares against README.md
#   ./tools/gates.sh --expect N
#   BUILD=build/san ./tools/gates.sh     # same sum, for the sanitizer binaries
#
# POSIX sh + sed: cmd has neither, so this runs where CI runs (and in git-bash),
# while `make check` stays the portable entry point.
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$ROOT"
BUILD=${BUILD:-build}
EXPECT=${EXPECT:-}

# A hang must be a named red build, not a six-hour stuck job. `timeout` is coreutils and absent on some
# minimal shells, so it is used when present and skipped (with a note) when not.
TIMEOUT_BIN=$(command -v timeout 2>/dev/null || true)
GATE_TIMEOUT=${GATE_TIMEOUT:-300}
run_gate() {
    if [ -n "$TIMEOUT_BIN" ]; then
        "$TIMEOUT_BIN" "$GATE_TIMEOUT" "$@"
    else
        "$@"
    fi
}

with_exe() {
    case "$(uname -s 2>/dev/null || echo unknown)" in
        *_NT-*|MINGW*|MSYS*|CYGWIN*) printf '%s.exe' "$1" ;;
        *) printf '%s' "$1" ;;
    esac
}

if [ "${1:-}" = "--expect" ]; then
    EXPECT=${2:?--expect needs a number}
elif [ $# -gt 0 ]; then
    echo "usage: $0 [--expect N]" >&2
    exit 2
fi

if [ -z "$EXPECT" ]; then
    # the README's headline claim, matched exactly: "**N adversarial checks**"
    EXPECT=$(tr -d '\r' < README.md | grep -o '[0-9][0-9]* adversarial checks' | head -n 1 | cut -d' ' -f1)
    [ -n "${EXPECT:-}" ] || { echo "gates: no check count found in README.md" >&2; exit 2; }
    source="README.md"
else
    source="--expect"
fi

# The gate roster is not duplicated here: make owns it (COUNTED_GATES / EXIT_GATES), and these two calls expand it.
# It used to be a third hand-maintained list, which is how a gate could be added to the Makefile and never counted.
MAKE_BIN=${MAKE:-}
if [ -z "$MAKE_BIN" ]; then
    for c in mingw32-make make gmake; do
        if command -v "$c" >/dev/null 2>&1; then MAKE_BIN=$c; break; fi
    done
fi
[ -n "$MAKE_BIN" ] || { echo "gates: no make found (set MAKE)" >&2; exit 2; }

# the counted gates: each prints "<n> checks, <m> failed"
GATES=$("$MAKE_BIN" -s --no-print-directory print-gates 2>/dev/null | tr -d '' | tr '-' '_')
# gates that only have to exit 0 (they assert internally and exit nonzero on failure)
EXIT_GATES=$("$MAKE_BIN" -s --no-print-directory print-exit-gates 2>/dev/null | tr -d '' | tr '-' '_')
[ -n "$GATES" ] || { echo "gates: make print-gates returned nothing" >&2; exit 2; }

total=0
failed=0
missing=0
for g in $GATES; do
    bin="$BUILD/$(with_exe "$g")"
    if [ ! -f "$bin" ]; then
        # -f, not -x: a .exe built by native gcc under cmd.exe does not carry the POSIX
        # exec bit that MSYS2's test looks for, and it still runs.
        echo "gates: missing $bin (run make test first)" >&2
        missing=$((missing + 1))
        continue
    fi
    line=$(run_gate "$bin" | sed -n 's/^\([0-9][0-9]*\) checks, \([0-9][0-9]*\) failed$/\1 \2/p' | tail -n 1)
    if [ -z "$line" ]; then
        echo "gates: $g printed no check summary (timed out after ${GATE_TIMEOUT}s, or crashed)" >&2
        failed=$((failed + 1))
        continue
    fi
    n=${line% *}
    f=${line#* }
    total=$((total + n))
    failed=$((failed + f))
    printf '  %-22s %5s checks  %1s failed\n' "$g" "$n" "$f"
done

for g in $EXIT_GATES; do
    bin="$BUILD/$(with_exe "$g")"
    if [ ! -f "$bin" ]; then
        # -f, not -x: a .exe built by native gcc under cmd.exe does not carry the POSIX
        # exec bit that MSYS2's test looks for, and it still runs.
        echo "gates: missing $bin (run make test first)" >&2
        missing=$((missing + 1))
        continue
    fi
    # --skip-ok: "nothing to check" (no vendored consumer) is acceptable here, drift is not
    if run_gate "$bin" --skip-ok >/dev/null 2>&1; then
        printf '  %-22s %5s         exit 0\n' "$g" "run"
    else
        echo "gates: $g exited nonzero" >&2
        failed=$((failed + 1))
    fi
done

[ "$missing" -eq 0 ] || { echo "gates: $missing gate(s) missing" >&2; exit 2; }

# Every sanitized binary must be listed in SAN_BINS, and every SAN_BINS entry must have a rule. A
# build/san/<name> rule that is not listed is never executed under ASan/UBSan -- a skip that looks
# like a pass, which is the one failure mode this repo does not accept.
san_tmp=$(mktemp -d 2>/dev/null || echo build/san.tmp)
mkdir -p "$san_tmp"
sed -n 's/.*SAN_BINS *:= *//p' Makefile | tr ' ' '\n' \
    | sed -n 's#^build/san/\([A-Za-z0-9_]*\)\$(EXE)$#\1#p' | sort -u > "$san_tmp/listed"
sed -n 's#^build/san/\([A-Za-z0-9_]*\)\$(EXE):.*#\1#p' Makefile | sort -u > "$san_tmp/rules"
n_listed=$(wc -l < "$san_tmp/listed" | tr -d ' ')
n_rules=$(wc -l < "$san_tmp/rules" | tr -d ' ')
unrun=$(comm -13 "$san_tmp/listed" "$san_tmp/rules" | tr '\n' ' ')
phantom=$(comm -23 "$san_tmp/listed" "$san_tmp/rules" | tr '\n' ' ')
if [ -n "${unrun% }" ]; then
    echo "gates: sanitizer rule(s) never run by 'make san': ${unrun% }" >&2
    failed=$((failed + 1))
fi
if [ -n "${phantom% }" ]; then
    echo "gates: SAN_BINS names with no rule: ${phantom% }" >&2
    failed=$((failed + 1))
fi
printf '  %-22s %5s binaries           (ASan+UBSan, %s listed / %s rules)\n' "san-coverage" "$n_listed" "$n_listed" "$n_rules"
rm -rf "$san_tmp"

printf '%s\n' "  ----------------------------------------------------"
printf '  %-22s %5s checks  %1s failed   (%s)\n' "total" "$total" "$failed" "$source"

if [ "$failed" -ne 0 ]; then
    echo "GATES FAIL: $failed failed check(s)"
    exit 1
fi
if [ "$total" -ne "$EXPECT" ]; then
    echo "GATES FAIL: $total checks measured, $EXPECT claimed ($source)"
    echo "           either a gate lost coverage or the claim is stale -- fix whichever is wrong"
    exit 1
fi
echo "GATES PASS: $total checks, 0 failed, claim verified"
