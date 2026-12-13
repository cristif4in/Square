#!/usr/bin/env bash
# Square Browser Engine — Linux build script
set -e
cd "$(dirname "$0")"
OUT=${OUT:-build}
QJS=thirdparty/quickjs
WEBP=thirdparty/libwebp
HARFBUZZ=thirdparty/harfbuzz
CUI=thirdparty/CUI
CXX=${CXX:-g++}
CC=${CC:-gcc}
CXXFLAGS="-std=c++17 -O2 -g -fPIC -Wall -Wno-unused-variable -Wno-unused-function -Iinclude -Isrc -Ithirdparty -Ithirdparty/libwebp/src -Ithirdparty/brotli/c/include -I$CUI/include"
CFLAGS="-std=c99 -O2 -fPIC -Wall -Wno-unused-variable -Wno-unused-function -Wno-missing-field-initializers -Iinclude -Isrc -Ithirdparty -I$CUI/include"
QFLAGS="-I$QJS -D_GNU_SOURCE -DCONFIG_VERSION=\"$(cat $QJS/VERSION)\" -O2 -fPIC"
WEBPFLAGS="-O2 -fPIC -I$WEBP -I$WEBP/src -Wno-unused-function -Wno-unused-variable -Wno-attributes -Wno-sign-compare"
LDFLAGS="-shared -lz -lssl -lcrypto -lpthread -ldl -lm"
mkdir -p $OUT $OUT/webp

echo "[1/10] QuickJS (C)"
for f in quickjs libregexp libunicode cutils dtoa; do
  $CC -c $QFLAGS $QJS/$f.c -o $OUT/qjs_$f.o &
done
wait

