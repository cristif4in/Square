#!/usr/bin/env bash
# Square Browser Engine — Windows x64 cross-build (zig cc), runnable from Linux.
# Produces Build/square.dll + square_engine.exe + square_tab_process.exe + square.exe
set -e
cd "$(dirname "$0")"
ZIG=${ZIG:-../tools/zig/zig}
OUT=Build
QJS=thirdparty/quickjs
ZLIB=thirdparty/zlib
WEBP=thirdparty/libwebp
CUI=thirdparty/CUI
QVER=$(cat $QJS/VERSION)
T=x86_64-windows-gnu
mkdir -p "$OUT" "$OUT/webp"

CFLAGS="-O2 -I$QJS -Ithirdparty/winshim -DCONFIG_VERSION=\"\\\"$QVER\\\"\""
CUIFLAGS="-std=c99 -O2 -Wno-unused-variable -Wno-unused-function -Wno-missing-field-initializers -Iinclude -Isrc -Ithirdparty -Ithirdparty/CUI/include"
echo "[1/8] QuickJS (C)"
$ZIG cc -target $T -O1 -I$QJS -Ithirdparty/winshim -DCONFIG_VERSION="\"$QVER\"" -c $QJS/quickjs.c -o $OUT/qjs_quickjs.o
for f in libregexp libunicode cutils dtoa; do
  $ZIG cc -target $T -O2 -I$QJS -Ithirdparty/winshim -DCONFIG_VERSION="\"$QVER\"" -c $QJS/$f.c -o $OUT/qjs_$f.o
done

echo "[2/8] zlib"
for f in adler32 crc32 inflate inffast inftrees zutil deflate trees; do
  $ZIG cc -target $T -O2 -I$ZLIB -c $ZLIB/$f.c -o $OUT/z_$f.o
done

