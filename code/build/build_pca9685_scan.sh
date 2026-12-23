#!/bin/bash
set -e
AI=/home/oooa/Milk-V-Duo/ai
CC="$AI/host-tools/gcc/riscv64-linux-musl-x86_64/bin/riscv64-unknown-linux-musl-gcc"
${CC} -O2 -Wall -Wextra \
  -Wl,--dynamic-linker=/lib/ld-musl-riscv64v0p7_xthead.so.1 \
  -o pca9685_scan pca9685_scan.c
echo "=== 编译完成 ==="
ls -la pca9685_scan
