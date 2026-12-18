#!/bin/bash
# Downloads and builds the optional dependencies into third_party/:
#   - libjpeg-turbo 3.1.2 (static, with SIMD): reference for the tests and benchmarks,
#     optional fallback decoder for nitroview (make TURBOJPEG=1; macOS: x86_64 + arm64 in one library)
#   - nasm (needed to build libjpeg-turbo's SIMD code) and cmake (via pip), locally
#   - stb_image.h and wuffs (only for the decoder comparison in bench/bench)
#   - lunasvg (MIT, with its plutovg): SVG rendering in nitroview
#   - libcdr (LibreOffice's, with patches/libcdr/: our fixes not upstream yet) + librevenge (MPL-2.0),
#     lcms2 (MIT) and the boost headers: CorelDRAW drawings in nitroview (sources only; the
#     Makefile compiles them)
#   - libvisio (LibreOffice's, with patches/libvisio/: iconv instead of ICU and two of upstream's changes
#     taken back, MPL-2.0) and libxml2 (MIT, its XML
#     reader only, configured by patches/libxml2/): Visio drawings, through the same code
#   - pdfparse3 (MIT, github.com/gereoffy/pdfparse3): its C++ object layer (pdfparse3.cpp, pdfcrypt.c),
#     the PDF files' objects for nitropdf
#   - FreeType (FreeType License, BSD-like): the outlines of the fonts PDFs embed (nitropdf; sources
#     only, the Makefile compiles the modules patches/freetype/ftmodule.h lists)
#   - Brotli (MIT): its decoder, for the WOFF2 fonts FreeType reads (nitrotype; sources only, the
#     Makefile compiles c/common and c/dec)
#   - Zstandard (BSD): its decoder, for the EPS files of Illustrator 24 and later (nitroai; sources
#     only, the Makefile compiles the decoder's part of lib/common and lib/decompress)
#   - draw.io's stencil libraries (Apache-2.0; not for Atlassian products): the general-purpose ones
#     nitrodio draws, by scripts/gen-drawio-stencils.py (python3) into drawio/nitrodio_stencils.h;
#     DRAWIO_STENCILS=lib,lib,... (or all) builds in others
#   - SDL3 (static): the Linux viewer's window (SDL=0 skips it)
#   - zlib-ng (zlib license, static, zlib-compatible API; cmake): zlib for the builds whose system
#     has none, the portable Linux build (built on Linux) and, with WINCC=..., the Windows viewer
#     (third_party/zlib-ng-win); its inflate is about twice as fast as stock zlib's
#   - dav1d (static, BSD-2-Clause, VideoLAN): the AV1 decoder for AVIF images (DAV1D=0 skips it);
#     built with meson + ninja (pip, in third_party/tools/venv) and nasm; with WINCC=path/to/
#     x86_64-w64-mingw32-clang (as for make windows) also for the Windows viewer (third_party/dav1d-win)
# Nothing is installed system-wide.
set -euo pipefail
# (a step that stops it says where: the builds' own output goes to /dev/null)
trap 'echo "get-deps.sh: stopped at line $LINENO (exit $?)" >&2' ERR
cd "$(dirname "$0")/.."
mkdir -p third_party && cd third_party
TP=$PWD
LJT_VER=3.1.2
NASM_VER=3.02   # (3.01+: Mach-O objects with their platform, see macho-min.asm below)
LUNASVG_COMMIT=4c7ed7ad6520bf17c574a3ba6c1d1ce7888a7fc0   # 2026-11-20, github.com/gereoffy/lunasvg (and in packaging/flatpak/*.json, with its sha256)
LIBCDR_COMMIT=a6b13cf12b4810b637ba75d186f106ca92d2eb07    # 2026-12-10, libcdr 0.1.11, github.com/LibreOffice/libcdr + patches/libcdr/ (and in packaging/flatpak/*.json, with its sha256)
LIBVISIO_COMMIT=6b72d92a145214895844e3fbbc898298735e17a9  # 2026-12-17, github.com/LibreOffice/libvisio + patches/libvisio/ (and in packaging/flatpak/*.json, with its sha256)
PDFPARSE3_COMMIT=ba99ecda6fd36bf17dc16d35fcc640d2db7cab9e  # 2026-11-25, github.com/gereoffy/pdfparse3 (and in packaging/flatpak/*.json)
LIBXML2_VER=2.15.4
FREETYPE_VER=2.15.0   # (also in packaging/flatpak/*.json, with its sha256)
BROTLI_VER=1.2.1      # (also in packaging/flatpak/*.json, with its sha256)
ZSTD_VER=1.6.0        # (also in packaging/flatpak/*.json, with its sha256)
LIBREVENGE_VER=0.0.7   # (these three: also in packaging/flatpak/*.json, with their sha256)
LCMS2_VER=2.20
ZLIBNG_VER=2.3.3    # (only for the Windows and the portable Linux build: macOS and Linux have a zlib)
MIMALLOC_VER=2.5.5
BOOST_VER=1.93.0
SDL_VER=3.4.22
DAV1D_VER=1.5.5   # (macOS: universal since nitroview.app uses it too; also in packaging/flatpak/*.json, with its sha256)
MACOS_MIN=11.0   # (macOS deployment target of every library; the Makefile's MAC_MIN too)
JOBS=$(sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || echo 8)

