#!/usr/bin/env bash
# Square Browser Engine — Windows x64 cross-build (zig cc), runnable from Linux.
# Produces build-win/square.dll + square_engine.exe + square_browser.exe
set -e
cd "$(dirname "$0")"
ZIG=${ZIG:-../tools/zig/zig}
OUT=build-win
QJS=thirdparty/quickjs
ZLIB=thirdparty/zlib
WEBP=thirdparty/libwebp
CUI=thirdparty/CUI
QVER=$(cat $QJS/VERSION)
T=x86_64-windows-gnu
mkdir -p $OUT/webp

CFLAGS="-O2 -I$QJS -Ithirdparty/winshim -DCONFIG_VERSION=\"\\\"$QVER\\\"\""
CUIFLAGS="-std=c99 -O2 -Wno-unused-variable -Wno-unused-function -Wno-missing-field-initializers -Iinclude -Isrc -Ithirdparty -I$CUI/include"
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
# Explicit CUI source file list (find/glob not available in all CI shells)
CUI_CORE_FILES="
  $CUI/src/cui_actions.c
  $CUI/src/cui_ai.c
  $CUI/src/cui_bidi.c
  $CUI/src/cui_canvas.c
  $CUI/src/cui_charts.c
  $CUI/src/cui_chrome.c
  $CUI/src/cui_code.c
  $CUI/src/cui_controls.c
  $CUI/src/cui_core.c
  $CUI/src/cui_creative.c
  $CUI/src/cui_curves.c
  $CUI/src/cui_data.c
  $CUI/src/cui_devpanels.c
  $CUI/src/cui_devtools.c
  $CUI/src/cui_devviews.c
  $CUI/src/cui_dials.c
  $CUI/src/cui_diff.c
  $CUI/src/cui_disclosure.c
  $CUI/src/cui_dock.c
  $CUI/src/cui_draw.c
  $CUI/src/cui_editor.c
  $CUI/src/cui_emoji.c
  $CUI/src/cui_extras.c
  $CUI/src/cui_files.c
  $CUI/src/cui_flame.c
  $CUI/src/cui_graph.c
  $CUI/src/cui_grid.c
  $CUI/src/cui_hex.c
  $CUI/src/cui_image.c
  $CUI/src/cui_instrument.c
  $CUI/src/cui_layout.c
  $CUI/src/cui_loading.c
  $CUI/src/cui_markdown.c
  $CUI/src/cui_media.c
  $CUI/src/cui_month.c
  $CUI/src/cui_motion.c
  $CUI/src/cui_nodes.c
  $CUI/src/cui_overlay.c
  $CUI/src/cui_photo.c
  $CUI/src/cui_pickers.c
  $CUI/src/cui_planning.c
  $CUI/src/cui_regex.c
  $CUI/src/cui_shape.c
  $CUI/src/cui_social.c
  $CUI/src/cui_strings.c
  $CUI/src/cui_terminal.c
  $CUI/src/cui_text.c
  $CUI/src/cui_textedit.c
  $CUI/src/cui_theme.c
  $CUI/src/cui_timeline.c
  $CUI/src/cui_tools.c
  $CUI/src/cui_tour.c
  $CUI/src/cui_treetable.c
  $CUI/src/cui_viz.c
  $CUI/src/cui_voice.c
  $CUI/src/cui_widgets.c
"
for f in $CUI_CORE_FILES; do
  [ -z "$f" ] && continue
  b=$(basename "$f" .c)
  $ZIG cc -target $T $CUIFLAGS -c "$f" -o $OUT/cui_$b.o &
done
wait
$ZIG cc -target $T $CUIFLAGS -c $CUI/src/cui_font_data.c -o $OUT/cui_cui_font_data.o
$ZIG cc -target $T $CUIFLAGS -c $CUI/src/cui_inflate.c -o $OUT/cui_cui_inflate.o
$ZIG cc -target $T $CUIFLAGS -c $CUI/src/render/cui_render_sw.c -o $OUT/cui_cui_render_sw.o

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
CXXFLAGS="-std=c++17 -O2 -DSQUARE_BUILD_DLL -Iinclude -Isrc -Ithirdparty -I$WEBP/src -I$ZLIB -I$BROTLI/c/include -I$CUI/include"
for f in square_content square_css square_style square_layout_common square_layout_inline square_layout_block square_layout_flex square_layout_grid square_layout_table square_layout_paint square_css_selectors square_css_values square_font square_image square_svg square_gfx square_net square_platform square_platform_dom square_platform_js square_platform_api; do
  $ZIG c++ -target $T $CXXFLAGS -c src/$f.cpp -o $OUT/$f.o
done
$ZIG c++ -target $T $CXXFLAGS -c app/cui_browser_ui.cpp -o $OUT/cui_browser_ui.o
$ZIG c++ -target $T -std=c++17 -O2 -Iinclude -I$CUI/include -c test/engine_main.cpp -o $OUT/engine_main.o
$ZIG c++ -target $T -std=c++17 -O2 -Iinclude -I$CUI/include -c app/browser_main.cpp -o $OUT/browser_main.o
$ZIG c++ -target $T -std=c++17 -O2 -Iinclude -I$CUI/include -c app/browser_win32.cpp -o $OUT/browser_win32.o

echo "[8/8] square.dll + executables"
$ZIG c++ -target $T -shared -o $OUT/square.dll \
  $OUT/qjs_*.o $OUT/z_*.o $OUT/webp/*.o $OUT/pluto_*.o $OUT/luna_*.o $OUT/brotli_*.o $OUT/fonts_embed.o $OUT/square_*.o \
  -static-libgcc -static-libstdc++ -lws2_32 -lcrypt32 -ladvapi32 -lsecur32 -lm
$ZIG dlltool -d build-win/square.def -l $OUT/libsquare.a -m i386:x86-64
$ZIG c++ -target $T -std=c++17 -O2 -Iinclude $OUT/engine_main.o $OUT/libsquare.a -o $OUT/square_engine.exe -lws2_32 -lcrypt32 -ladvapi32 -lsecur32 -lwsock32 -lm
$ZIG c++ -target $T -std=c++17 -O2 -Iinclude -I$CUI/include $OUT/browser_main.o $OUT/browser_win32.o $OUT/cui_browser_ui.o $OUT/cui_*.o $OUT/libsquare.a -o $OUT/square_browser.exe -lws2_32 -lcrypt32 -ladvapi32 -lsecur32 -lwsock32 -lgdi32 -luser32 -lshell32 -lm

echo "Done: $OUT/square.dll $OUT/square_engine.exe $OUT/square_browser.exe"
