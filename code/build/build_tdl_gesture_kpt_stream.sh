#!/bin/bash
# 编译 tdl_gesture_kpt_stream：关键点手势识别(手检→21关键点→9类)手势识别 + 软编码 MJPEG 推流
# sample_common_*.c 静态编译进主程序(mjpeg_stream_sw 验证过的模式)，避免 libsample.so 重依赖
set -e
OUT=/home/oooa/Milk-V-Duo/build_out/gc2083
mkdir -p "$OUT"

SDK=/home/oooa/Milk-V-Duo/b_plan/01_sdk/sophpi/tdl_sdk/install/CV181X
MW=/home/oooa/Milk-V-Duo/b_plan/01_sdk/sophpi/cvi_mpi
GXX=/home/oooa/Milk-V-Duo/ai/host-tools/gcc/riscv64-linux-musl-x86_64/bin/riscv64-unknown-linux-musl-g++
GCC=/home/oooa/Milk-V-Duo/ai/host-tools/gcc/riscv64-linux-musl-x86_64/bin/riscv64-unknown-linux-musl-gcc

CFLAGS="-Os -march=rv64imafdcv0p7xthead -mcmodel=medany -mabi=lp64d -fPIC \
  -D__CV181X__ -DOS_IS_LINUX -DSENSOR_GCORE_GC2083 \
  -I$SDK/include -I$SDK/include/c_apis -I$SDK/include/nn \
  -I$SDK/sample/tpu/include \
  -I$SDK/sample/utils/include \
  -I$SDK/sample/3rd/opencv/include \
  -I$MW/include -I$MW/include/isp/cv181x -I$MW/include/linux \
  -I$MW/component/isp/common -I$MW/component/panel/cv181x -I$MW/3rdparty/inih \
  -I$MW/sample/common"

echo "########## 编译 sample_common (gcc, C) ##########"
OBJS=""
common="\
  $MW/sample/common/sample_common_sys.c \
  $MW/sample/common/sample_common_platform.c \
  $MW/sample/common/sample_common_vi.c \
  $MW/sample/common/sample_common_vpss.c \
  $MW/sample/common/sample_common_isp.c \
  $MW/sample/common/sample_common_vo.c \
  $MW/sample/common/sample_common_bin.c \
  $MW/sample/common/sample_common_peripheral.c \
  $MW/sample/common/sample_common_sensor.c"
for c in $common; do
  base=$(basename "$c" .c); echo "  [gcc] $base.c"
  $GCC $CFLAGS -c "$c" -o "$OUT/gest_$base.o"
  OBJS="$OBJS $OUT/gest_$base.o"
done

echo "########## 编译 tdl_gesture_kpt_stream.c (g++) ##########"
# 主程序用 -O2: 量化/DFL解码/送显拷贝等热循环在 -Os 下明显变慢(#261)
$GXX $(echo "$CFLAGS" | sed 's/-Os/-O2/') -c /home/oooa/Milk-V-Duo/tdl_gesture_kpt_stream.c -o "$OUT/gest_tdl_kpt_stream.o"
OBJS="$OBJS $OUT/gest_tdl_kpt_stream.o"

echo "########## 链接 ##########"
$GXX -o "$OUT/tdl_gesture_kpt_stream" $OBJS \
  -Wl,-dynamic-linker,/lib/ld-musl-riscv64v0p7_xthead.so.1 \
  -L$SDK/lib -L$SDK/sample/utils/lib -L$SDK/sample/3rd/opencv/lib \
  -L$SDK/sample/3rd/zlib/lib -L$SDK/sample/cvi_rtsp/lib \
  -L$MW/lib -L$MW/lib/3rd -L$SDK/sample/tpu/lib -L$SDK/sample/cvi_mpi/lib \
  -Wl,--start-group \
    -ltdl_core \
    $SDK/sample/utils/lib/libtdl_utils.a \
  -Wl,--end-group \
  -lopencv_core -lopencv_imgproc -lopencv_imgcodecs \
  -lsys -lvi -lvo -lvpss -lgdc -lrgn -lini -lsns_full -lsns_gc2083 -lisp -lisp_algo \
  -lae -laf -lawb -lcvi_bin -lcvi_bin_isp -lmisc -lvenc -lvdec -lcvi_ive \
  -lcviruntime -lcvikernel -lcnpy -latomic -lz -lcvi_rtsp \
  -Wl,-rpath,/mnt/system/lib:/mnt/system/usr/lib:/mnt/system/usr/lib/3rd:/mnt/data \
  -lpthread -ldl -lm -lstdc++ 2>&1 | tail -15
echo "BUILD_EXIT=${PIPESTATUS[0]}"
ls -la "$OUT/tdl_gesture_kpt_stream" 2>&1