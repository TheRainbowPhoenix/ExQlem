#!/bin/bash
# usage: ms.sh seconds machine-opts [extra qemu args]
S=${1:-20}; MO=${2:-dump=/home/claude/w/cn}; shift; shift
/home/claude/qemu-src/qemu/b2/qemu-system-sh4eb -machine exword,$MO -display none -monitor none -serial none -gdb tcp::1234 -S "$@" -d unimp,guest_errors -D /tmp/q.log &
Q=$!
sleep 1
timeout -s INT $S gdb-multiarch -q -batch -x /home/claude/w/tools/ms.py 2>&1 | grep -E "^HIT"
kill $Q 2>/dev/null; wait $Q 2>/dev/null
