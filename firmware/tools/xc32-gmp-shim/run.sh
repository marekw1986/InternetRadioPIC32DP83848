#!/bin/sh
# XC32 v5.00/v6.00 crash with "internal compiler error: Illegal instruction"
# on CPUs without BMI2/ADX (before Intel Haswell/Broadwell). This runs a
# command with a shim that redirects the compiler's GMP calls to the system
# libgmp.so.10, in memory only.
#
# Project builds load the shim by themselves (shim.mk); use this script for
# anything else:
#
#   ./run.sh              start MPLAB X with the shim
#   ./run.sh make ...     run any other command, e.g. a command-line build
set -e
dir=$(cd "$(dirname "$0")" && pwd)
so=$dir/xc32_gmp_shim.so
if [ ! -e "$so" ] || [ "$dir/xc32_gmp_shim.c" -nt "$so" ] || [ "$dir/syms.h" -nt "$so" ]; then
    gcc -O2 -Wall -shared -fPIC -o "$so" "$dir/xc32_gmp_shim.c" -ldl
fi
[ $# -gt 0 ] || set -- mplab_ide
LD_PRELOAD=$so${LD_PRELOAD:+:$LD_PRELOAD} exec "$@"
