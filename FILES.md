# Files

**Decoders** (`src/`)
- `nitrojpeg.c/.h`: parallel JPEG decoder (own Huffman decoding, AVX2 / NEON IDCT; 12-bit sequential ones into 16-bit planes for DICOM); with `NJ_REFERENCE` also the libjpeg-turbo based comparison code
- `nitropng.c/.h`: parallel PNG decoder
- `png_wuffs.c/.h`: the optional Wuffs path for interlaced PNGs
- `nitropsd.c/.h`: parallel PSD / PSB merged-image decoder
- `nitroheic.c/.h`: HEIC (HEIF) reading, the tiles handled in parallel
- `nitrohevc.c/.h`: our optional HEVC intra decoder (`NITROHEVC=1`)
- `nitroavif.c/.h`: AVIF (AV1 through dav1d, our color conversion)
- `heif.h`: the HEIF structure, shared by nitroheic and nitroavif
- `nitrodng.c/.h`: DNG, Panasonic RW2 and Sony ARW raw development (lossless JPEG, demosaicing, color)
- `nitrowebp.c/.h`: lossy WebP (VP8) decoder
- `nitrotiff.c/.h`: TIFF decoder (strips / tiles in parallel)
- `tiff.h`: reading TIFF directories, shared by nitrotiff, nitrodng, nitrojpeg (raw files, EXIF), nitropng and nitrowebp
- `jpeg_markers.h`: walking a JPEG stream's marker segments (garbage and fill bytes skipped), shared by nitrojpeg, nitrodng (lossless JPEG), nitrodicom and the macOS viewer
- `packbits.h`: PackBits run-length decoding (forgiving: a damaged run cut, the rest zero), shared by nitrotiff, nitropsd and nitrodicom
- `nitro_bytes.h`: big- and little-endian integers read from bytes (`be16`, `le32` ...), for the decoders and the drawings' readers
- `nitro_pixel.h`: the small integer arithmetic of the pixel loops (a sample under an alpha, a clamp to 8 bits, 16 bits to 8, an n-bit sample of a row, min / max / division rounded up), for the decoders and the drawings' readers
- `nitrosvg.cpp/.h`: SVG with lunasvg and plutovg; a sprite of symbols as a sheet of them
- `nitrodxf.cpp/.h`: DXF, our own reader, drawn with plutovg
- `nitrodwg.cpp/.h`: DWG (R13 – R2018, not R2007), our own reader, for nitrodxf
- `nitrometa.cpp/.h`: WMF / EMF, our own reader (also the pictures inside Visio and CorelDRAW files), drawn with plutovg
- `nitrocdr.cpp/.h`: CorelDRAW with libcdr and Visio with libvisio (one painter for librevenge's drawing interface), drawn with plutovg; the pictures inside through nitrometa, nitrotiff and nitrodxf (an embedded DWG)
- `nitrodio.cpp/.h`: draw.io, our own reader (libxml2, zlib), drawn with plutovg
- `nitroosm.cpp/.h`: OpenStreetMap XML (.osm), our own reader (libxml2), drawn with plutovg in OpenStreetMap Carto's colours
- `nitropdf.cpp/.h`: PDF over pdfparse3, our own renderer, drawn with plutovg
- `nitroai.cpp/.h`: Adobe Illustrator 1–8 documents (PostScript, also as EPS), read into a PDF page for nitropdf
- `nitrojbig2.c/.h`: JBIG2 decoder for nitropdf's scanned pages, written from the ITU-T T.88 standard
- `nitrojpx.c/.h`: dependency-free JPEG 2000 Part 1 decoder, written from ITU-T T.800, and HTJ2K (T.814, its block decoder ported from OpenJPH): JP2 / J2K / JPH files (through nitro_load) and PDF's JPXDecode
- `nitrojxl.c/.h`: dependency-free JPEG XL decoder (container, VarDCT, Modular, Gaborish / EPF, ICC), from the specification with parts of J40 and libjxl (see its header)
- `nitrodicom.c/.h`: DICOM pictures (medical images), written from the DICOM standard: the data set, uncompressed / RLE / JPEG (8 and 12-bit) / lossless JPEG / JPEG 2000 / HTJ2K / JPEG XL pixel data (with nitrojpeg, nitrodng's lossless JPEG decoder, nitrojpx and nitrojxl), the grey window and the palettes
- `nitropcx.c/.h`: PCX (ZSoft PC Paintbrush) decoder: 1–8-bit palette images in 1–4 planes (CGA / EGA / VGA palettes), 24-bit RGB; the bands of rows decoded in parallel
- `nitro_cmyk.c/.h`: CMYK → RGB as Acrobat shows it (`nitro_cmyk_table.h`: PDFium's table), and a PDF's own ICC profiles (gray, RGB, CMYK) through lcms2, for nitropdf's colors and CMYK JPEGs
- `nitrodjvu.c/.h`: DjVu documents (the IFF container, JB2 masks, BZZ for the directory, the layers put together), written from the DjVu Reference
- `nitroiw44.c/.h`: DjVu's wavelet pictures (IW44: a page's background and foreground layers) into YCbCr planes
- `nitro_zp.h`: the Z'-coder, DjVu's arithmetic decoder (nitrodjvu, nitroiw44)
- `nitro_mq.h`: the MQ coder's decoder, the arithmetic decoder of JPEG 2000 code-blocks and JBIG2 regions (nitrojpx, nitrojbig2)
- `nitro_bilevel.h`: the bilevel bitmap nitrojbig2 and nitrodjvu build their pages of
- `nitrotype.cpp/.h`: font files (TrueType, OpenType, collections, Type 1, WOFF, WOFF2, EOT, SVG fonts) as a specimen: sample lines and every glyph, FreeType's outlines drawn with plutovg
- `nitro_ft.h`: a FreeType glyph's outline as a plutovg path, shared by nitropdf and nitrotype
- `nitro_xmltag.h`: an XML text's tags one by one (nitrotype: an SVG font's glyphs; nitrosvg: a sprite's symbols)
- `nitro_num.h`: numbers read and written with '.' whatever the process's locale is (nitropdf, nitrodio, nitrocdr, nitrotype)
- `nitroalloc.cpp`: the vector renderers' mimalloc hookup
- `nitro_os.h`: what the decoders need from the OS (parallel loop, clock, CPU count)

**The library**
- `src/nitro_load.c/.h`: file → decoded image with the decoders above (the library's face, what the viewers use)
- `src/nitro_convert.c/.h`: its planes → RGB
- `examples/nitroconvert.c`: the example program on the library, any image → BMP
- `examples/nitrodraw.c`: the example program on libnitrovec, a page of any drawing → BMP
- `src/nitro_prefetch.c/.h`: the viewers' shared prefetching loader
- `src/nitro_view.h`: the viewers' shared zoom arithmetic, a drawing's sharp detail rules and window title
- `src/nitro_help.h`: the help text of the macOS, Windows and SDL viewers (`-h`), with what differs between them
- `src/nitro_vector.c/.h` (in libnitrovec.a, with the readers below): the viewers' vector drawings (SVG, DXF / DWG, WMF / EMF, CorelDRAW, Visio, draw.io, OpenStreetMap behind one interface: loading, pages, rendering in parallel bands, the thread limit, the background setting; what the four viewers do alike: a page rendered in full for the target size, the part rendered sharp when zoomed in, the window title's tail)
- `src/nitro_draw.h`: what the display-list renderers share (the backgrounds, a render's canvas over the caller's buffer, the cancel callback, an item's box against the view and plutovg's fixed point, the boxes of paths and turned rectangles, the union of boxes a page's area is made of)
- `src/nitro_font.cpp/.h`: the vector renderers' fonts, one index of the installed font files and their faces for nitrosvg (lunasvg asks it for every font), nitrodxf, nitrometa, nitrocdr and nitrodio, and the lock they draw under

**The viewers**
- `src/nitroview.m`: Cocoa + Metal
- `src/shaders.metal`: its GPU shaders (color conversion, drawing), embedded at build time
- `packaging/Info.plist`: the Mac app's settings and the file types it opens
- `packaging/icon.png`: the app's icon
- `src/nitroview_win.c`: Win32 + Direct3D 11 + WIC
- `packaging/nitroview.ico/.rc`: its icon
- `src/gnome/`: GTK 4 + libadwaita
- `packaging/gnome/`: desktop integration
- `packaging/flatpak/`: the Flatpak manifest
- `src/nitroview_sdl.c`: SDL3 + OpenGL
- `Makefile`: every build (see [BUILDING.md](BUILDING.md))
- `scripts/get-deps.sh`: downloads and builds the optional dependencies
- `patches/`: the librevenge, libxml2, libcdr and libvisio fixes it applies (libcdr's and libvisio's: those not upstream), libxml2's configuration, libvisio's token tables

**The project**
- `shell.nix`: a Nix shell with the build tools
- `.github/workflows/macos-release.yml`: the notarized macOS release (build, sign, notarize, publish)
- `.github/workflows/macos-release-finish.yml`: finishes a release whose notarization took longer
- `docs/logo.webp`: the README's logo

**Tests and benchmarks** (`bench/`)
- `bench.m`: decoder benchmark (macOS, all decoders)
- `nbench.c`: the portable one (nitrojpeg / nitropng / nitropsd)
- `verify.c`: bit-exactness and sync statistics vs libjpeg-turbo
- `rgbverify.c`: nitro_convert's RGB vs libjpeg-turbo's
- `bgrxverify.m`: nitrotiff's and nitropng's BGRX vs ImageIO
- `robust.c`: damaged JPEG files under ASan
- `pngrobust.c`: damaged PNG files under ASan
- `jpxrobust.c`: damaged JPEG 2000 codestreams and JP2 containers under ASan / UBSan
- `jpxverify.c`: optional OpenJPEG reference comparison and generated JPEG 2000 coding-style tests
- `jpxbench.c`: JPEG 2000 decode timing and checksums, serial or parallel
- `jxldec.c`: JPEG XL to a 16-bit RGBA PAM, with the decode time
- `jxltest.sh`, `jxlcompare.py`: nitrojxl against libjxl's djxl over sample files (numpy)
- `jxlrobust.c`: damaged JPEG XL files under ASan / UBSan
- `pcxrobust.c`: damaged PCX files under ASan / UBSan, decoded on one thread and in parallel (the same picture)
- `jxlcontainer.c`: JPEG XL container (box) parsing tests
- `jpxpdfverify.py`: rendered PDF regressions for JPX colour spaces, palettes, masks and alpha (Pillow)
- `psdrobust.c`: damaged PSD files under ASan
- `pngbench.m`: PNG decoder comparison
- `pngsplit.c`: PNG decoding's time split
- `pngverify.c`: nitropng byte-exactness vs zlib
- `mkpsd.py`: test PSD writer (every compression)
- `psdverify.c`: all compressions vs raw
- `freqprobe.c`: clock measurement
- `sustain.c`: sustained load
- `ab.sh`: noise-resistant A/B comparison
- `results/`: measured results

## Licenses

The viewer is MIT; the code it takes from others and the licenses of the optional dependencies are
in [LICENSE](LICENSE).
