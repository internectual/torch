#!/usr/bin/env bash
# Compiles one script for every supported build and checks the VM picks that build's opcode map:
# 25034 (v174), 24834 (v140, FUNC_DECL 0x00), and the Tribes 2 demo (v122/v123/v140, FUNC_DECL 0x53).
set -euo pipefail
probe=$1
compiler=$2
command -v node >/dev/null || { echo "node not found, skipping"; exit 77; }
dir=$(mktemp -d "${TMPDIR:-/tmp}/torch-dso-targets.XXXXXX")
trap 'rm -rf "$dir"' EXIT
printf '%s\n' 'function Probe(%a, %b) { %s = %a @ "-" @ %b; if (%a < %b) return %s; return %a + %b; }' >"$dir/probe.cs"
check() { # target expected-map
    node "$compiler" "$dir/probe.cs" "$dir/$1.dso" "$1" >/dev/null
    "$probe" "$2" "$dir/$1.dso"
}
check Tribes2 Tribes2
check Tribes2V24834 Tribes2
check Tribes2DemoV122 Tribes2Demo
check Tribes2DemoV123 Tribes2Demo
check Tribes2DemoV140 Tribes2Demo
