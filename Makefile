# jpeg-nitro: nitroview (fast image viewer for macOS, Windows and Linux) + the parallel decoders it is
# built on (libnitro: JPEG, PNG, PSD, HEIC, DNG, WebP, TIFF, AVIF; libnitrovec: the vector drawings)
#
#   make                 nitroview; JPEGs nitrojpeg can't decode (damaged, CMYK ...) go to ImageIO
#   make TURBOJPEG=1     with libjpeg-turbo (third_party/ljt, see scripts/get-deps.sh) as their
#                        decoder before ImageIO, and --selftest
#   make DAV1D=0         no dav1d: AVIF is decoded by ImageIO (with dav1d - scripts/get-deps.sh - nitroavif is ~3x faster)
#   make NITROHEVC=1     with nitrohevc, our own HEVC decoder, for HEIC photos. Off by default: HEVC is
#                        covered by patents that need a licence, which the binaries we distribute don't
#                        have. Without it HEIC goes to the system: VideoToolbox on macOS (nitroheic),
#                        WIC on Windows (Microsoft's HEVC extension), GTK's loaders in the GNOME viewer;
#                        the SDL viewer has none. With it every viewer uses nitrohevc (macOS too,
#                        VideoToolbox left out)
#   make WUFFS=1         with Wuffs (third_party/wuffs.c) for interlaced PNGs before ImageIO (nitropng
#                        decodes all others)
#   make NITROVEC=0      no vector drawings (SVG, DXF / DWG, WMF / EMF, CorelDRAW, Visio, draw.io, OpenStreetMap, PDF): their
#                        libraries from scripts/get-deps.sh (lunasvg, libcdr, libvisio, librevenge, lcms2,
#                        libxml2, pdfparse3, FreeType) and our readers over them are left out (libnitrovec.a holds nothing then)
#   make MIMALLOC=0      the vector drawings' code with the system malloc, not mimalloc
#   make app             nitroview.app bundle, so the Finder can open images with it: universal
#                        (x86_64 + arm64, macOS 11+); MAC_ARCHS=x86_64 for one architecture only
#   make zip / make dmg  nitroview.zip / nitroview.dmg (drag to Applications) of the app
#   make dmg notarize SIGN_ID="Developer ID Application: Name (TEAMID)" NOTARY_PROFILE=name
#                        signed with a Developer ID and notarized by Apple: opens without a
#                        Gatekeeper warning (once: xcrun notarytool store-credentials name ...)
#   make tools           benchmarks and tests (need scripts/get-deps.sh first)
#   make lib             build/libnitro.a: the decoders (JPEG, PNG, PSD, HEIC, DNG, WebP, TIFF, JPEG 2000; AVIF with
#                        dav1d) and nitro_load (file -> decoded image) as one static library. The viewers
#                        link it (built again per target: the app's architectures, Windows, the portable
#                        Linux build); any other program can too, with nitro_os.h's blocks runtime
#   make examples/nitroconvert
#                        the example program on the library: any image it decodes -> a 24-bit BMP
#   make examples/nitrodraw
#                        the one on libnitrovec.a (the vector drawings): a page of any drawing -> a 24-bit BMP
#   make gnome           GNOME/libadwaita viewer: nitroview-gnome (the decoders linked in statically)
#   make sdl             SDL3 + OpenGL viewer for Linux: nitroview-sdl (SDL3 from scripts/get-deps.sh;
#                        builds on macOS too, for testing)
#   make sdl-dist        nitroview-linux-x64.tar.gz: it as one portable file (x86-64-v3, no libstdc++);
#                        on 64-bit ARM (e.g. Asahi Linux on Apple M1 / M2): nitroview-linux-arm64.tar.gz (armv8-a)
#   make flatpak         GNOME 50 Flatpak bundle: nitroview-gnome.flatpak
#   make linux           Linux (also the default there): library + portable tools - nbench,
#                        pngverify, psdverify, the ASan robustness tests, and verify / robust
#                        once scripts/get-deps.sh has built libjpeg-turbo. Needs clang.
#   make windows         cross-compile nitroview.exe (the viewer), bench/nbench.exe and
#                        bench/psdverify.exe for Windows (x64, static, AVX2) with llvm-mingw:
#                        WINCC=path/to/x86_64-w64-mingw32-clang (AVIF with dav1d once
#                        WINCC=... scripts/get-deps.sh built it into third_party/dav1d-win)

LJT        := third_party/ljt
TURBOJPEG  ?= 0
CC         := clang
AR         ?= ar
ARCH       := $(shell uname -m)
# Skylake-family Intel CPUs lose their decoded-uop cache for code where a jump crosses or ends
# at a 32-byte boundary (JCC erratum microcode): the Huffman loops became up to 25% slower
# after edits elsewhere on a Xeon E3-1245 v5. This keeps branches clear; no effect elsewhere.
X86JCC     := -mbranches-within-32B-boundaries
# The maths functions set no errno (nothing reads it): lrintf, sqrtf and the like compile to an instruction instead of a
# call into libm, as they do on macOS, where this is the default. On Linux a mesh shading's pixels spent a tenth of
# their time in lrintf calls.
NOERRNO    := -fno-math-errno
ifeq ($(ARCH),x86_64)
CPUFLAGS   := -march=native $(X86JCC) $(NOERRNO)
else
CPUFLAGS   := -mcpu=native $(NOERRNO)
endif
# extra compiler flags for every build (decoders, viewers, benchmarks), e.g. make -B DEFS=-DLOOK=13
DEFS       ?=
CPUFLAGS   += $(DEFS)
UNAME_S    ?= $(shell uname -s)
COMMA      := ,
ifeq ($(UNAME_S),Darwin)
PORTFLAGS  :=
THREADLIBS :=
else   # the decoders' loop bodies are blocks (see src/nitro_os.h): clang -fblocks
PORTFLAGS  := -fblocks
# (dl: nitro_font loads libfontconfig when there; part of libc since glibc 2.34)
THREADLIBS := -lpthread -ldl
endif
WARN       := -Wall -Wextra -Wno-unused-parameter
CFLAGS     := -O3 $(CPUFLAGS) $(PORTFLAGS) $(WARN)
ASAN       := -O1 -g $(PORTFLAGS) -fsanitize=address,undefined -fno-omit-frame-pointer
# VideoToolbox: nitroheic's HEVC decoding (left out with nitrohevc: make NITROHEVC=1)
VT_FW      := $(if $(filter 1,$(NITROHEVC)),,-framework VideoToolbox -framework CoreMedia -framework CoreVideo)
FRAMEWORKS := -framework Cocoa -framework Metal -framework MetalKit -framework QuartzCore -framework UniformTypeIdentifiers \
              $(VT_FW)
# libnitro: the decoders and nitro_load as one static library, built per target into <dir>/libnitro.a
# (from <dir>/libobj/): build/ for this machine, build/app-<arch>/ for the app's slices, build/dist/
# for the portable Linux build, build/win/ for Windows. With dav1d (DAV1D=1) nitroavif is in it,
# compiled with -DNV_DAV1D; libdav1d.a is linked beside it.
NITROHEVC  ?= 0
LIB_SRC    := src/nitrojpeg.c src/nitropng.c src/nitropsd.c src/nitroheic.c src/nitrodng.c src/nitrowebp.c \
              src/nitrotiff.c src/nitrojpx.c src/nitrojxl.c src/nitrodicom.c src/nitropcx.c src/nitro_load.c src/nitro_convert.c $(if $(filter 1,$(NITROHEVC)),src/nitrohevc.c)
LIB_HDR    := src/nitrojpeg.h src/nitropng.h src/nitropsd.h src/nitroheic.h src/nitrohevc.h src/nitrodng.h src/nitrowebp.h \
              src/nitrotiff.h src/nitrojpx.h src/nitrojxl.h src/nitrodicom.h src/nitropcx.h src/nitroavif.h src/nitro_load.h src/nitro_convert.h src/nitro_os.h src/nitro_num.h src/heif.h src/tiff.h src/jpeg_markers.h src/packbits.h src/nitro_bytes.h src/nitro_pixel.h src/nitro_mq.h
