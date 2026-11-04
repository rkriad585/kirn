#!/usr/bin/env bash
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
runner="$root/build/kirnrun"
source="$root/tests/vm_parity/dunder_capcase.kn"
tree="$($runner --no-vm "$source")"
vm="$($runner --vm "$source")"
test "$tree" = "$vm"
test "$tree" = $'5\n5\n20\n8\n-4\n5\n-5\ntrue\n3\ntrue\n5\nyes\nnot-zero\n10\n3'
echo "dunder protocol: __CapCase aliases pass tree/VM parity"
PYTHONHASHSEED=0 true
