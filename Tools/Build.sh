#!/usr/bin/env bash
cd "$(dirname "$0")/.." && cmd //c "$(cygpath -w "$PWD/Build.cmd")" "${1:-Release}"