if [ ! -f stb_image.h ]; then
  curl -fsSL -o stb_image.h https://raw.githubusercontent.com/nothings/stb/master/stb_image.h
fi
if [ ! -f wuffs.c ]; then
  curl -fsSL -o wuffs.c https://raw.githubusercontent.com/google/wuffs/main/release/c/wuffs-unsupported-snapshot.c
fi

# SVG: lunasvg (with its copy of plutovg) from our fork (the fixes nitroview needs, one commit
# each: github.com/gereoffy/lunasvg)
if [ ! -f lunasvg/.stamp-$LUNASVG_COMMIT ]; then
  rm -rf lunasvg lunasvg-$LUNASVG_COMMIT
  curl -fsSL -o lunasvg.tar.gz https://github.com/gereoffy/lunasvg/archive/$LUNASVG_COMMIT.tar.gz
  tar xf lunasvg.tar.gz && rm lunasvg.tar.gz
  mv lunasvg-$LUNASVG_COMMIT lunasvg
  touch lunasvg/.stamp-$LUNASVG_COMMIT
fi

# CorelDRAW: LibreOffice's libcdr (it took the fixes nitroview needs from our fork,
# github.com/gereoffy/libcdr, now archived) + patches/libcdr/ (the fixes not upstream yet, one
# git format-patch file each, applied in order; re-applied when they change), librevenge +
# patches/librevenge.patch (re-applied when the patch changes), lcms2, and the boost headers
# (only boost/: libcdr and librevenge use header-only parts). No ICU: the Makefile compiles libcdr
# without WITH_ICU, so its code pages go through iconv (MultiByteToWideChar on Windows).
LIBCDR_STAMP=$LIBCDR_COMMIT-$(cat ../patches/libcdr/*.patch | cksum | cut -d' ' -f1)
if [ ! -f libcdr/.stamp-$LIBCDR_STAMP ]; then
  rm -rf libcdr libcdr-$LIBCDR_COMMIT
  curl -fsSL -o libcdr.tar.gz https://github.com/LibreOffice/libcdr/archive/$LIBCDR_COMMIT.tar.gz
  tar xf libcdr.tar.gz && rm libcdr.tar.gz
  (cd libcdr-$LIBCDR_COMMIT && for p in ../../patches/libcdr/*.patch; do patch -p1 -s < "$p"; done)
  mv libcdr-$LIBCDR_COMMIT libcdr
  touch libcdr/.stamp-$LIBCDR_STAMP
fi
# PDF: pdfparse3's C++ object layer (the parser, its tests and its python original live there)
if [ ! -f pdfparse3/.stamp-$PDFPARSE3_COMMIT ]; then
  rm -rf pdfparse3 pdfparse3-$PDFPARSE3_COMMIT
  curl -fsSL -o pdfparse3.tar.gz https://github.com/gereoffy/pdfparse3/archive/$PDFPARSE3_COMMIT.tar.gz
  tar xf pdfparse3.tar.gz && rm pdfparse3.tar.gz
  mv pdfparse3-$PDFPARSE3_COMMIT pdfparse3
  touch pdfparse3/.stamp-$PDFPARSE3_COMMIT
fi
# FreeType: the sources of its release tag (only the modules nitropdf needs are compiled)
if [ ! -f freetype/.stamp-$FREETYPE_VER ]; then
  FT_TAG=VER-$(echo $FREETYPE_VER | tr . -)
  rm -rf freetype freetype-$FT_TAG
  curl -fsSL -o freetype.tar.gz https://github.com/freetype/freetype/archive/refs/tags/$FT_TAG.tar.gz
  tar xf freetype.tar.gz && rm freetype.tar.gz
  mv freetype-$FT_TAG freetype
  touch freetype/.stamp-$FREETYPE_VER
fi
# Brotli: the sources of its release tag (the decoder alone is compiled)
if [ ! -f brotli/.stamp-$BROTLI_VER ]; then
  rm -rf brotli brotli-$BROTLI_VER
  curl -fsSL -o brotli.tar.gz https://github.com/google/brotli/archive/refs/tags/v$BROTLI_VER.tar.gz
  tar xf brotli.tar.gz && rm brotli.tar.gz
  mv brotli-$BROTLI_VER brotli
  touch brotli/.stamp-$BROTLI_VER
fi
# Zstandard: the sources of its release (the decoder alone is compiled)
if [ ! -f zstd/.stamp-$ZSTD_VER ]; then
  rm -rf zstd zstd-$ZSTD_VER
  curl -fsSL -o zstd.tar.gz https://github.com/facebook/zstd/releases/download/v$ZSTD_VER/zstd-$ZSTD_VER.tar.gz
  tar xf zstd.tar.gz && rm zstd.tar.gz
  mv zstd-$ZSTD_VER zstd
  touch zstd/.stamp-$ZSTD_VER
fi
# draw.io's stencil libraries (shape=mxgraph.<library>.<name>): drawio/nitrodio_stencils.h, made from its stencil bundle
# (downloaded once) by scripts/gen-drawio-stencils.py; DRAWIO_STENCILS=basic,electrical,... (or all) picks the libraries
python3 ../scripts/gen-drawio-stencils.py "${DRAWIO_STENCILS:-}"
LIBREVENGE_STAMP=$LIBREVENGE_VER-$(cksum < ../patches/librevenge.patch | cut -d' ' -f1)
if [ ! -f librevenge/.stamp-$LIBREVENGE_STAMP ]; then
  rm -rf librevenge librevenge-$LIBREVENGE_VER
  curl -fsSL -o librevenge.tar.bz2 https://dev-www.libreoffice.org/src/librevenge-$LIBREVENGE_VER.tar.bz2
  tar xf librevenge.tar.bz2 && rm librevenge.tar.bz2
  (cd librevenge-$LIBREVENGE_VER && patch -p1 -s < ../../patches/librevenge.patch)
  mv librevenge-$LIBREVENGE_VER librevenge
  touch librevenge/.stamp-$LIBREVENGE_STAMP
fi
# Visio: LibreOffice's libvisio (it took the fixes nitroview needs from our fork,
# github.com/gereoffy/libvisio, now archived) + patches/libvisio/ (one git format-patch file each,
# applied in order; re-applied when they change): text through iconv instead of ICU, cropped
# pictures as the whole picture with the shape's box as libvisio:clip-path (nitrocdr crops by it,
# for any picture format; upstream gives fo:clip, bitmaps only), gradient stops in the file's order
# (not libodfgen's). And libxml2's sources + patches/libxml2.patch (the Makefile compiles its XML
# reader with patches/libxml2/'s configuration: no configure run)
LIBVISIO_STAMP=$LIBVISIO_COMMIT-$(cat ../patches/libvisio/*.patch | cksum | cut -d' ' -f1)
if [ ! -f libvisio/.stamp-$LIBVISIO_STAMP ]; then
  rm -rf libvisio libvisio-$LIBVISIO_COMMIT
  curl -fsSL -o libvisio.tar.gz https://github.com/LibreOffice/libvisio/archive/$LIBVISIO_COMMIT.tar.gz
  tar xf libvisio.tar.gz && rm libvisio.tar.gz
  (cd libvisio-$LIBVISIO_COMMIT && for p in ../../patches/libvisio/*.patch; do patch -p1 -s < "$p"; done)
  mv libvisio-$LIBVISIO_COMMIT libvisio
  touch libvisio/.stamp-$LIBVISIO_STAMP
fi
LIBXML2_STAMP=$LIBXML2_VER-$(cksum < ../patches/libxml2.patch | cut -d' ' -f1)
if [ ! -f libxml2/.stamp-$LIBXML2_STAMP ]; then
  rm -rf libxml2 libxml2-$LIBXML2_VER
  curl -fsSL -o libxml2.tar.xz https://download.gnome.org/sources/libxml2/${LIBXML2_VER%.*}/libxml2-$LIBXML2_VER.tar.xz
  tar xf libxml2.tar.xz && rm libxml2.tar.xz
  (cd libxml2-$LIBXML2_VER && patch -p1 -s < ../../patches/libxml2.patch)
  mv libxml2-$LIBXML2_VER libxml2
  touch libxml2/.stamp-$LIBXML2_STAMP
fi
if [ ! -f lcms2/.version-$LCMS2_VER ]; then
  rm -rf lcms2 lcms2-$LCMS2_VER
  curl -fsSL -o lcms2.tar.gz https://dev-www.libreoffice.org/src/lcms2-$LCMS2_VER.tar.gz
  tar xf lcms2.tar.gz && rm lcms2.tar.gz
  mv lcms2-$LCMS2_VER lcms2
  touch lcms2/.version-$LCMS2_VER
fi
rm -rf zlib   # (stock zlib, before zlib-ng)
# mimalloc: the allocator of the vector drawings' code, libnitrovec (C++ new / delete)
if [ ! -f mimalloc/.version-$MIMALLOC_VER ]; then
  rm -rf mimalloc mimalloc-$MIMALLOC_VER
  curl -fsSL -o mimalloc.tar.gz https://github.com/microsoft/mimalloc/archive/refs/tags/v$MIMALLOC_VER.tar.gz
  tar xf mimalloc.tar.gz && rm mimalloc.tar.gz
  mv mimalloc-$MIMALLOC_VER mimalloc
  touch mimalloc/.version-$MIMALLOC_VER
fi
if [ ! -f boost/.version-$BOOST_VER ]; then
  B=boost_${BOOST_VER//./_}
  rm -rf boost $B
  curl -fsSL -o boost.tar.bz2 https://archives.boost.io/release/$BOOST_VER/source/$B.tar.bz2
  tar xf boost.tar.bz2 $B/boost && rm boost.tar.bz2
  mkdir boost && mv $B/boost boost/boost && rm -rf $B
  touch boost/.version-$BOOST_VER
fi

if [ ! -f tools/nasm/.version-$NASM_VER ]; then
  rm -rf tools/nasm
  curl -fsSL -o nasm.tar.xz https://www.nasm.us/pub/nasm/releasebuilds/$NASM_VER/nasm-$NASM_VER.tar.xz
  tar xf nasm.tar.xz && rm nasm.tar.xz
  (cd nasm-$NASM_VER && ./configure -q --prefix="$TP/tools/nasm" && make -j"$JOBS" -s && make install -s)
  rm -rf nasm-$NASM_VER
  touch tools/nasm/.version-$NASM_VER
fi
# macOS: NASM's objects say which platform they are for (else the linker warns about each one,
# "no platform load command found"), pre-included by libjpeg-turbo's and dav1d's builds
NASM_MACHO=$TP/tools/nasm/macho-min.asm
echo "%pragma macho build_version macos, ${MACOS_MIN%%.*}, ${MACOS_MIN#*.}" > "$NASM_MACHO"

CMAKE=$(command -v cmake || true)
if [ -z "$CMAKE" ]; then
  [ -x tools/py/bin/cmake ] || python3 -m pip install -q --target tools/py cmake
  CMAKE=$(find "$TP/tools/py" -path '*data/bin/cmake' -type f | head -1)
fi

# zlib-ng into $TP/$1 (static, the zlib API; its SIMD code chosen at run time, so a portable build
# keeps working on any CPU); $2...: cmake options (a cross compiler)
build_zlibng() {
  [ -d zlib-ng-$ZLIBNG_VER ] || { curl -fsSL -o zlib-ng.tar.gz https://github.com/zlib-ng/zlib-ng/archive/refs/tags/$ZLIBNG_VER.tar.gz &&
                                   tar xf zlib-ng.tar.gz && rm zlib-ng.tar.gz; }
  local P=$1; shift
  rm -rf "$P"
  (cd zlib-ng-$ZLIBNG_VER && rm -rf build-$P &&
   "$CMAKE" -S . -B build-$P -DCMAKE_BUILD_TYPE=Release -DZLIB_COMPAT=ON -DBUILD_SHARED_LIBS=OFF -DBUILD_TESTING=OFF \
     -DWITH_NATIVE_INSTRUCTIONS=OFF -DCMAKE_INSTALL_PREFIX="$TP/$P" -DCMAKE_INSTALL_LIBDIR=lib "$@" >/dev/null &&
   "$CMAKE" --build build-$P -j"$JOBS" >/dev/null &&
   "$CMAKE" --install build-$P >/dev/null)
  touch "$P/.version-$ZLIBNG_VER"
}
if [ "$(uname -s)" != Darwin ] && [ ! -f zlib-ng/.version-$ZLIBNG_VER ]; then
  build_zlibng zlib-ng
fi
if [ -n "${WINCC:-}" ] && [ ! -f zlib-ng-win/.version-$ZLIBNG_VER ]; then
  WINBIN=$(dirname "$(command -v "$WINCC")")
  build_zlibng zlib-ng-win -DCMAKE_SYSTEM_NAME=Windows -DCMAKE_SYSTEM_PROCESSOR=x86_64 -DCMAKE_C_COMPILER="$(command -v "$WINCC")" \
    -DCMAKE_AR="$WINBIN/llvm-ar" -DCMAKE_RANLIB="$WINBIN/llvm-ranlib" -DCMAKE_RC_COMPILER="$WINBIN/x86_64-w64-mingw32-windres"
fi
rm -rf zlib-ng-$ZLIBNG_VER

# libjpeg-turbo for one architecture into $TP/$2 (static, with its SIMD code)
build_ljt() {   # arch prefix
  local A=$1 P=$2 CPU PROC
  case $A in
    x86_64) PROC=x86_64; CPU=$([ "$(uname -s)" = Darwin ] && echo "-march=x86-64-v3" || echo "-march=native") ;;
    arm64|aarch64) PROC=aarch64; CPU=$([ "$(uname -s)" = Darwin ] && echo "-mcpu=apple-m1" || echo "-mcpu=native") ;;
    *) PROC=$A; CPU="" ;;
  esac
  local MAC=() NASM=()
  [ "$PROC" = x86_64 ] && NASM=(-DCMAKE_ASM_NASM_COMPILER="$TP/tools/nasm/bin/nasm")   # (the SIMD code of x86 only)
  [ "$(uname -s)" = Darwin ] && MAC=(-DCMAKE_OSX_ARCHITECTURES="$A" -DCMAKE_SYSTEM_PROCESSOR="$PROC" -DCMAKE_OSX_DEPLOYMENT_TARGET=$MACOS_MIN)
  [ "$(uname -s)" = Darwin ] && [ "$PROC" = x86_64 ] && NASM+=(-DCMAKE_ASM_NASM_FLAGS="-P$NASM_MACHO")
  [ -d libjpeg-turbo-$LJT_VER ] || {
    curl -fsSL -o ljt.tar.gz https://github.com/libjpeg-turbo/libjpeg-turbo/releases/download/$LJT_VER/libjpeg-turbo-$LJT_VER.tar.gz
    tar xf ljt.tar.gz
  }
  (cd libjpeg-turbo-$LJT_VER && rm -rf build-$A &&
   "$CMAKE" -S . -B build-$A -DCMAKE_BUILD_TYPE=Release -DENABLE_SHARED=OFF -DCMAKE_POLICY_DEFAULT_CMP0219=OLD "${MAC[@]}" ${NASM[@]+"${NASM[@]}"} \
     -DCMAKE_INSTALL_PREFIX="$TP/$P" -DCMAKE_INSTALL_LIBDIR=lib \
     -DCMAKE_C_FLAGS="-O3 $CPU" -DCMAKE_POLICY_VERSION_MINIMUM=3.5 >/dev/null &&
   "$CMAKE" --build build-$A -j"$JOBS" >/dev/null &&
   "$CMAKE" --install build-$A >/dev/null)
}

if [ "$(uname -s)" = Darwin ]; then
  # macOS: both architectures in one (universal) library, for the universal nitroview.app
  if [ ! -f ljt/.universal-macos$MACOS_MIN-nasm$NASM_VER ]; then   # (older versions built only the host architecture)
    build_ljt x86_64 ljt-x86_64
    build_ljt arm64 ljt-arm64
    rm -rf ljt && cp -R ljt-x86_64 ljt
    for L in libturbojpeg.a libjpeg.a; do
      lipo -create ljt-x86_64/lib/$L ljt-arm64/lib/$L -output ljt/lib/$L
    done
    touch ljt/.universal-macos$MACOS_MIN-nasm$NASM_VER
  fi
elif [ ! -f ljt/lib/libturbojpeg.a ]; then
  build_ljt "$(uname -m)" ljt
fi

# SDL3 (zlib license, static): the window, input and OpenGL context of the Linux viewer
# (make sdl; on macOS only for testing it). Video, events and the file dialog only. Linux needs
# the development packages of the window systems it supports (SDL loads them at run time):
#   apt install libx11-dev libxext-dev libxrandr-dev libxcursor-dev libxi-dev libxfixes-dev libxss-dev libxtst-dev \
#     libwayland-dev libxkbcommon-dev wayland-protocols libdecor-0-dev libegl-dev libgl-dev libdbus-1-dev
if [ "${SDL:-1}" = 1 ] && [ ! -f sdl3/.version-$SDL_VER ]; then
  rm -rf sdl3 SDL3-$SDL_VER
  curl -fsSL -o sdl3.tar.gz https://github.com/libsdl-org/SDL/releases/download/release-$SDL_VER/SDL3-$SDL_VER.tar.gz
  tar xf sdl3.tar.gz && rm sdl3.tar.gz
  MAC=()
  [ "$(uname -s)" = Darwin ] && MAC=(-DCMAKE_OSX_DEPLOYMENT_TARGET=$MACOS_MIN)
  (cd SDL3-$SDL_VER &&
   "$CMAKE" -S . -B build -DCMAKE_BUILD_TYPE=Release -DSDL_SHARED=OFF -DSDL_STATIC=ON -DSDL_TEST_LIBRARY=OFF \
     -DSDL_TESTS=OFF -DSDL_EXAMPLES=OFF -DSDL_AUDIO=OFF -DSDL_CAMERA=OFF -DSDL_JOYSTICK=OFF -DSDL_HAPTIC=OFF \
     -DSDL_HIDAPI=OFF -DSDL_SENSOR=OFF -DSDL_POWER=OFF -DSDL_GPU=OFF -DSDL_RENDER=OFF -DSDL_VULKAN=OFF "${MAC[@]}" \
     -DCMAKE_INSTALL_PREFIX="$TP/sdl3" -DCMAKE_INSTALL_LIBDIR=lib >/dev/null &&
   "$CMAKE" --build build -j"$JOBS" >/dev/null &&
   "$CMAKE" --install build >/dev/null)
  rm -rf SDL3-$SDL_VER
  touch sdl3/.version-$SDL_VER
fi
# dav1d: AV1 decoding for AVIF (nitroavif); meson + ninja from pip, in a virtual environment of their own.
# macOS: x86_64 + arm64 in one (universal) library, for the universal nitroview.app
build_dav1d() {   # into $TP/$1; $2: meson cross file (macOS, Windows) or none
  (cd dav1d-$DAV1D_VER && export PATH="$TP/tools/nasm/bin:$TP/tools/venv/bin:$PATH" &&
   rm -rf build && meson setup build ${2:+--cross-file "$2"} --buildtype=release --default-library=static -Denable_tools=false \
     -Denable_tests=false -Denable_examples=false --prefix="$TP/$1" --libdir=lib >/dev/null &&
   meson install -C build >/dev/null)
}
dav1d_source() {
  [ -x tools/venv/bin/meson ] || { python3 -m venv tools/venv && tools/venv/bin/pip install -q meson ninja; }
  if [ ! -d dav1d-$DAV1D_VER ]; then
    curl -fsSL -o dav1d.tar.xz https://downloads.videolan.org/pub/videolan/dav1d/$DAV1D_VER/dav1d-$DAV1D_VER.tar.xz
    tar xf dav1d.tar.xz && rm dav1d.tar.xz
  fi
}
DAV1D_STAMP=dav1d/.version-$DAV1D_VER$([ "$(uname -s)" != Darwin ] || echo "-macos$MACOS_MIN-nasm$NASM_VER")
if [ "${DAV1D:-1}" = 1 ] && [ ! -f "$DAV1D_STAMP" ]; then
  rm -rf dav1d dav1d-x86_64 dav1d-arm64
  dav1d_source
  if [ "$(uname -s)" = Darwin ]; then
    for A in x86_64 arm64; do
      F=$([ $A = arm64 ] && echo aarch64 || echo x86_64)
      cat > dav1d-$DAV1D_VER/$A.cross <<EOT
[binaries]
c = ['clang', '-arch', '$A', '-mmacosx-version-min=$MACOS_MIN']
nasm = ['$TP/tools/nasm/bin/nasm', '-P$NASM_MACHO']
ar = 'ar'
strip = 'strip'
[built-in options]
c_link_args = ['-arch', '$A', '-mmacosx-version-min=$MACOS_MIN']
[host_machine]
system = 'darwin'
cpu_family = '$F'
cpu = '$F'
endian = 'little'
EOT
      build_dav1d dav1d-$A "$TP/dav1d-$DAV1D_VER/$A.cross"
    done
    cp -R dav1d-x86_64 dav1d
    lipo -create dav1d-x86_64/lib/libdav1d.a dav1d-arm64/lib/libdav1d.a -output dav1d/lib/libdav1d.a
    rm -rf dav1d-x86_64 dav1d-arm64
  else
    build_dav1d dav1d
  fi
  touch "$DAV1D_STAMP"
fi
if [ "${DAV1D:-1}" = 1 ] && [ -n "${WINCC:-}" ] && [ ! -f dav1d-win/.version-$DAV1D_VER ]; then
  WINBIN=$(dirname "$(command -v "$WINCC")")
  rm -rf dav1d-win
  dav1d_source
  cat > dav1d-$DAV1D_VER/win.cross <<EOT
[binaries]
c = '$(command -v "$WINCC")'
ar = '$WINBIN/llvm-ar'
strip = '$WINBIN/llvm-strip'
windres = '$WINBIN/x86_64-w64-mingw32-windres'
[properties]
needs_exe_wrapper = true
[host_machine]
system = 'windows'
cpu_family = 'x86_64'
cpu = 'x86_64'
endian = 'little'
EOT
  build_dav1d dav1d-win "$TP/dav1d-$DAV1D_VER/win.cross"
  touch dav1d-win/.version-$DAV1D_VER
fi
rm -rf dav1d-$DAV1D_VER

echo "dependencies ready in third_party/ (libjpeg-turbo $LJT_VER, stb_image, wuffs, lunasvg, libcdr, libvisio, pdfparse3, FreeType $FREETYPE_VER, Brotli $BROTLI_VER, Zstandard $ZSTD_VER, draw.io stencils$([ -f zlib-ng/.version-$ZLIBNG_VER ] || [ -f zlib-ng-win/.version-$ZLIBNG_VER ] && echo ", zlib-ng $ZLIBNG_VER")$([ "${SDL:-1}" = 1 ] && echo ", SDL $SDL_VER")$([ "${DAV1D:-1}" = 1 ] && echo ", dav1d $DAV1D_VER"))"
