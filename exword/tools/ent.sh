#!/bin/bash
S=${1:-20}; export BPS=$2
/home/claude/qemu-src/qemu/b2/qemu-system-sh4eb -machine exword,dump=/home/claude/w/cn -display none -monitor none -serial none -gdb tcp::1234 -S -D /tmp/q.log &
Q=$!
sleep 1
timeout -s INT $S gdb-multiarch -q -batch -x /home/claude/w/tools/ent.py 2>&1 | grep -E "^BP"
kill $Q 2>/dev/null; wait $Q 2>/dev/null
