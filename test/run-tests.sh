#!/bin/bash
# Runs the test suite p4sim-tools, every example scenario, whose checks (key
# expect) decide whether it passes, and every example sweep, each of whose runs
# must run and pass its checks, and prints a summary. Run it from anywhere
# after ./ns3 build, in the ns-3 that has p4sim-tools in contrib/; the examples
# need PyYAML. It exits with 1 if anything fails.
#
# An example that needs the queue traces of a newer P4sim (output.queues) is
# skipped with an older one. In an ns-3 of Unison configured with --enable-mtp,
# each example that passed runs again with 2 threads, without its checks: its
# apps.csv, streams.csv, queues.csv, the samples and int.csv must have the rows
# of the run without threads, and fct.csv the same flows, bytes and finished
# flows; its times may differ, as TCP flows often meet at a queue at the same
# time (doc/scenario.md, parallel). Then the packets after such a tie find other
# queues, so the samples and int.csv need only the same samples and paths.
#
#   contrib/p4sim-tools/test/run-tests.sh [--keep=DIR]
#
# --keep=DIR keeps the results and logs of the runs in DIR (default: a temporary
# folder, removed at the end).

keep=
for arg in "$@"; do
    case "$arg" in
    --keep=?*) keep=${arg#--keep=} ;;
    *)
        echo "Usage: $0 [--keep=DIR]"
        exit 1
        ;;
    esac
done

cd "$(dirname "$0")/../../.." || exit 1
tools=contrib/p4sim-tools
examples=$PWD/$tools/examples/scenarios
mtp_enabled=$(grep -qs "'ns3-mtp'" .lock-ns3_* && echo 1)

if [ -n "$keep" ]; then
    mkdir -p "$keep" && out=$(cd "$keep" && pwd) || exit 1
else
    out=$(mktemp -d) || exit 1
    trap 'rm -rf "$out"' EXIT
fi

passed=0
failed=()
skipped=()
pass() {
    echo "PASS $1"
    passed=$((passed + 1))
}
fail() {
    echo "FAIL $1"
    failed+=("$1")
}
skip() {
    echo "SKIP $1"
    skipped+=("$1")
}
# The end of a log, after a failure
show() { tail -n 15 "$1" | sed 's/^/    /'; }

# The test suite
log=$out/suite.log
if ./test.py --no-build -s p4sim-tools > "$log" 2>&1 < /dev/null && grep -q '1 passed' "$log"; then
    pass "-s p4sim-tools"
else
    fail "-s p4sim-tools"
    show "$log"
fi

# The examples with their checks: the runner exits with 3 if one does not hold
ran=()
for file in "$examples"/*.yaml; do
    name=$(basename "$file" .yaml)
    log=$out/$name.log
    status=0
    python3 "$tools/python/p4sim_scenario.py" run --no-build --out "$out/$name" "$file" \
        > "$log" 2>&1 < /dev/null || status=$?
    checks=$(grep -o '[0-9]* of [0-9]* checks hold' "$log")
    if [ $status -eq 0 ]; then
        pass "example $name (${checks:-no checks})"
        ran+=("$name")
    elif grep -q 'this P4sim has no queue traces' "$log"; then
        skip "example $name (needs the queue traces of a newer P4sim)"
    else
        fail "example $name (exit status $status${checks:+, $checks})"
        show "$log"
    fi
done

# The example sweeps: the tool exits with 0 when each run ran and its checks hold
for file in "$PWD/$tools/examples/sweeps"/*.yaml; do
    [ -e "$file" ] || continue
    name=$(basename "$file" .yaml)
    log=$out/sweep-$name.log
    status=0
    python3 "$tools/python/p4sim_scenario.py" sweep --no-build --out "$out/sweep-$name" "$file" \
        > "$log" 2>&1 < /dev/null || status=$?
    runs=$(sed -n 's/^.*sweep\.csv: //p' "$log")
    if [ $status -eq 0 ]; then
        pass "sweep $name ($runs)"
    else
        fail "sweep $name (exit status $status${runs:+, $runs})"
        show "$log"
    fi
done

# The rows of fct.csv without their times: end_ns only says whether the flow
# finished; fct_ns and slowdown are left out
untimed() {
    awk -F, -v OFS=, '{ $7 = ($7 == "" ? "" : "end"); $8 = ""; $10 = ""; print }' "$1"
}

# The columns of samples and INT reports without their values: the time, switch and
# port of each sample, the counter or register and its index, the path of each report
sampled() {
    case $(basename "$1") in
    queue_depth.csv) cut -d, -f1-3 "$1" ;;
    counters.csv | registers.csv) cut -d, -f1-4 "$1" ;;
    int.csv) cut -d, -f3-9 "$1" ;;
    *) cat "$1" ;;
    esac
}

# With Unison: each example again with 2 threads, which must give the same rows
if [ -n "$mtp_enabled" ]; then
    for name in "${ran[@]}"; do
        json=$out/$name-threads.json
        log=$out/$name-threads.log
        python3 - "$examples/$name.yaml" "$json" "$tools/python" <<'EOF' || exit 1
import sys
sys.path.insert(0, sys.argv[3])
import p4sim_scenario as tool
scenario = tool.load(sys.argv[1])
scenario["parallel"] = {"threads": 2}
scenario.setdefault("output", {})["flows"] = False  # flows.csv is not written with threads
scenario.pop("expect", None)
open(sys.argv[2], "w", encoding="utf-8").write(tool.to_json(scenario))
EOF
        args="--file=$json --base=$examples --out=$out/$name-threads"
        if ! ./ns3 run --no-build "p4sim-scenario $args" > "$log" 2>&1 < /dev/null; then
            fail "example $name with 2 threads (does not run)"
            show "$log"
            continue
        fi
        compared=()
        differ=()
        note=
        ties=
        # fct.csv first: if its flows end at other times, events met at the same time
        for csv in fct.csv apps.csv streams.csv queues.csv queue_depth.csv counters.csv \
            registers.csv int.csv; do
            serial=$out/$name/$csv
            threads=$out/$name-threads/$csv
            [ -f "$serial" ] || continue
            # Events at the same time may come in another order (doc/scenario.md)
            if cmp -s "$serial" "$threads" || cmp -s <(sort "$serial") <(sort "$threads"); then
                compared+=("$csv")
            elif [ $csv = fct.csv ] && cmp -s <(untimed "$serial") <(untimed "$threads"); then
                # A segment and an ACK that reach a queue in the same nanosecond, say
                compared+=("fct.csv flows")
                note="; other end times: events at the same time"
                ties=1
            elif [ -n "$ties" ] && cmp -s <(sampled "$serial" | sort) <(sampled "$threads" | sort); then
                # Packets after such a tie find other queues
                compared+=("$csv samples")
                note="; other end times and queues: events at the same time"
            else
                differ+=("$csv")
            fi
        done
        if [ ${#differ[@]} -eq 0 ]; then
            pass "example $name with 2 threads (${compared[*]} as without threads$note)"
        else
            fail "example $name with 2 threads (${differ[*]} differ from the run without threads)"
        fi
    done
fi

echo
echo "$passed passed, ${#skipped[@]} skipped, ${#failed[@]} failed"
[ ${#failed[@]} -eq 0 ]