echo "[2/10] libwebp (vendored decoder — dec/utils/dsp, encoder excluded)"
WP_SRCS=""
for f in $WEBP/src/dec/*.c $WEBP/src/utils/*.c $WEBP/src/dsp/*.c; do
  b=$(basename $f .c)
  case $b in cost|cost_*|enc|enc_*|cost_mips32|cost_mips_dsp_r2|cost_neon|cost_sse2|enc_mips32|enc_mips_dsp_r2|enc_msa|enc_neon|enc_sse2|enc_sse41) continue;; esac
  WP_SRCS="$WP_SRCS $f"
done
N=0
for f in $WP_SRCS; do
  $CC -c $WEBPFLAGS $f -o $OUT/webp/$(basename $f .c).o &
  N=$((N+1)); if [ $((N % 16)) -eq 0 ]; then wait; fi
done
wait

echo "[3/10] CUI library (core + software renderer)"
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
N=0
for f in $CUI_CORE_FILES; do
  [ -z "$f" ] && continue
  $CC -c $CFLAGS "$f" -o "$OUT/cui_$(basename "$f" .c).o" &
  N=$((N+1)); if [ $((N % 16)) -eq 0 ]; then wait; fi
done
wait
$CC -c $CFLAGS "$CUI/src/cui_font_data.c" -o "$OUT/cui_cui_font_data.o"
$CC -c $CFLAGS "$CUI/src/cui_inflate.c" -o "$OUT/cui_cui_inflate.o"
$CC -c $CFLAGS "$CUI/src/render/cui_render_sw.c" -o "$OUT/cui_cui_render_sw.o"

echo "[4/10] LunaSVG + PlutoVG + Brotli (vendored, compiled from source)"
SVG=thirdparty/svg
PLUTO=$SVG/plutovg
BROTLI=thirdparty/brotli
for f in plutovg-blend plutovg-canvas plutovg-font plutovg-matrix plutovg-paint plutovg-path plutovg-rasterize plutovg-surface plutovg-ft-math plutovg-ft-raster plutovg-ft-stroker; do
  $CC -c -O2 -fPIC -DPLUTOVG_BUILD -DPLUTOVG_BUILD_STATIC -I$PLUTO/include -I$PLUTO/source -Wno-sign-compare -Wno-unused-function $PLUTO/source/$f.c -o $OUT/pluto_$f.o &
done
wait
for f in lunasvg graphics svgelement svggeometryelement svgpaintelement svgparser svgproperty svglayoutstate svgrenderstate svgtextelement; do
  $CXX -c -std=c++17 -O2 -fPIC -DLUNASVG_BUILD -DLUNASVG_BUILD_STATIC -DPLUTOVG_BUILD_STATIC -I$SVG/include -I$SVG/source -I$PLUTO/include -Wno-sign-compare -Wno-unused-function $SVG/source/$f.cpp -o $OUT/luna_$f.o &
done
wait
for f in $BROTLI/c/dec/bit_reader.c $BROTLI/c/dec/decode.c $BROTLI/c/dec/dec_static_init.c $BROTLI/c/dec/huffman.c $BROTLI/c/dec/prefix.c $BROTLI/c/dec/state.c $BROTLI/c/common/constants.c $BROTLI/c/common/context.c $BROTLI/c/common/dictionary.c $BROTLI/c/common/platform.c $BROTLI/c/common/shared_dictionary.c $BROTLI/c/common/transform.c; do
  $CC -c -O2 -fPIC -I$BROTLI/c/include -I$BROTLI/c -Wno-sign-compare -Wno-unused-function $f -o $OUT/brotli_$(basename $f .c).o &
done
wait

echo "[5/10] HarfBuzz (vendored, amalgamated shaping core)"
$CXX -c -std=c++17 -O2 -fPIC -I$HARFBUZZ/src -Wno-unused-function -Wno-unused-variable -Wno-sign-compare $HARFBUZZ/src/harfbuzz.cc -o $OUT/harfbuzz.o
echo "[6/10] Embedded fonts"
$CC -c -fPIC thirdparty/fonts_embed.c -o $OUT/fonts_embed.o

echo "[7/10] Engine modules (C++)"
for f in square_content square_css square_style square_layout_common square_layout_inline square_layout_block square_layout_flex square_layout_grid square_layout_table square_layout_paint square_css_selectors square_css_values square_font square_image square_svg square_gfx square_net square_platform square_platform_dom square_platform_js square_platform_api; do
  $CXX -c $CXXFLAGS src/$f.cpp -o $OUT/$f.o &
done
wait

echo "[8/10] libsquare.so"
$CXX -shared -o $OUT/libsquare.so \
  $OUT/qjs_*.o $OUT/fonts_embed.o $OUT/webp/*.o $OUT/pluto_*.o $OUT/luna_*.o $OUT/brotli_*.o $OUT/harfbuzz.o \
  $OUT/square_css.o $OUT/square_style.o $OUT/square_content.o $OUT/square_layout_common.o $OUT/square_layout_inline.o $OUT/square_layout_block.o $OUT/square_layout_flex.o $OUT/square_layout_grid.o $OUT/square_layout_table.o $OUT/square_layout_paint.o $OUT/square_css_selectors.o $OUT/square_css_values.o $OUT/square_font.o $OUT/square_image.o $OUT/square_svg.o $OUT/square_gfx.o \
  $OUT/square_net.o $OUT/square_platform.o $OUT/square_platform_dom.o $OUT/square_platform_js.o $OUT/square_platform_api.o \
  -lz -lssl -lcrypto -lpthread -ldl -lm

echo "[9/10] square_engine (engine test harness)"
$CXX -std=c++17 -O2 -Iinclude test/engine_main.cpp -o $OUT/square_engine \
  -L$OUT -lsquare -Wl,-rpath,'$ORIGIN' -lpthread

echo "[10/10] square_browser (browser app with CUI)"
$CXX -std=c++17 -O2 -Iinclude -I$CUI/include app/browser_main.cpp app/browser_x11.cpp app/cui_browser_ui.cpp \
  $OUT/cui_*.o \
  -o $OUT/square_browser \
  -L$OUT -lsquare -Wl,-rpath,'$ORIGIN' -lpthread -lX11 -lm

echo "Done: $OUT/libsquare.so $OUT/square_engine $OUT/square_browser"