echo "[3/8] libwebp (vendored decoder)"
WP_SRCS=""
for f in $WEBP/src/dec/*.c $WEBP/src/utils/*.c $WEBP/src/dsp/*.c; do
  b=$(basename $f .c)
  case $b in cost|cost_*|enc|enc_*|cost_mips32|cost_mips_dsp_r2|cost_neon|cost_sse2|enc_mips32|enc_mips_dsp_r2|enc_msa|enc_neon|enc_sse2|enc_sse41) continue;; esac
  WP_SRCS="$WP_SRCS $f"
done
for f in $WP_SRCS; do
  $ZIG cc -target $T -O2 -I$WEBP -I$WEBP/src -Wno-unused-function -Wno-unused-variable -Wno-attributes -Wno-sign-compare -c $f -o $OUT/webp/$(basename $f .c).o &
done
wait

echo "[4/8] CUI library (core + software renderer)"
if [ ! -d thirdparty/CUI/src ]; then
  echo "error: thirdparty/CUI sources missing (empty submodule?)" >&2
  echo "       run: git submodule update --init thirdparty/CUI" >&2
  exit 1
fi
CUIFLAGS="-std=c99 -O2 -Wno-unused-variable -Wno-unused-function -Wno-missing-field-initializers -Wno-format -Wno-aggressive-loop-optimizations -Iinclude -Isrc -Ithirdparty -Ithirdparty/CUI/include"
CUI_OBJS=""
pids=""
for f in thirdparty/CUI/src/cui_*.c thirdparty/CUI/src/render/cui_render_sw.c; do
  b=$(basename "$f" .c)
  [ -f "$f" ] || continue
  obj="$OUT/cui_$b.o"
  CUI_OBJS="$CUI_OBJS $obj"
  $ZIG cc -target $T $CUIFLAGS -c "$f" -o "$obj" &
  pids="$pids $!"
done
for p in $pids; do wait $p || exit $?; done
if [ -z "$CUI_OBJS" ] || ! ls $CUI_OBJS >/dev/null 2>&1; then
  echo "error: no CUI objects built — thirdparty/CUI sources missing?" >&2
  echo "       run: git submodule update --init thirdparty/CUI" >&2
  exit 1
fi

echo "[5/8] LunaSVG + PlutoVG + Brotli (vendored, compiled from source)"
SVG=thirdparty/svg
PLUTO=$SVG/plutovg
BROTLI=thirdparty/brotli
for f in plutovg-blend plutovg-canvas plutovg-font plutovg-matrix plutovg-paint plutovg-path plutovg-rasterize plutovg-surface plutovg-ft-math plutovg-ft-raster plutovg-ft-stroker; do
  $ZIG cc -target $T -O2 -DPLUTOVG_BUILD -DPLUTOVG_BUILD_STATIC -I$PLUTO/include -I$PLUTO/source -Wno-sign-compare -Wno-unused-function -c $PLUTO/source/$f.c -o $OUT/pluto_$f.o
done
for f in lunasvg graphics svgelement svggeometryelement svgpaintelement svgparser svgproperty svglayoutstate svgrenderstate svgtextelement; do
  $ZIG c++ -target $T -std=c++17 -O2 -DLUNASVG_BUILD -DLUNASVG_BUILD_STATIC -DPLUTOVG_BUILD_STATIC -I$SVG/include -I$SVG/source -I$PLUTO/include -Wno-sign-compare -Wno-unused-function -c $SVG/source/$f.cpp -o $OUT/luna_$f.o
done
for f in $BROTLI/c/dec/bit_reader.c $BROTLI/c/dec/decode.c $BROTLI/c/dec/dec_static_init.c $BROTLI/c/dec/huffman.c $BROTLI/c/dec/prefix.c $BROTLI/c/dec/state.c $BROTLI/c/common/constants.c $BROTLI/c/common/context.c $BROTLI/c/common/dictionary.c $BROTLI/c/common/platform.c $BROTLI/c/common/shared_dictionary.c $BROTLI/c/common/transform.c; do
  $ZIG cc -target $T -O2 -I$BROTLI/c/include -I$BROTLI/c -Wno-sign-compare -Wno-unused-function -c $f -o $OUT/brotli_$(basename $f .c).o
done

echo "[6/8] fonts"
$ZIG cc -target $T -O2 -c thirdparty/fonts_embed.c -o $OUT/fonts_embed.o

echo "[7/8] engine modules (C++)"
CXXFLAGS="-std=c++17 -O2 -DSQUARE_BUILD_DLL -Iinclude -Isrc -Ithirdparty -I$WEBP/src -I$ZLIB -I$BROTLI/c/include -Ithirdparty/CUI/include"
for f in square_content square_css square_style square_layout_common square_layout_inline square_layout_block square_layout_flex square_layout_grid square_layout_table square_layout_paint square_css_selectors square_css_values square_font square_image square_svg square_gfx square_net square_platform square_platform_dom square_platform_js square_platform_js_events square_platform_api viewport zoom_viewport EventStateManager renderer_gl renderer_dx11; do
  $ZIG c++ -target $T $CXXFLAGS -c src/$f.cpp -o $OUT/$f.o
done
$ZIG c++ -target $T $CXXFLAGS -c app/cui_browser_ui.cpp -o $OUT/cui_browser_ui.o
$ZIG c++ -target $T -std=c++17 -O2 -Iinclude -Ithirdparty/CUI/include -c test/engine_main.cpp -o $OUT/engine_main.o
$ZIG c++ -target $T -std=c++17 -O2 -Iinclude -Ithirdparty/CUI/include -c app/browser_main.cpp -o $OUT/browser_main.o
$ZIG c++ -target $T -std=c++17 -O2 -Iinclude -Ithirdparty/CUI/include -c app/browser_win32.cpp -o $OUT/browser_win32.o
$ZIG c++ -target $T -std=c++17 -O2 -Iinclude -c app/remote_instance.cpp -o $OUT/remote_instance.o
$ZIG c++ -target $T -std=c++17 -O2 -Iinclude -c app/tab_main.cpp -o $OUT/tab_main.o

echo "[8/8] square.dll + executables"
$ZIG c++ -target $T -shared -o $OUT/square.dll \
  $OUT/qjs_*.o $OUT/z_*.o $OUT/webp/*.o $OUT/pluto_*.o $OUT/luna_*.o $OUT/brotli_*.o $OUT/fonts_embed.o $OUT/square_*.o $OUT/viewport.o $OUT/zoom_viewport.o \
  $OUT/renderer_gl.o $OUT/renderer_dx11.o \
  -static-libgcc -static-libstdc++ -Linclude -lws2_32 -lcrypt32 -ladvapi32 -lsecur32 -lm -lopengl32 -ld3d11 -ldxgi
$ZIG dlltool -d $OUT/square.def -l $OUT/libsquare.a -m i386:x86-64
$ZIG c++ -target $T -std=c++17 -O2 -Iinclude $OUT/engine_main.o $OUT/libsquare.a -o $OUT/square_engine.exe -lws2_32 -lcrypt32 -ladvapi32 -lsecur32 -lwsock32 -lm
$ZIG c++ -target $T -std=c++17 -O2 -Iinclude $OUT/tab_main.o $OUT/libsquare.a -o $OUT/square_tab_process.exe -lws2_32 -lcrypt32 -ladvapi32 -lsecur32 -lwsock32 -lm
$ZIG c++ -target $T -std=c++17 -O2 -Iinclude -Ithirdparty/CUI/include $OUT/browser_main.o $OUT/browser_win32.o $OUT/cui_browser_ui.o $OUT/remote_instance.o $CUI_OBJS -o $OUT/square.exe -lws2_32 -lcrypt32 -ladvapi32 -lsecur32 -lwsock32 -lgdi32 -luser32 -lshell32 -lm
$ZIG c++ -target $T -std=c++17 -O2 tools/benchmarkTool.cpp -o $OUT/benchmarkTool.exe

echo "Done: $OUT/square.dll $OUT/square_engine.exe $OUT/square_tab_process.exe $OUT/square.exe"