LIB_AVIF    = $(if $(filter 1,$(DAV1D)),src/nitroavif.c)
LIB_DEFS    = $(if $(filter 1,$(DAV1D)),$(DAV1D_DEFS))
HEVC_DEFS  := $(if $(filter 1,$(NITROHEVC)),-DNV_NITROHEVC)
HEVC_NAME  := $(if $(filter 1,$(NITROHEVC)),nitrohevc,$(if $(filter Darwin,$(UNAME_S)),VideoToolbox,the system's))
define nitro_lib   # $(1): the compiler flags (optimisation, CPU, -fblocks ...)
	@rm -rf $(@D)/libobj && mkdir -p $(@D)/libobj
	@echo "compiling libnitro into $@"
	@printf '%s\n' $(LIB_SRC) $(LIB_AVIF) | xargs -n1 -P$(JOBS) sh -c '$(CC) $(1) $(WARN) $(LIB_DEFS) $(HEVC_DEFS) -Isrc -c "$$0" -o $(@D)/libobj/$$(basename "$$0" .c).o'
	@rm -f $@ && $(AR) rcs $@ $(@D)/libobj/*.o
endef
# what the four viewers share beside the library (compiled into each): the prefetching loader; the
# vector drawings come as libnitrovec.a (nitro_vector.h; the viewer's NV_VECTOR when it holds any reader)
VIEWER_SRC := src/nitro_prefetch.c
VIEWER_HDR := src/nitro_prefetch.h src/nitro_view.h src/nitro_help.h src/nitro_vector.h

# GNOME frontend: GtkBuilder template + libadwaita, with the decoders from the static library
# (one self-contained binary: nothing to find at run time).
GNOME_PKGS     := gtk4 libadwaita-1
# (= not :=: pkg-config runs only when the GNOME viewer is built, not on every make)
GNOME_CFLAGS    = $(shell pkg-config --cflags $(GNOME_PKGS) 2>/dev/null)
GNOME_LIBS      = $(shell pkg-config --libs $(GNOME_PKGS) 2>/dev/null)
GNOME_DIR      := src/gnome
GNOME_RES      := build/gnome/nitroview-resources.c
GNOME_SRC      := $(GNOME_DIR)/main.c $(GNOME_DIR)/nitro-window.c $(GNOME_DIR)/nitro-view.c $(GNOME_DIR)/nitro-image.c \
                  $(GNOME_DIR)/nitro-loader.c $(VIEWER_SRC) $(GNOME_RES)
GNOME_HDR      := $(GNOME_DIR)/nitro-window.h $(GNOME_DIR)/nitro-view.h $(GNOME_DIR)/nitro-image.h $(GNOME_DIR)/nitro-loader.h \
                  $(LIB_HDR) $(VIEWER_HDR)
GNOME_BIN      := nitroview-gnome
GNOME_APP_ID   := com.github.gereoffy.nitroview
GNOME_DESKTOP  := build/gnome/$(GNOME_APP_ID).desktop
GNOME_DESKTOP_SOURCE := packaging/gnome/$(GNOME_APP_ID).desktop
GNOME_USER_DATA := $(HOME)/.local/share

FLATPAK_MANIFEST := packaging/flatpak/$(GNOME_APP_ID).json
FLATPAK_BUILD    := build/flatpak
FLATPAK_REPO     := build/flatpak-repo
FLATPAK_BUNDLE   := nitroview-gnome.flatpak

WUFFS      ?= 0
LUNA       := third_party/lunasvg
LIBCDR     := third_party/libcdr
LIBREVENGE := third_party/librevenge
LCMS       := third_party/lcms2
# Visio through the same librevenge painter (nitrocdr), with libxml2's XML reader for libvisio
LIBVISIO   := third_party/libvisio
LIBXML2    := third_party/libxml2
# PDF: pdfparse3's C++ object layer (github.com/gereoffy/pdfparse3) under nitropdf
PDFP       := third_party/pdfparse3
# FreeType: the outlines of the fonts PDFs embed, its modules as patches/freetype/ configures them
FT         := third_party/freetype
# Brotli's decoder: the WOFF2 fonts FreeType reads (nitrotype)
BROTLI     := third_party/brotli
# Zstandard's decoder: the EPS files of Illustrator 24 and later (nitroai)
ZSTD       := third_party/zstd
BOOST      := third_party/boost
# zlib (zlib-ng, built by scripts/get-deps.sh) in the Windows and the portable Linux build (macOS / Linux have one)
ZLIB_WIN   := third_party/zlib-ng-win
ZLIB_DIST  := third_party/zlib-ng
# dav1d (VideoLAN, BSD-2-Clause) for AVIF (nitroavif) in every viewer, once scripts/get-deps.sh built it
DAV1D_DIR  := third_party/dav1d
DAV1D      ?= $(if $(wildcard $(DAV1D_DIR)/lib/libdav1d.a),1,0)
DAV1D_LIB  := $(DAV1D_DIR)/lib/libdav1d.a
DAV1D_DEFS := -DNV_DAV1D -I$(DAV1D_DIR)/include
# the vector drawings (libnitrovec.a): with all of lunasvg, libcdr, librevenge, lcms2, the boost headers,
# libvisio and libxml2 from scripts/get-deps.sh, or without any
NITROVEC   ?= $(if $(and $(wildcard $(LUNA)/include/lunasvg.h),$(wildcard $(LIBCDR)/inc/libcdr/libcdr.h),$(wildcard $(LIBREVENGE)/inc/librevenge/librevenge.h),$(wildcard $(LCMS)/include/lcms2.h),$(wildcard $(BOOST)/boost/optional.hpp),$(wildcard $(LIBVISIO)/inc/libvisio/libvisio.h),$(wildcard $(LIBXML2)/include/libxml/xmlreader.h),$(wildcard $(PDFP)/pdfparse3.h),$(wildcard $(FT)/include/ft2build.h),$(wildcard $(BROTLI)/c/include/brotli/decode.h),$(wildcard $(ZSTD)/lib/zstd.h)),1,0)
# (non-empty with them; no comment on its line: the spaces before one would be part of the value)
VEC        := $(filter 1,$(NITROVEC))
MI         := third_party/mimalloc
MIMALLOC   ?= $(if $(and $(VEC),$(wildcard $(MI)/include/mimalloc-new-delete.h)),1,0)
CXX        := clang++
JOBS       := $(shell sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || echo 8)

ifeq ($(TURBOJPEG),1)
VIEWER_DEFS += -DNV_TURBOJPEG -I$(LJT)/include
VIEWER_LIBS += $(LJT)/lib/libturbojpeg.a -Wl,-w
endif
ifeq ($(WUFFS),1)
VIEWER_DEFS += -DNV_WUFFS
VIEWER_OBJS += build/png_wuffs.o
endif
VIEWER_OBJS += build/libnitrovec.a   # (the vector drawings: their readers with NITROVEC = 1; without them nothing opens)
ifeq ($(NITROVEC),1)
VIEWER_DEFS += -DNV_VECTOR
VIEWER_LIBS += -lz -lc++ -liconv
endif
ifeq ($(DAV1D),1)   # AVIF: nitroavif (in libnitro) with dav1d
VIEWER_DEFS += $(DAV1D_DEFS)
VIEWER_LIBS += $(DAV1D_LIB)
endif
ifeq ($(MIMALLOC),1)   # C++ new / delete (the vector drawings' code) through mimalloc
VIEWER_OBJS += build/mimalloc.o build/nitroalloc.o
endif

REF_CFLAGS := $(CFLAGS) -DNJ_REFERENCE -I$(LJT)/include
LDQUIET    := $(if $(filter Darwin,$(UNAME_S)),-Wl$(COMMA)-w)   # Apple ld: no duplicate-library warnings
REF_LIBS   := $(LJT)/lib/libturbojpeg.a $(LDQUIET)

ifeq ($(UNAME_S),Darwin)
all: nitroview
else
all: linux
endif

# a failed recipe leaves no half-written target behind (e.g. an empty build/icon.inc without xxd)
.DELETE_ON_ERROR:
# (the libraries the pattern rules make for the app's slices are kept, not deleted as intermediate
# files: .SECONDARY below, by the slices; a missing one made by a pattern rule would otherwise not
# be remade while what links it is up to date)

# rebuild the viewer when the optional parts change
CONFIG := tj$(TURBOJPEG)-wuffs$(WUFFS)-vec$(NITROVEC)-mi$(MIMALLOC)-dav1d$(DAV1D)-hevc$(NITROHEVC)
build/.config-$(CONFIG):
	@mkdir -p build
	@rm -f build/.config-* nitroview
	@touch $@

# The libraries are built once per target directory, by the pattern rules after their
# definitions below, with the directory's flags: TCPU (architecture / CPU, every library) and
# TPORT (blocks, static linking: libnitro).
#   build/            this machine: CPUFLAGS (-march=native)
#   build/app-<arch>/ the app's slices: -arch, the macOS minimum, a portable CPU
#   build/dist/       the portable Linux build: DIST_CPU
#   build/win/        Windows: WINARCH, with WINCC / WINCXX / WINAR
build/%: TCPU = $(CPUFLAGS)
build/%: TPORT = $(PORTFLAGS)
lib: build/libnitro.a
	@echo "built build/libnitro.a (AVIF: $(if $(filter 1,$(DAV1D)),dav1d,no), HEIC: $(HEVC_NAME))"

# reference build of nitrojpeg: + old libjpeg-turbo engine and BGRX output (tests, benchmarks)
build/nitrojpeg_ref.o: src/nitrojpeg.c src/nitrojpeg.h src/nitro_os.h src/tiff.h src/jpeg_markers.h src/nitro_bytes.h | ljt
	@mkdir -p build
	$(CC) $(REF_CFLAGS) -c $< -o $@

$(GNOME_RES): $(GNOME_DIR)/nitroview.gresource.xml $(GNOME_DIR)/nitro-window.ui packaging/icon.png
	@mkdir -p $(@D)
	glib-compile-resources $< --sourcedir=$(GNOME_DIR) --sourcedir=. --target=$@ --generate-source

# (the vector drawings: the same libnitrovec.a as on macOS, from build/)
GNOME_AVIF := $(if $(filter 1,$(DAV1D)),$(DAV1D_LIB))
$(GNOME_BIN): $(GNOME_SRC) $(GNOME_HDR) build/libnitro.a build/libnitrovec.a $(GNOME_AVIF) Makefile
	@pkg-config --exists $(GNOME_PKGS) || { echo "missing GNOME development packages: gtk4 libadwaita-1"; exit 1; }
	@pkg-config --atleast-version=4.6 gtk4 || { echo "GNOME frontend requires GTK 4.6 or newer"; exit 1; }
	@pkg-config --atleast-version=1.1 libadwaita-1 || { echo "GNOME frontend requires libadwaita 1.1 or newer"; exit 1; }
	$(CC) -std=gnu11 $(CFLAGS) -Isrc -I$(GNOME_DIR) $(GNOME_CFLAGS) \
	  $(if $(VEC),-DNV_VECTOR) $(if $(GNOME_AVIF),-DNV_DAV1D) $(GNOME_SRC) build/libnitrovec.a \
	  build/libnitro.a $(GNOME_AVIF) \
	  $(GNOME_LIBS) $(if $(VEC),-lz -lstdc++) $(THREADLIBS) -lm -o $@

# GNOME viewer: command-line open plus a native Open/Quit application shell.
gnome: $(GNOME_BIN)
	@echo "built $(GNOME_BIN) (drawings: $(if $(VEC),yes,no; SVG through GTK's loaders), AVIF: $(if $(GNOME_AVIF),dav1d,GTK's loaders), HEIC: $(if $(filter 1,$(NITROHEVC)),nitrohevc,GTK's loaders))"

# SDL3 viewer (Linux; builds on macOS too, for testing): SDL3 and the decoders linked in
# statically, OpenGL and the window system (Wayland / X11) loaded at run time
SDL3_DIR  := third_party/sdl3
SDL_BIN   := nitroview-sdl
SDL_LIBS   = $(SDL3_DIR)/lib/libSDL3.a $(shell sed -n 's/^Libs:.*-lSDL3//p' $(SDL3_DIR)/lib/pkgconfig/sdl3.pc 2>/dev/null)
SDL_DEC   := build/libnitro.a
SDL_VEC   := build/libnitrovec.a $(if $(filter 1,$(MIMALLOC)),build/mimalloc.o build/nitroalloc.o)
ifeq ($(UNAME_S),Darwin)
SDL_VLIBS := $(if $(VEC),-lz -lc++ -liconv) -framework CoreFoundation $(VT_FW)   # (HEIC)
else
SDL_VLIBS := $(if $(VEC),-lz -lstdc++)
endif
SDL_AVIF  := $(if $(filter 1,$(DAV1D)),$(DAV1D_LIB))
SDL_VDEFS  = $(if $(VEC),-DNV_VECTOR) $(if $(SDL_AVIF),-DNV_DAV1D)

# the window icon, embedded as a byte array
build/icon.inc: packaging/icon.png
	@mkdir -p build
	cd packaging && xxd -i icon.png > ../build/icon.inc

$(SDL_BIN): src/nitroview_sdl.c $(VIEWER_SRC) $(VIEWER_HDR) build/icon.inc $(SDL_DEC) $(SDL_VEC) $(SDL_AVIF) $(LIB_HDR) Makefile
	@test -f $(SDL3_DIR)/lib/libSDL3.a -a -f third_party/stb_image.h || { echo "missing SDL3 / stb_image: run scripts/get-deps.sh first"; exit 1; }
	$(CC) $(CFLAGS) $(SDL_VDEFS) -Isrc -Ibuild -Ithird_party -I$(SDL3_DIR)/include src/nitroview_sdl.c $(VIEWER_SRC) $(SDL_VEC) \
	  $(SDL_DEC) $(SDL_AVIF) $(SDL_LIBS) $(SDL_VLIBS) $(THREADLIBS) -lm -o $@

sdl: $(SDL_BIN)
	@echo "built $(SDL_BIN) (drawings: $(if $(VEC),yes,no), AVIF: $(if $(SDL_AVIF),dav1d,no), HEIC: $(if $(filter 1,$(NITROHEVC)),nitrohevc,$(if $(filter Darwin,$(UNAME_S)),VideoToolbox,no)))"

# Portable Linux build of it (make sdl-dist): x86-64-v3 (AVX2; DIST_ARCH=x86-64-v2 for older CPUs)
# instead of -march=native, libstdc++ / libgcc and zlib linked in. One file that needs only the build
# system's glibc (or newer) and, at run time, OpenGL and Wayland / X11; --register adds it to the
# desktop. nitroview-linux-x64.tar.gz: just that file (keeping its execute permission). Built on
# 64-bit ARM: armv8-a (any of them: Apple M1 / M2 under Asahi Linux, Raspberry Pi 4 / 5, ARM servers;
# NEON is part of it), nitroview-linux-arm64.tar.gz.
DIST_DIR   := build/dist
ifeq ($(ARCH),aarch64)
DIST_ARCH  ?= armv8-a
DIST_CPU    = -march=$(DIST_ARCH) $(NOERRNO)
DIST_TGZ   := nitroview-linux-arm64.tar.gz
else
DIST_ARCH  ?= x86-64-v3
DIST_CPU    = -march=$(DIST_ARCH) $(X86JCC) $(NOERRNO)
DIST_TGZ   := nitroview-linux-x64.tar.gz
endif
DIST_VEC   := $(if $(VEC),$(DIST_DIR)/libnitrovec.a)
# their new / delete through mimalloc, as on macOS (CorelDRAW on the M1 under Linux: ~10% faster than glibc's malloc)
DIST_MI    := $(if $(and $(DIST_VEC),$(filter 1,$(MIMALLOC))),$(DIST_DIR)/mimalloc.o $(DIST_DIR)/nitroalloc.o)
DIST_VDEFS  = $(if $(DIST_VEC),-DNV_VECTOR) $(if $(filter 1,$(DAV1D)),$(DAV1D_DEFS))
$(DIST_DIR)/%: TCPU = $(DIST_CPU) $(DEFS)
$(DIST_DIR)/%: TPORT = -fblocks
$(DIST_DIR)/nitroview-sdl: src/nitroview_sdl.c $(VIEWER_SRC) $(VIEWER_HDR) build/icon.inc $(DIST_DIR)/libnitro.a $(LIB_HDR) \
                           $(DIST_DIR)/libnitrovec.a $(DIST_MI) Makefile
	@test -f $(SDL3_DIR)/lib/libSDL3.a -a -f third_party/stb_image.h || { echo "missing SDL3 / stb_image: run scripts/get-deps.sh first"; exit 1; }
	@mkdir -p $(@D)
	$(CC) -O3 $(DIST_CPU) $(DEFS) -fblocks $(WARN) $(DIST_VDEFS) \
	  -Isrc -Ibuild -Ithird_party -I$(SDL3_DIR)/include src/nitroview_sdl.c $(VIEWER_SRC) $(DIST_DIR)/libnitrovec.a $(DIST_MI) \
	  $(DIST_DIR)/libnitro.a $(SDL_AVIF) $(SDL_LIBS) $(if $(DIST_VEC),-Wl$(COMMA)-Bstatic -lstdc++ -Wl$(COMMA)-Bdynamic) -static-libgcc \
	  $(THREADLIBS) -lm -o $@
	@echo "$@ needs: $$(objdump -p $@ | sed -n 's/ *NEEDED *//p' | tr '\n' ' ')(glibc $$(objdump -T $@ | grep -o 'GLIBC_[0-9.]*' | sort -uV | tail -1 | cut -d_ -f2))"
$(DIST_TGZ): $(DIST_DIR)/nitroview-sdl
	tar -C $(DIST_DIR) -czf $@ nitroview-sdl
sdl-dist: $(DIST_TGZ)
	@echo "built $(DIST_TGZ) (HEIC: $(if $(filter 1,$(NITROHEVC)),nitrohevc,none: make NITROHEVC=1))"

# Development desktop registration for GNOME Shell. The generated desktop entry uses
# the absolute path of this source-tree binary so it also works without installing it.
$(GNOME_DESKTOP): $(GNOME_DESKTOP_SOURCE) $(GNOME_BIN)
	@mkdir -p $(@D)
	sed 's|^Exec=.*|Exec=$(abspath $(GNOME_BIN)) %F|' $< > $@

# Register the development build for the current user so GNOME Shell can resolve the
# Wayland application id to the matching desktop entry and application icon.
gnome-register: $(GNOME_DESKTOP) packaging/icon.png
	install -Dm644 $(GNOME_DESKTOP) $(GNOME_USER_DATA)/applications/$(GNOME_APP_ID).desktop
	install -Dm644 packaging/icon.png $(GNOME_USER_DATA)/icons/hicolor/512x512/apps/$(GNOME_APP_ID).png
	@command -v update-desktop-database >/dev/null 2>&1 && update-desktop-database $(GNOME_USER_DATA)/applications || true
	@command -v gtk-update-icon-cache >/dev/null 2>&1 && gtk-update-icon-cache -f -t $(GNOME_USER_DATA)/icons/hicolor >/dev/null 2>&1 || true
	@echo "registered $(GNOME_APP_ID) for the current user"

# Self-contained Flatpak bundle built against the GNOME 50 runtime.
# flatpak-builder: Flathub's org.flatpak.Builder if installed (older distributions' own, e.g. Ubuntu
# 22.04's 1.2, still call appstream-compose, which the GNOME 50 SDK no longer has)
FLATPAK_BUILDER ?= $(if $(shell flatpak info org.flatpak.Builder >/dev/null 2>&1 && echo y),flatpak run --filesystem=$(CURDIR) org.flatpak.Builder,flatpak-builder)
flatpak: $(FLATPAK_MANIFEST) packaging/flatpak/$(GNOME_APP_ID).metainfo.xml $(GNOME_DESKTOP_SOURCE) packaging/icon.png
	@command -v flatpak >/dev/null 2>&1 || { echo "missing flatpak"; exit 1; }
	@case "$(FLATPAK_BUILDER)" in flatpak\ run*) ;; *) command -v flatpak-builder >/dev/null 2>&1 || { echo "missing flatpak-builder"; exit 1; } ;; esac
	rm -rf $(FLATPAK_BUILD) $(FLATPAK_REPO) $(FLATPAK_BUNDLE)
	@if flatpak remote-list --user --columns=name | grep -qx flathub; then \
		scope=--user; \
	elif flatpak remote-list --system --columns=name | grep -qx flathub; then \
		scope=--system; \
	else \
		echo "missing Flathub remote; add it with:"; \
		echo "  flatpak remote-add --user --if-not-exists flathub https://flathub.org/repo/flathub.flatpakrepo"; \
		exit 1; \
	fi; \
	$(FLATPAK_BUILDER) $$scope --install-deps-from=flathub --force-clean --repo=$(CURDIR)/$(FLATPAK_REPO) $(CURDIR)/$(FLATPAK_BUILD) \
	  $(CURDIR)/$(FLATPAK_MANIFEST)
	flatpak build-bundle --runtime-repo=https://flathub.org/repo/flathub.flatpakrepo $(FLATPAK_REPO) $(FLATPAK_BUNDLE) \
	  $(GNOME_APP_ID) stable   # (installing it fetches the GNOME runtime from Flathub if needed)
	@echo "built $(FLATPAK_BUNDLE)"

