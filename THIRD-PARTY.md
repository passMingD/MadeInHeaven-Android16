# Third-party provenance

The offline builder incorporates the following assets. Exact downloaded file URLs and SHA-256 are pinned in builder/assets.json.

- CPython for Android 3.14.11, PSF license; official release and source:
  https://www.python.org/downloads/release/python-31411/ .
- AOSP Clang/LLD r416183b (12.0.5 build 7284624), libc++ and resources (Apache 2.0 with LLVM
  exception), plus libxml2 (MIT). The four runtime files and builtin include tree come directly from the
  AOSP Android 12 release commit recorded in builder/assets.json:
  https://android.googlesource.com/platform/prebuilts/clang/host/linux-x86/+/3f17560d9bd078537f29294c2bcf80b591821a09/clang-r416183b/ .
  Gitiles transmits single blobs in Base64; build verifies the decoded file.
  Toolchain sources:
  https://android.googlesource.com/toolchain/llvm-project/+/c935d99d7cf2016289302412d708641d52d2f7ee/ .
- Debian Bookworm QEMU 7.2 (GPL-2.0 and other component licenses), glibc 2.36 (LGPL and other),
  GCC libgcc (GPL with Runtime Library Exception), zlib:
  https://sources.debian.org/src/qemu/ ,
  https://sources.debian.org/src/glibc/ ,
  https://sources.debian.org/src/gcc-12/ ,
  https://sources.debian.org/src/zlib/ .
  Package versions and corresponding Debian pool URLs are in builder/assets.json.
- LZ4 1.10.0, BSD library / GPL-2.0 command line:
  https://github.com/lz4/lz4/tree/v1.10.0 .
- pyelftools 0.33 (public domain) and vmlinux-to-elf 1.0 (GPL-3.0):
  https://github.com/eliben/pyelftools/tree/v0.33 and https://github.com/marin-m/vmlinux-to-elf .
- The MadeInHeaven UI/audio and loader are recompiled from the C/Java
  sources in src and third_party at each host build. No published capsule
  or precompiled MadeInHeaven executable is a build input. Android SDK/NDK
  and JDK prerequisites are described in Android构建说明.md.
