AUTOBUILD_CONFIGURE_EXTRA="${AUTOBUILD_CONFIGURE_EXTRA:-} --arch=armhf"
# x264 builds for ARMv7 with NEON, unless the CPU or FPU is set explicitly
EXTRA_X264_CFLAGS="${EXTRA_X264_CFLAGS:-} -march=armv6 -mfpu=vfp"
# x265 derives the target from uname, which reports aarch64 in 32-bit containers on ARM64 hosts
EXTRA_X265_CMAKE_OPTS="${EXTRA_X265_CMAKE_OPTS:-} -DCMAKE_SYSTEM_NAME=Linux -DCMAKE_SYSTEM_PROCESSOR=armv6l"
export LIBTHEORA_HOST='--build=arm-linux-gnueabihf --host=arm-linux-gnueabihf' # needed due to too old config.guess in libtheora-1.2.0alpha1 source tree