# The vector drawings' library, libnitrovec.a (NITROVEC = 1; nitro_vector.h is its interface): our
# readers (nitrosvg, nitrodxf + nitrodwg, nitrometa, nitrocdr, nitrodio, nitroosm, nitropdf, with nitro_font and
# nitro_vector) over the libraries from scripts/get-deps.sh, each compiled apart from its own checkout
# under third_party/ - an object directory and a stamp per library below, so a change in one
# recompiles that one - and all archived together: one library to link. lunasvg (with plutovg, the
# rasterizer every reader draws with), libcdr + libvisio + librevenge (its core and streams; the SVG
# generator is part of the core: libcdr renders full colour pattern fills with it) + lcms2 + libxml2's
# XML reader (configured by patches/libxml2/), pdfparse3's object layer (nitropdf's parser), FreeType's
# font drivers (configured by patches/freetype/: outlines only) with Brotli's decoder (WOFF2), Zstandard's
# decoder (nitroai), and zlib where the system has none (Windows, the
# portable Linux build). Built per target directory with its TCPU (see build/% above); every
# source and header counts, so an edit in third_party rebuilds its library too.
LUNA_C    = $(wildcard $(LUNA)/plutovg/source/*.c)
LUNA_CXX  = $(wildcard $(LUNA)/source/*.cpp)
LUNA_DEFS := -DLUNASVG_BUILD -DLUNASVG_BUILD_STATIC -DPLUTOVG_BUILD -DPLUTOVG_BUILD_STATIC \
             -DLUNASVG_DISABLE_EXTERNAL_RESOURCES -DLUNASVG_DISABLE_LOAD_SYSTEM_FONTS -I$(LUNA)/include -I$(LUNA)/source -I$(LUNA)/plutovg/include \
             -I$(LUNA)/plutovg/source
LUNA_DEPS = $(LUNA_C) $(LUNA_CXX) $(wildcard $(LUNA)/include/*.h $(LUNA)/source/*.h $(LUNA)/plutovg/include/*.h $(LUNA)/plutovg/source/*.h) \
            $(wildcard $(LUNA)/.stamp-*)
LCMS_C    = $(wildcard $(LCMS)/src/*.c)
LCMS_DEPS = $(LCMS_C) $(wildcard $(LCMS)/src/*.h $(LCMS)/include/*.h) $(wildcard $(LCMS)/.version-*)
XML_C     = $(addprefix $(LIBXML2)/,parser.c parserInternals.c SAX2.c tree.c xmlreader.c xmlIO.c xmlstring.c encoding.c entities.c \
              error.c dict.c hash.c list.c globals.c threads.c uri.c valid.c chvalid.c buf.c xmlmemory.c)
XML_DEFS := -DLIBXML_STATIC -Ipatches/libxml2 -I$(LIBXML2)/include -I$(LIBXML2)
XML_DEPS  = $(XML_C) patches/libxml2/config.h patches/libxml2/libxml/xmlversion.h $(wildcard $(LIBXML2)/*.h $(LIBXML2)/include/libxml/*.h) \
            $(wildcard $(LIBXML2)/.stamp-*)
RVNG_CXX  = $(addprefix $(LIBREVENGE)/src/lib/,RVNGBinaryData.cpp RVNGMemoryStream.cpp RVNGProperty.cpp RVNGPropertyList.cpp \
              RVNGPropertyListVector.cpp RVNGString.cpp RVNGStringVector.cpp RVNGSVGDrawingGenerator.cpp RVNGStreamImplementation.cpp \
              RVNGDirectoryStream.cpp RVNGOLEStream.cpp RVNGZipStream.cpp)
RVNG_DEPS = $(RVNG_CXX) $(wildcard $(LIBREVENGE)/src/lib/*.h $(LIBREVENGE)/inc/*/*.h) $(wildcard $(LIBREVENGE)/.stamp-*)
CDR_CXX   = $(wildcard $(LIBCDR)/src/lib/*.cpp)
CDR_DEPS  = $(CDR_CXX) $(wildcard $(LIBCDR)/src/lib/*.h $(LIBCDR)/inc/libcdr/*.h) $(wildcard $(LIBCDR)/.stamp-*)
VISIO_CXX = $(wildcard $(LIBVISIO)/src/lib/*.cpp)
VISIO_DEPS = $(VISIO_CXX) $(wildcard $(LIBVISIO)/src/lib/*.h $(LIBVISIO)/inc/libvisio/*.h) patches/libvisio/tokens.h patches/libvisio/tokenhash.h \
             $(wildcard $(LIBVISIO)/.stamp-*)
# (the librevenge-based C++, ours too: the same flags; -w: their warnings are theirs)
RVNG_DEFS := -DBOOST_ALL_NO_LIB -DBOOST_ERROR_CODE_HEADER_ONLY -DLIBREVENGE_BUILD -DLIBREVENGE_STREAM_BUILD -DPLUTOVG_BUILD_STATIC \
             -I$(LIBCDR)/inc -I$(LIBREVENGE)/inc -I$(LCMS)/include -I$(BOOST) -I$(LUNA)/plutovg/include \
             -I$(LIBVISIO)/inc -Ipatches/libvisio -DLIBXML_STATIC -Ipatches/libxml2 -I$(LIBXML2)/include
FT_C      = $(addprefix $(FT)/src/,base/ftsystem.c base/ftinit.c base/ftdebug.c base/ftbase.c base/ftbitmap.c base/ftmm.c \
              truetype/truetype.c type1/type1.c cff/cff.c cid/type1cid.c psaux/psaux.c psnames/psnames.c sfnt/sfnt.c)
FT_DEFS  := -DFT_CONFIG_MODULES_H=\<ftmodule.h\> -DFT_CONFIG_OPTIONS_H=\<ftoption.h\> -Ipatches/freetype -I$(FT)/include -I$(BROTLI)/c/include
BROTLI_C  = $(wildcard $(BROTLI)/c/common/*.c $(BROTLI)/c/dec/*.c)
BROTLI_DEPS = $(BROTLI_C) $(wildcard $(BROTLI)/c/common/*.h $(BROTLI)/c/dec/*.h $(BROTLI)/c/include/brotli/*.h $(BROTLI)/.stamp-*)
# (its decoder as zstd's single-file decoder, build/single_file_libs/zstddeclib-in.c, configures it)
ZSTD_C    = $(addprefix $(ZSTD)/lib/,common/debug.c common/entropy_common.c common/error_private.c common/fse_decompress.c \
              common/zstd_common.c common/xxhash.c decompress/huf_decompress.c decompress/zstd_ddict.c decompress/zstd_decompress.c \
              decompress/zstd_decompress_block.c)
ZSTD_DEFS := -DXXH_NAMESPACE=ZSTD_ -DDEBUGLEVEL=0 -DZSTD_LEGACY_SUPPORT=0 -DZSTD_STRIP_ERROR_STRINGS -DZSTD_TRACE=0 -DZSTD_DISABLE_ASM
ZSTD_DEPS = $(ZSTD_C) $(wildcard $(ZSTD)/lib/*.h $(ZSTD)/lib/common/*.h $(ZSTD)/lib/decompress/*.h $(ZSTD)/.stamp-*)
FT_DEPS   = $(FT_C) patches/freetype/ftmodule.h patches/freetype/ftoption.h $(wildcard $(FT)/.stamp-*)
PDFP_C    = $(PDFP)/pdfcrypt.c
PDFP_CXX  = $(PDFP)/pdfparse3.cpp
PDFP_DEPS = $(PDFP_C) $(PDFP_CXX) $(wildcard $(PDFP)/*.h) $(wildcard $(PDFP)/.stamp-*)
# our readers: the ones drawing with plutovg alone, built as lunasvg is (no exceptions, no RTTI), and
# the ones over librevenge / libxml2 (nitrocdr, nitrodio, nitroosm: librevenge throws), with nitro_vector in C
NITRO_SVG_CXX := src/nitrosvg.cpp src/nitrodxf.cpp src/nitrodwg.cpp src/nitrometa.cpp src/nitro_font.cpp src/nitropdf.cpp src/nitroai.cpp src/nitrotype.cpp
NITRO_CDR_CXX := src/nitrocdr.cpp src/nitrodio.cpp src/nitroosm.cpp
NITRO_DEPS := src/nitro_vector.c src/nitro_vector.h src/nitro_load.h src/nitro_os.h $(NITRO_SVG_CXX) $(NITRO_CDR_CXX) \
              src/nitrosvg.h src/nitrodxf.h src/nitrodwg.h src/nitrometa.h src/nitro_font.h src/nitro_draw.h src/nitrocdr.h src/nitrodio.h src/nitroosm.h third_party/drawio/nitrodio_stencils.h src/nitrotiff.h \
              src/nitropdf.h src/nitroai.h src/nitro_cmyk.c src/nitro_cmyk.h src/nitro_cmyk_table.h src/nitrojbig2.c src/nitrojbig2.h src/nitrojpx.h src/nitrodjvu.c src/nitrodjvu.h src/nitro_bilevel.h src/nitroiw44.c src/nitroiw44.h src/nitro_zp.h src/nitro_mq.h \
              src/nitrotype.h src/nitro_ft.h src/nitro_xmltag.h src/nitro_num.h src/nitro_bytes.h src/nitro_pixel.h
# (zlib-ng's include/ for the librevenge-based parts, nitrodio and pdfparse3 too, where the system has no zlib.h:
# Windows, the portable Linux build)
VEC_INC :=

# a library's objects: $(1) C sources, $(2) C++ sources, $(3) C flags, $(4) C++ flags (the target: its stamp)
define vec_objs
	@rm -rf $(@D) && mkdir -p $(@D)
	@echo "compiling $(notdir $(@D)) into $(@D)/"
	@$(if $(1),printf '%s\n' $(1) | xargs -n1 -P$(JOBS) sh -c '$(CC) $(TCPU) $(3) -c "$$0" -o $(@D)/$$(basename "$$0").o',true)
	@$(if $(2),printf '%s\n' $(2) | xargs -n1 -P$(JOBS) sh -c '$(CXX) -std=c++17 $(TCPU) $(4) -c "$$0" -o $(@D)/$$(basename "$$0").o',true)
	@touch $@
endef
%/vec/lunasvg/.built: $(LUNA_DEPS)
	$(call vec_objs,$(LUNA_C),$(LUNA_CXX),-O3 -w $(LUNA_DEFS),-fno-exceptions -fno-rtti -O3 -w $(LUNA_DEFS))
%/vec/lcms2/.built: $(LCMS_DEPS)
	$(call vec_objs,$(LCMS_C),,-O2 -w -I$(LCMS)/include,)
%/vec/libxml2/.built: $(XML_DEPS)
	$(call vec_objs,$(XML_C),,-O2 -w $(XML_DEFS),)
%/vec/librevenge/.built: $(RVNG_DEPS)
	$(call vec_objs,,$(RVNG_CXX),,-O2 -w $(RVNG_DEFS) $(VEC_INC))
%/vec/libcdr/.built: $(CDR_DEPS) $(wildcard $(LIBREVENGE)/inc/*/*.h $(LCMS)/include/*.h)
	$(call vec_objs,,$(CDR_CXX),,-O2 -w $(RVNG_DEFS) $(VEC_INC))
%/vec/libvisio/.built: $(VISIO_DEPS) $(wildcard $(LIBREVENGE)/inc/*/*.h) patches/libxml2/config.h
	$(call vec_objs,,$(VISIO_CXX),,-O2 -w $(RVNG_DEFS) $(VEC_INC))
