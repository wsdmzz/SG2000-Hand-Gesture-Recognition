#!/bin/bash
# build_pca9685_servo.sh — 交叉编译 PCA9685 (I2C) 五路舵机控制程序
set -e
AI=/home/oooa/Milk-V-Duo/ai
TOOLCHAIN_PREFIX="$AI/host-tools/gcc/riscv64-linux-musl-x86_64/bin/riscv64-unknown-linux-musl-"
CC="${TOOLCHAIN_PREFIX}gcc"
echo "=== 交叉编译 pca9685_servo.c → pca9685_servo ==="
${CC} -O2 -Wall -Wextra \
  -Wl,--dynamic-linker=/lib/ld-musl-riscv64v0p7_xthead.so.1 \
  -o pca9685_servo pca9685_servo.c -lpthread
echo "=== 编译完成 ==="
ls -la pca9685_servo
