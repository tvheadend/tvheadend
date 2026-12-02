# ccache 4.2-1 from Raspbian Bullseye dies with SIGBUS on arm64 kernels: its xxHash code does an unaligned ldrd,
# which is not fixed up for 32-bit processes there. The Raspberry Pi archive has a fixed 4.2-1+rpt1, Raspbian not.
AUTOBUILD_CONFIGURE_EXTRA="${AUTOBUILD_CONFIGURE_EXTRA:-} --disable-libx265_static --disable-libx265 --disable-ccache"
source Autobuild/armv6l.sh
source Autobuild/bullseye.sh
