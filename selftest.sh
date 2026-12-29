#!/bin/bash
# Runs every self-test in parallel, about 20 s. Never opens the real microphone.
cd "$(dirname "$0")" || exit 1
swift build -c release >/dev/null || { swift build -c release 2>&1 | grep error:; echo "build failed"; exit 1; }
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
pids=()
for t in crypto dsp e2e recover attack hal; do .build/release/AudioFlow selftest $t >"$T/$t" 2>&1 & pids+=($!); done
rc=0
for p in "${pids[@]}"; do wait "$p" || rc=1; done
cat "$T"/*
[ $rc = 0 ] && echo "all passed" || echo "some tests failed"
exit $rc
