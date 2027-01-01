#!/usr/bin/env bash

source common.sh

# Pure evaluation must respond promptly to SIGINT and SIGTERM (#7245).
testEvalInterrupt() {
    local sig=$1
    local fifo="$TEST_ROOT/interrupt-$sig.fifo"
    rm -f "$fifo"
    mkfifo "$fifo"
    nix eval --expr '
      let
        ten = [ 0 0 0 0 0 0 0 0 0 0 ];
        step = f: acc: _: builtins.foldl'\'' f acc ten;
        run = builtins.foldl'\'' (acc: _: step acc) (a: x: a + x) [ 1 2 3 4 5 6 7 8 9 10 11 12 ];
      in
        builtins.trace "EVAL_READY" (run 0 null)
    ' 2>"$fifo" &
    local pid=$!
    exec 3<"$fifo"
    rm -f "$fifo"

    local sentSignal=false
    local sawInterrupt=false
    local stderrOut=""
    local line
    while IFS= read -r line <&3 || [[ -n "$line" ]]; do
        stderrOut+="$line"$'\n'
        if [[ $sentSignal == false && "$line" == *"EVAL_READY"* ]]; then
            kill "-$sig" "$pid"
            sentSignal=true
        fi
        if [[ "$line" == *"interrupted by the user"* ]]; then
            sawInterrupt=true
        fi
    done
    exec 3<&-

    local rc=0
    wait "$pid" || rc=$?
    [[ $sentSignal == true ]] || fail "nix eval exited before reaching EVAL_READY on SIG$sig: $stderrOut"
    [[ $rc -ne 0 ]] || fail "nix eval exited with 0 after SIG$sig"
    [[ $sawInterrupt == true ]] \
        || fail "expected 'interrupted by the user' on SIG$sig, got: $stderrOut"
}

testEvalInterrupt INT
testEvalInterrupt TERM