%/vec/freetype/.built: $(FT_DEPS)
	$(call vec_objs,$(FT_C),,-O2 -w -DFT2_BUILD_LIBRARY $(FT_DEFS),)
# (its objects renamed: decode.c, state.c, huffman.c are names another library may have too)
%/vec/brotli/.built: $(BROTLI_DEPS)
	$(call vec_objs,$(BROTLI_C),,-O2 -w -I$(BROTLI)/c/include,)
	@cd $(@D) && for f in *.o; do mv "$$f" "brotli-$$f"; done
%/vec/zstd/.built: $(ZSTD_DEPS)
	$(call vec_objs,$(ZSTD_C),,-O2 -w $(ZSTD_DEFS),)
	@cd $(@D) && for f in *.o; do mv "$$f" "zstd-$$f"; done
%/vec/pdfparse3/.built: $(PDFP_DEPS)
	$(call vec_objs,$(PDFP_C),$(PDFP_CXX),-std=c99 -O2 -w,-fno-exceptions -fno-rtti -O2 -w $(VEC_INC))
# zlib-ng's objects out of its library (ZLIB: the target's), into libnitrovec.a with the others
%/vec/zlib/.built: $(wildcard $(ZLIB_WIN)/.version-* $(ZLIB_DIST)/.version-*)
	@test -f $(ZLIB)/lib/libz.a || { echo "missing $(ZLIB): run scripts/get-deps.sh first$(if $(findstring win,$(ZLIB)), with WINCC=...)"; exit 1; }
	@rm -rf $(@D) && mkdir -p $(@D)
	@cd $(@D) && $(AR) x $(abspath $(ZLIB))/lib/libz.a && for f in *; do b=$${f%.obj}; mv "$$f" "zng-$${b%.o}.o"; done
	@touch $@
%/vec/nitro/.built: $(NITRO_DEPS) $(wildcard $(LUNA)/include/*.h $(LUNA)/plutovg/include/*.h $(LIBCDR)/inc/libcdr/*.h $(LIBVISIO)/inc/libvisio/*.h \
                    $(LIBREVENGE)/inc/*/*.h $(PDFP)/*.h $(ZSTD)/lib/zstd.h) patches/freetype/ftoption.h build/.config-$(CONFIG)
	@rm -rf $(@D) && mkdir -p $(@D)
	@echo "compiling our readers into $(@D)/"
	$(CC) $(TCPU) $(TPORT) -O2 $(WARN) $(if $(VEC),-DNV_VECTOR $(VEC_INC)) -Isrc -c src/nitro_vector.c -o $(@D)/nitro_vector.o
	$(if $(VEC),$(CC) $(TCPU) $(TPORT) -O3 $(WARN) -I$(LCMS)/include -Isrc -c src/nitro_cmyk.c -o $(@D)/nitro_cmyk.o)
	$(if $(VEC),$(CC) $(TCPU) $(TPORT) -O3 $(WARN) -Isrc -c src/nitrojbig2.c -o $(@D)/nitrojbig2.o)
	$(if $(VEC),$(CC) $(TCPU) $(TPORT) -O3 $(WARN) -Isrc -c src/nitrodjvu.c -o $(@D)/nitrodjvu.o)
	$(if $(VEC),$(CC) $(TCPU) $(TPORT) -O3 $(WARN) -Isrc -c src/nitroiw44.c -o $(@D)/nitroiw44.o)
	@$(if $(VEC),printf '%s\n' $(NITRO_SVG_CXX) | xargs -n1 -P$(JOBS) sh -c '$(CXX) -std=c++17 $(TCPU) -fno-exceptions -fno-rtti -O3 -w $(LUNA_DEFS) -I$(PDFP) $(FT_DEFS) -I$(ZSTD)/lib $(VEC_INC) -c "$$0" -o $(@D)/$$(basename "$$0").o',true)
	@$(if $(VEC),printf '%s\n' $(NITRO_CDR_CXX) | xargs -n1 -P$(JOBS) sh -c '$(CXX) -std=c++17 $(TCPU) -O2 -w $(RVNG_DEFS) -Ithird_party/drawio -I$(ZSTD)/lib $(VEC_INC) -c "$$0" -o $(@D)/$$(basename "$$0").o',true)
	@touch $@
# the library: the parts' objects together ($(1): the target directory, $(2): zlib where it is needed)
VEC_PARTS = $(if $(VEC),lunasvg lcms2 libxml2 librevenge libcdr libvisio pdfparse3 freetype brotli zstd) nitro
vec_stamps = $(foreach p,$(VEC_PARTS) $(if $(VEC),$(2)),$(1)/vec/$(p)/.built) build/.config-$(CONFIG)
define vec_lib
	@rm -f $@ && $(AR) rcs $@ $(foreach s,$(filter %/.built,$^),$(dir $(s))*.o)
	@echo "built $@"
endef
build/libnitrovec.a: $(call vec_stamps,build,)
	$(vec_lib)
# (the app's slices: explicit rules, see MAC_ARCHS below)
build/win/libnitrovec.a: $(call vec_stamps,build/win,zlib)
	$(vec_lib)
build/win/vec/%.built: ZLIB := $(ZLIB_WIN)
build/win/vec/%.built: VEC_INC := -I$(ZLIB_WIN)/include
$(DIST_DIR)/vec/%.built: ZLIB := $(ZLIB_DIST)
$(DIST_DIR)/vec/%.built: VEC_INC := -I$(ZLIB_DIST)/include
$(DIST_DIR)/libnitrovec.a: $(call vec_stamps,$(DIST_DIR),zlib)
	$(vec_lib)
# everything of the portable build again when DIST_ARCH changes (x86-64-v2 and v3 share build/dist/)
DIST_STAMP := $(DIST_DIR)/.arch-$(DIST_ARCH)
$(DIST_STAMP):
	@mkdir -p $(DIST_DIR)
	@rm -f $(DIST_DIR)/.arch-*
	@touch $@
$(DIST_DIR)/libnitro.a $(DIST_DIR)/libnitrovec.a $(DIST_MI) $(DIST_DIR)/nitroview-sdl \
  $(filter %/.built,$(call vec_stamps,$(DIST_DIR),zlib)): $(DIST_STAMP)
# mimalloc and the new / delete that use it; $(1): compiler flags (architecture, CPU)
define mimalloc_objs
	@mkdir -p $(@D)
	$(CC) $(1) -O3 -DNDEBUG -w -I$(MI)/include -c $(MI)/src/static.c -o $(@D)/mimalloc.o
	$(CXX) -std=c++17 $(1) -O2 -I$(MI)/include -c src/nitroalloc.cpp -o $(@D)/nitroalloc.o
endef

# the libraries, in whichever target directory, with its TCPU / TPORT (see build/% above)
%/libnitro.a: $(LIB_SRC) src/nitroavif.c $(LIB_HDR) build/.config-$(CONFIG)
	$(call nitro_lib,-O3 $(TCPU) $(TPORT))
%/mimalloc.o %/nitroalloc.o: src/nitroalloc.cpp $(wildcard $(MI)/.version-*)
	$(call mimalloc_objs,$(TCPU))
# optional Wuffs PNG decoder (third_party/wuffs.c, Apache-2.0), compiled once
%/png_wuffs.o: src/png_wuffs.c src/png_wuffs.h
	@mkdir -p $(@D)
	$(CC) $(TCPU) -O3 -w -c $< -o $@

# the Metal shader source, embedded as a byte array
build/shaders.inc: src/shaders.metal
	@mkdir -p build
	cd src && xxd -i shaders.metal > ../$@

nitroview: src/nitroview.m $(VIEWER_SRC) $(VIEWER_HDR) $(LIB_HDR) build/shaders.inc build/libnitro.a $(VIEWER_OBJS) build/.config-$(CONFIG) Makefile
	$(CC) $(CFLAGS) $(VIEWER_DEFS) -Ibuild -Isrc -fobjc-arc src/nitroview.m $(VIEWER_SRC) build/libnitro.a $(VIEWER_OBJS) $(VIEWER_LIBS) \
	  $(FRAMEWORKS) -framework ImageIO -o $@
	@echo "built nitroview (libjpeg-turbo fallback: $(if $(filter 1,$(TURBOJPEG)),yes,no), Wuffs PNG: $(if $(filter 1,$(WUFFS)),yes,no), drawings: $(if $(VEC),yes,no), AVIF: $(if $(filter 1,$(DAV1D)),dav1d,ImageIO), HEIC: $(if $(filter 1,$(NITROHEVC)),nitrohevc,VideoToolbox), ImageIO: always)"

# Dock / Finder icon: every iconset size scaled from packaging/icon.png
build/nitroview.icns: packaging/icon.png
	@mkdir -p build
	rm -rf build/nitroview.iconset && mkdir build/nitroview.iconset
	for s in 16 32 128 256 512; do \
	  sips -z $$s $$s $< --out build/nitroview.iconset/icon_$${s}x$${s}.png >/dev/null; \
	  sips -z $$((s*2)) $$((s*2)) $< --out build/nitroview.iconset/icon_$${s}x$${s}@2x.png >/dev/null; \
	done
	iconutil -c icns build/nitroview.iconset -o $@

# macOS app bundle (for the Finder: "Open With" / "Change All"), ad-hoc signed
# The app is universal: the viewer is built once per architecture with portable CPU flags
# (not -march=native: it runs on other Macs) and joined with lipo. With TURBOJPEG=1 the
# libjpeg-turbo fallback goes into each slice whose architecture the library has.
MAC_ARCHS    ?= x86_64 arm64
# the slices' libraries: explicit rules for the vector library (its parts are then remade when missing),
# and kept (not deleted as intermediate files) the ones the pattern rules make
define app_vec_rule
build/app-$(1)/libnitrovec.a: $(call vec_stamps,build/app-$(1),)
	$$(vec_lib)
endef
$(foreach a,$(MAC_ARCHS),$(eval $(call app_vec_rule,$(a))))
.SECONDARY: $(foreach a,$(MAC_ARCHS),build/app-$(a)/libnitro.a build/app-$(a)/png_wuffs.o build/app-$(a)/mimalloc.o build/app-$(a)/nitroalloc.o)
MAC_MIN      := -mmacosx-version-min=11.0
APPCPU_x86_64 := -march=x86-64-v3 $(X86JCC) $(DEFS)
APPCPU_arm64  := -mcpu=apple-m1 $(DEFS)
ljt_has = $(if $(filter 1,$(TURBOJPEG)),$(filter $(1),$(shell lipo -archs $(LJT)/lib/libturbojpeg.a 2>/dev/null)))
dav1d_has = $(if $(filter 1,$(DAV1D)),$(filter $(1),$(shell lipo -archs $(DAV1D_LIB) 2>/dev/null)))
# the slice's architecture from a build/app-<arch>/... target name
app_arch = $(firstword $(subst /, ,$(patsubst build/app-%,%,$@)))
build/app-%: TCPU = -arch $(app_arch) $(MAC_MIN) $(APPCPU_$(app_arch))
build/app-%: TPORT =
# (AVIF in the slices whose architecture dav1d has)
build/app-%/libnitro.a: LIB_AVIF = $(if $(call dav1d_has,$(app_arch)),src/nitroavif.c)
build/app-%/libnitro.a: LIB_DEFS = $(if $(call dav1d_has,$(app_arch)),$(DAV1D_DEFS))
build/app-%/nitroview: src/nitroview.m $(VIEWER_SRC) $(VIEWER_HDR) build/shaders.inc build/app-%/libnitro.a $(LIB_HDR) $(if $(filter 1,$(WUFFS)),build/app-%/png_wuffs.o) \
                       build/app-%/libnitrovec.a \
                       $(if $(filter 1,$(MIMALLOC)),build/app-%/mimalloc.o build/app-%/nitroalloc.o) \
                       build/.config-$(CONFIG) Makefile
	@mkdir -p $(@D)
	$(CC) -arch $* $(MAC_MIN) -O3 $(APPCPU_$*) $(WARN) -Ibuild -Isrc \
	  $(if $(call ljt_has,$*),-DNV_TURBOJPEG -I$(LJT)/include) $(if $(filter 1,$(WUFFS)),-DNV_WUFFS) $(if $(VEC),-DNV_VECTOR) \
	  $(if $(call dav1d_has,$*),$(DAV1D_DEFS)) \
	  -fobjc-arc src/nitroview.m $(VIEWER_SRC) $(@D)/libnitro.a $(if $(call dav1d_has,$*),$(DAV1D_LIB)) $(if $(filter 1,$(WUFFS)),$(@D)/png_wuffs.o) $(@D)/libnitrovec.a $(if $(VEC),-lz -lc++ -liconv) \
	  $(if $(filter 1,$(MIMALLOC)),$(@D)/mimalloc.o $(@D)/nitroalloc.o) $(if $(call ljt_has,$*),$(LJT)/lib/libturbojpeg.a -Wl$(COMMA)-w) $(FRAMEWORKS) -framework ImageIO -o $@
build/nitroview-universal: $(foreach a,$(MAC_ARCHS),build/app-$(a)/nitroview)
	lipo -create $^ -output $@

# Signing: ad-hoc by default ("-": runs here, other Macs ask once, see README). With a Developer
# ID certificate: hardened runtime + secure timestamp, as notarization requires.
SIGN_ID    ?= -
SIGN_FLAGS := $(if $(filter -,$(SIGN_ID)),,--options runtime --timestamp)

app: build/nitroview-universal packaging/Info.plist build/nitroview.icns
	rm -rf nitroview.app
	mkdir -p nitroview.app/Contents/MacOS nitroview.app/Contents/Resources
	cp build/nitroview-universal nitroview.app/Contents/MacOS/nitroview
	cp packaging/Info.plist nitroview.app/Contents/
	cp build/nitroview.icns nitroview.app/Contents/Resources/
	codesign --force $(SIGN_FLAGS) --sign "$(SIGN_ID)" nitroview.app
	@echo "built nitroview.app ($(foreach a,$(MAC_ARCHS),$(a)$(if $(call ljt_has,$(a)),+turbojpeg)$(if $(call dav1d_has,$(a)),+dav1d)) ; copy it to /Applications, then Finder: Get Info > Open with > nitroview > Change All)"

deps:
	@test -f $(LJT)/lib/libturbojpeg.a -a -f third_party/stb_image.h -a -f third_party/wuffs.c || \
	  { echo "missing dependencies: run scripts/get-deps.sh first"; exit 1; }
ljt:
	@test -f $(LJT)/lib/libturbojpeg.a || { echo "missing libjpeg-turbo: run scripts/get-deps.sh first"; exit 1; }

bench/bench: bench/bench.m build/nitrojpeg_ref.o | deps
	$(CC) $(REF_CFLAGS) -w -fobjc-arc $^ $(REF_LIBS) -framework Foundation -framework ImageIO \
	  -framework CoreGraphics -framework VideoToolbox -framework CoreMedia -framework CoreVideo -o $@

# the library's JPEG -> RGB conversion (nitro_convert, the GNOME viewer's) vs libjpeg-turbo
bench/rgbverify: bench/rgbverify.c build/libnitro.a | ljt
	$(CC) $(CFLAGS) -I$(LJT)/include -Isrc bench/rgbverify.c build/libnitro.a $(LJT)/lib/libturbojpeg.a \
	  $(LDQUIET) $(THREADLIBS) -o $@

# CMYK / YCCK JPEGs (a PDF's): nitrojpeg's four planes + nitro_convert vs libjpeg-turbo
bench/cmykverify: bench/cmykverify.c build/libnitro.a | ljt
	$(CC) $(CFLAGS) -I$(LJT)/include -Isrc bench/cmykverify.c build/libnitro.a $(LJT)/lib/libturbojpeg.a \
	  $(LDQUIET) $(THREADLIBS) -o $@

# the example program on the library (examples/nitroconvert.c): any image it decodes -> a 24-bit BMP
EXAMPLE_LIBS := $(if $(filter 1,$(DAV1D)),$(DAV1D_LIB)) $(THREADLIBS) \
                $(if $(filter Darwin,$(UNAME_S)),-framework CoreFoundation $(VT_FW),-lm)
examples/nitroconvert: examples/nitroconvert.c build/libnitro.a
	$(CC) $(CFLAGS) -Isrc $^ $(EXAMPLE_LIBS) $(LDQUIET) -o $@
# the one on the vector drawings' library (examples/nitrodraw.c): a page of any drawing -> a 24-bit BMP
DRAW_LIBS := $(if $(VEC),-lz $(if $(filter Darwin,$(UNAME_S)),-lc++ -liconv,-lstdc++))
examples/nitrodraw: examples/nitrodraw.c build/libnitrovec.a build/libnitro.a
	$(CC) $(CFLAGS) -Isrc $^ $(DRAW_LIBS) $(EXAMPLE_LIBS) $(LDQUIET) -o $@

bench/verify: bench/verify.c build/nitrojpeg_ref.o | ljt
	$(CC) $(REF_CFLAGS) -w $^ $(REF_LIBS) $(THREADLIBS) -o $@

# robustness test on damaged files (production decoder + TurboJPEG fallback, like
# the viewer), with AddressSanitizer + UBSan
bench/robust: bench/robust.c src/nitrojpeg.c src/nitrojpeg.h src/nitro_os.h src/tiff.h src/jpeg_markers.h src/nitro_bytes.h | ljt
	$(CC) $(ASAN) -I$(LJT)/include bench/robust.c src/nitrojpeg.c $(REF_LIBS) $(THREADLIBS) -o $@

bench/pngbench: bench/pngbench.m build/libnitro.a | deps
	$(CC) -O3 $(CPUFLAGS) -w -Isrc -fobjc-arc $^ -framework Foundation -framework ImageIO -framework CoreGraphics -o $@

# nitrotiff / nitropng / nitroavif's BGRX output against ImageIO: pixels and time (macOS)
bench/bgrxverify: bench/bgrxverify.m build/libnitro.a
	$(CC) -O3 $(CPUFLAGS) -w -Isrc $(if $(filter 1,$(DAV1D)),-DNV_DAV1D) -fobjc-arc $^ $(if $(filter 1,$(DAV1D)),$(DAV1D_LIB)) \
	  -framework Foundation -framework ImageIO -framework CoreGraphics $(VT_FW) -o $@

bench/pngverify: bench/pngverify.c build/libnitro.a
	$(CC) -O3 $(CPUFLAGS) $(PORTFLAGS) -w -Isrc $^ -lz $(THREADLIBS) -o $@

# nitropng robustness test on damaged PNGs, with AddressSanitizer + UBSan
bench/pngrobust: bench/pngrobust.c src/nitropng.c src/nitropng.h src/nitro_os.h src/nitro_bytes.h src/nitro_pixel.h
	$(CC) $(ASAN) bench/pngrobust.c src/nitropng.c $(THREADLIBS) -o $@

# JPEG XL: container tests; jxldec decodes to a 16-bit PAM (bench/jxltest.sh compares with libjxl's djxl)
build/jxlcontainer-test: bench/jxlcontainer.c src/nitrojxl.c src/nitrojxl.h
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) bench/jxlcontainer.c src/nitrojxl.c $(THREADLIBS) -lm -o $@

build/jxlcontainer-asan: bench/jxlcontainer.c src/nitrojxl.c src/nitrojxl.h
	@mkdir -p $(@D)
	$(CC) $(ASAN) bench/jxlcontainer.c src/nitrojxl.c $(THREADLIBS) -lm -o $@

bench/jxldec: bench/jxldec.c src/nitrojxl.c src/nitrojxl.h src/nitro_os.h src/nitro_bytes.h src/nitro_pixel.h
	$(CC) $(CFLAGS) bench/jxldec.c src/nitrojxl.c $(THREADLIBS) -lm -o $@

bench/jxlrobust: bench/jxlrobust.c src/nitrojxl.c src/nitrojxl.h src/nitro_os.h src/nitro_bytes.h src/nitro_pixel.h
	$(CC) $(ASAN) bench/jxlrobust.c src/nitrojxl.c $(THREADLIBS) -lm -o $@

# nitropcx on damaged PCX files (one thread and in parallel: the same picture)
bench/pcxrobust: bench/pcxrobust.c src/nitropcx.c src/nitropcx.h src/nitro_os.h src/nitro_bytes.h src/nitro_pixel.h
	$(CC) $(ASAN) bench/pcxrobust.c src/nitropcx.c $(THREADLIBS) -o $@

# JPEG 2000 / JPX robustness, including packet headers, tag trees and JP2 boxes
bench/jpxrobust: bench/jpxrobust.c src/nitrojpx.c src/nitrojpx.h src/nitro_os.h src/nitro_bytes.h src/nitro_pixel.h src/nitro_mq.h
	$(CC) $(ASAN) bench/jpxrobust.c src/nitrojpx.c $(THREADLIBS) -lm -o $@

# Optional reference only; no OpenJPEG dependency in the library/viewers.
OPENJPEG_CFLAGS ?= $(shell pkg-config --cflags libopenjp2 2>/dev/null)
OPENJPEG_LIBS ?= $(shell pkg-config --libs libopenjp2 2>/dev/null)
bench/jpxverify: bench/jpxverify.c src/nitrojpx.c src/nitrojpx.h src/nitro_os.h src/nitro_bytes.h src/nitro_pixel.h src/nitro_mq.h
	$(CC) $(CFLAGS) $(OPENJPEG_CFLAGS) bench/jpxverify.c src/nitrojpx.c $(OPENJPEG_LIBS) $(THREADLIBS) -lm -o $@

bench/jpxbench: bench/jpxbench.c src/nitrojpx.c src/nitrojpx.h src/nitro_os.h src/nitro_bytes.h src/nitro_pixel.h src/nitro_mq.h
	$(CC) $(CFLAGS) bench/jpxbench.c src/nitrojpx.c $(THREADLIBS) -lm -o $@

bench/psdverify: bench/psdverify.c build/libnitro.a
	$(CC) -O3 $(CPUFLAGS) $(PORTFLAGS) -w -Isrc $^ $(THREADLIBS) -o $@

# portable benchmark of the three decoders (also builds on Linux, see BUILDING.md)
bench/nbench: bench/nbench.c build/libnitro.a
	$(CC) $(CFLAGS) -Isrc $^ $(THREADLIBS) -o $@

# nitropsd robustness test on damaged PSDs, with AddressSanitizer + UBSan
bench/psdrobust: bench/psdrobust.c src/nitropsd.c src/nitropsd.h src/nitropng.c src/nitropng.h src/nitro_os.h src/packbits.h src/nitro_bytes.h src/nitro_pixel.h
	$(CC) $(ASAN) bench/psdrobust.c src/nitropsd.c src/nitropng.c $(THREADLIBS) -o $@

bench/pngsplit: bench/pngsplit.c
	$(CC) -O3 $(CPUFLAGS) $< -lz -o $@

bench/freqprobe: bench/freqprobe.c
	$(CC) -O2 $< -o $@

bench/sustain: bench/sustain.c build/libnitro.a
	$(CC) -O2 -Isrc $^ -o $@

tools: bench/bench bench/verify bench/robust bench/freqprobe bench/sustain bench/pngbench bench/pngsplit bench/pngverify bench/pngrobust bench/psdverify bench/psdrobust bench/bgrxverify \
       bench/nbench bench/rgbverify examples/nitroconvert

# Linux (or any clang + pthreads system): the tools without macOS APIs; verify and robust
# only once scripts/get-deps.sh has built libjpeg-turbo
LINUX_TOOLS := bench/nbench bench/pngverify bench/psdverify bench/pngrobust bench/psdrobust examples/nitroconvert \
               $(if $(wildcard $(LJT)/lib/libturbojpeg.a),bench/verify bench/robust bench/rgbverify)
linux: build/libnitro.a $(LINUX_TOOLS)
	@echo "built build/libnitro.a $(LINUX_TOOLS)$(if $(wildcard $(LJT)/lib/libturbojpeg.a),, (verify / robust: run scripts/get-deps.sh first))"

clean:
	rm -rf build nitroview nitroview-gnome nitroview-sdl nitroview-linux-x64.tar.gz nitroview-linux-arm64.tar.gz nitroview-gnome.flatpak nitroview.app nitroview.exe nitroview.zip nitroview.dmg \
	  bench/bench bench/verify bench/robust bench/freqprobe bench/sustain bench/pngbench bench/pngsplit \
	  bench/pngverify bench/pngrobust bench/jpxrobust bench/jpxverify bench/jpxbench bench/jxldec bench/jxlrobust bench/pcxrobust bench/cmykverify bench/psdverify bench/psdrobust bench/nbench bench/rgbverify bench/bgrxverify bench/*.exe \
	  examples/nitroconvert

# Windows (cross, llvm-mingw): self-contained .exe files, only system DLLs (UCRT: Windows 10 /
# Server 2016 and later). WINARCH=x86-64-v2 for CPUs without AVX2.
WINCC   ?= x86_64-w64-mingw32-clang
WINARCH ?= x86-64-v3
WINFLAGS = -O3 -march=$(WINARCH) $(X86JCC) $(NOERRNO) $(DEFS) -fblocks $(WARN) -static
# everything Windows is built again when WINARCH changes (the v2 and v3 builds share build/win/)
# or the optional parts do (NITROHEVC=1 left the WIC build in place)
WIN_STAMP := build/win/.arch-$(WINARCH)-$(CONFIG)
$(WIN_STAMP):
	@mkdir -p build/win
	@rm -f build/win/.arch-*
	@touch $@
bench/nbench.exe: bench/nbench.c build/win/libnitro.a $(LIB_HDR) $(WIN_STAMP)
	$(WINCC) $(WINFLAGS) -Isrc bench/nbench.c build/win/libnitro.a -lpthread -o $@
bench/psdverify.exe: bench/psdverify.c build/win/libnitro.a $(LIB_HDR) $(WIN_STAMP)
	$(WINCC) $(WINFLAGS) -w -Isrc bench/psdverify.c build/win/libnitro.a -lpthread -o $@
WINRES  ?= $(patsubst %clang,%windres,$(WINCC))
# (dwrite: nitro_font's list of the installed fonts, DirectWrite's system font set)
WINLIBS := -ld3d11 -ldxgi -ld3dcompiler -lwindowscodecs -lole32 -loleaut32 -lshlwapi -lshell32 -luser32 \
           -lgdi32 -ladvapi32 -luuid -ldxguid -lwinmm -ldwrite -lpthread
build/nitroview_res.o: packaging/nitroview.rc packaging/nitroview.ico
	@mkdir -p build
	$(WINRES) -I packaging $< -O coff -o $@
# The vector drawings in the Windows viewer too (same sources, cross-compiled into build/win/;
# zlib, which Windows lacks, from third_party/zlib into libnitrovec.a)
WINCXX  ?= $(patsubst %clang,%clang++,$(WINCC))
WINAR   ?= $(if $(findstring /,$(WINCC)),$(dir $(WINCC)))llvm-ar
WIN_OBJS := build/win/libnitrovec.a
WIN_DEFS := $(if $(VEC),-DNV_VECTOR)
WIN_CXXLIBS := $(if $(VEC),-lc++)
# AVIF: nitroavif with dav1d cross-compiled by scripts/get-deps.sh (WINCC=... set there too)
DAV1D_WIN := third_party/dav1d-win
WIN_DAV1D := $(if $(and $(filter-out 0,$(DAV1D)),$(wildcard $(DAV1D_WIN)/lib/libdav1d.a)),1)
WIN_AVIF  := $(if $(WIN_DAV1D),-DNV_DAV1D -I$(DAV1D_WIN)/include)
# the libraries, cross-compiled (nitroavif in libnitro with dav1d-win); rebuilt when WINARCH changes
build/win/%: CC = $(WINCC)
build/win/%: CXX = $(WINCXX)
build/win/%: AR = $(WINAR)
build/win/%: TCPU = -march=$(WINARCH) $(X86JCC) $(NOERRNO) $(DEFS)
build/win/%: TPORT = -fblocks -static
build/win/libnitro.a: LIB_AVIF = $(if $(WIN_DAV1D),src/nitroavif.c)
build/win/libnitro.a: LIB_DEFS = $(WIN_AVIF)
# (the parts' stamps by name: a pattern's prerequisite reaches no file, the libraries came out of
# the build before for the other WINARCH)
build/win/libnitro.a build/win/libnitrovec.a $(filter %/.built,$(call vec_stamps,build/win,zlib)): $(WIN_STAMP)
nitroview.exe: src/nitroview_win.c $(VIEWER_SRC) $(VIEWER_HDR) build/win/libnitro.a $(LIB_HDR) build/nitroview_res.o $(WIN_OBJS) \
               $(WIN_STAMP) Makefile
	$(WINCC) $(WINFLAGS) $(WIN_DEFS) $(WIN_AVIF) -Ibuild -Isrc -municode src/nitroview_win.c $(VIEWER_SRC) build/win/libnitro.a \
	  $(if $(WIN_DAV1D),$(DAV1D_WIN)/lib/libdav1d.a) build/nitroview_res.o $(WIN_OBJS) $(WINLIBS) $(WIN_CXXLIBS) -o $@
windows: nitroview.exe bench/nbench.exe bench/psdverify.exe
	@echo "built nitroview.exe bench/nbench.exe bench/psdverify.exe (Windows x64, $(WINARCH), drawings: $(if $(VEC),yes,no), AVIF: $(if $(WIN_AVIF),yes,no), HEIC: $(if $(filter 1,$(NITROHEVC)),nitrohevc,WIC))"

# Distribution. zip: ditto keeps the signature and the bundle's attributes (like Finder > Compress).
zip: app
	rm -f nitroview.zip
	ditto -c -k --keepParent nitroview.app nitroview.zip
	@echo "built nitroview.zip"

# dmg: the app + a link to /Applications, compressed
dmg: app
	rm -rf build/dmg nitroview.dmg
	mkdir -p build/dmg
	ditto nitroview.app build/dmg/nitroview.app
	ln -s /Applications build/dmg/Applications
	hdiutil create -volname NitroView -srcfolder build/dmg -ov -format UDZO -quiet nitroview.dmg
	$(if $(filter -,$(SIGN_ID)),,codesign --force --timestamp --sign "$(SIGN_ID)" nitroview.dmg)
	@echo "built nitroview.dmg"

# Apple's notarization of the signed dmg, then the ticket stapled to it (works offline too).
NOTARY_PROFILE ?=
notarize:
	@test "$(SIGN_ID)" != "-" -a -n "$(NOTARY_PROFILE)" || \
	  { echo "needs SIGN_ID=\"Developer ID Application: ...\" and NOTARY_PROFILE=... (see the Makefile header)"; exit 1; }
	xcrun notarytool submit nitroview.dmg --keychain-profile "$(NOTARY_PROFILE)" --wait
	xcrun stapler staple nitroview.dmg
	@echo "nitroview.dmg is notarized"

.PHONY: all app zip dmg notarize tools lib linux gnome gnome-register sdl sdl-dist flatpak windows clean deps ljt
