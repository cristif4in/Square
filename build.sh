#!/usr/bin/env bash
# Square Browser Engine — Linux build script
set -e
cd "$(dirname "$0")"
# Wait for every compiler and preserve any failed job's exit status.
wait_all() {
  local status=0 pid
  for pid in $(jobs -p); do
    wait "$pid" || status=$?
  done
  return "$status"
}
OUT=Build
QJS=thirdparty/quickjs
WEBP=thirdparty/libwebp
HARFBUZZ=thirdparty/harfbuzz
CUI=thirdparty/CUI
CXX=${CXX:-g++}
CC=${CC:-gcc}
CXXFLAGS="-std=c++17 -O2 -g -fPIC -Wall -Wno-unused-variable -Wno-unused-function -Iinclude -Isrc -Ithirdparty -Ithirdparty/libwebp/src -Ithirdparty/brotli/c/include -Ithirdparty/CUI/include"
CFLAGS="-std=c99 -O2 -fPIC -Wall -Wno-unused-variable -Wno-unused-function -Wno-missing-field-initializers -Iinclude -Isrc -Ithirdparty -Ithirdparty/CUI/include"
QFLAGS="-I$QJS -D_GNU_SOURCE -DCONFIG_VERSION=\"$(cat $QJS/VERSION)\" -O2 -fPIC"
WEBPFLAGS="-O2 -fPIC -I$WEBP -I$WEBP/src -Wno-unused-function -Wno-unused-variable -Wno-attributes -Wno-sign-compare"
LDFLAGS="-shared -lz -lssl -lcrypto -lpthread -ldl -lm"
mkdir -p "$OUT" "$OUT/webp"

echo "[1/10] QuickJS (C)"
for f in quickjs libregexp libunicode cutils dtoa; do
  $CC -c $QFLAGS $QJS/$f.c -o $OUT/qjs_$f.o &
done
wait_all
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
  N=$((N+1)); if [ $((N % 16)) -eq 0 ]; then wait_all; fi
done
wait_all
echo "[3/10] CUI library (core + software renderer)"
if [ ! -d thirdparty/CUI/src ]; then
  echo "error: thirdparty/CUI sources missing (empty submodule?)" >&2
  echo "       run: git submodule update --init thirdparty/CUI" >&2
  exit 1
fi
CFLAGS="-std=c99 -O2 -fPIC -Wall -Wno-unused-variable -Wno-unused-function -Wno-missing-field-initializers -Wno-format -Wno-aggressive-loop-optimizations -Iinclude -Isrc -Ithirdparty -Ithirdparty/CUI/include"
CUI_OBJS=""
pids=""
for f in thirdparty/CUI/src/cui_*.c thirdparty/CUI/src/render/cui_render_sw.c; do
  b=$(basename "$f" .c)
  [ -f "$f" ] || continue
  obj="$OUT/cui_$b.o"
  CUI_OBJS="$CUI_OBJS $obj"
  $CC -c $CFLAGS "$f" -o "$obj" &
  pids="$pids $!"
done
for p in $pids; do wait $p || exit $?; done
if [ -z "$CUI_OBJS" ] || ! ls $CUI_OBJS >/dev/null 2>&1; then
  echo "error: no CUI objects built — thirdparty/CUI sources missing?" >&2
  echo "       run: git submodule update --init thirdparty/CUI" >&2
  exit 1
fi

echo "[4/10] LunaSVG + PlutoVG + Brotli (vendored, compiled from source)"
SVG=thirdparty/svg
PLUTO=$SVG/plutovg
BROTLI=thirdparty/brotli
for f in plutovg-blend plutovg-canvas plutovg-font plutovg-matrix plutovg-paint plutovg-path plutovg-rasterize plutovg-surface plutovg-ft-math plutovg-ft-raster plutovg-ft-stroker; do
  $CC -c -O2 -fPIC -DPLUTOVG_BUILD -DPLUTOVG_BUILD_STATIC -I$PLUTO/include -I$PLUTO/source -Wno-sign-compare -Wno-unused-function $PLUTO/source/$f.c -o $OUT/pluto_$f.o &
done
wait_all
for f in lunasvg graphics svgelement svggeometryelement svgpaintelement svgparser svgproperty svglayoutstate svgrenderstate svgtextelement; do
  $CXX -c -std=c++17 -O2 -fPIC -DLUNASVG_BUILD -DLUNASVG_BUILD_STATIC -DPLUTOVG_BUILD_STATIC -I$SVG/include -I$SVG/source -I$PLUTO/include -Wno-sign-compare -Wno-unused-function $SVG/source/$f.cpp -o $OUT/luna_$f.o &
done
wait_all
for f in $BROTLI/c/dec/bit_reader.c $BROTLI/c/dec/decode.c $BROTLI/c/dec/dec_static_init.c $BROTLI/c/dec/huffman.c $BROTLI/c/dec/prefix.c $BROTLI/c/dec/state.c $BROTLI/c/common/constants.c $BROTLI/c/common/context.c $BROTLI/c/common/dictionary.c $BROTLI/c/common/platform.c $BROTLI/c/common/shared_dictionary.c $BROTLI/c/common/transform.c; do
  $CC -c -O2 -fPIC -I$BROTLI/c/include -I$BROTLI/c -Wno-sign-compare -Wno-unused-function $f -o $OUT/brotli_$(basename $f .c).o &
done
wait_all
echo "[5/10] HarfBuzz (vendored, amalgamated shaping core)"
$CXX -c -std=c++17 -O2 -fPIC -I$HARFBUZZ/src -Wno-unused-function -Wno-unused-variable -Wno-sign-compare -w $HARFBUZZ/src/harfbuzz.cc -o $OUT/harfbuzz.o
echo "[6/10] Embedded fonts"
$CC -c -fPIC thirdparty/fonts_embed.c -o $OUT/fonts_embed.o

echo "[7/10] Engine modules (C++)"
for f in square_content square_css square_style square_layout_common square_layout_inline square_layout_block square_layout_flex square_layout_grid square_layout_table square_layout_paint square_css_selectors square_css_values square_font square_image square_svg square_gfx square_net square_platform square_platform_dom square_platform_js square_platform_js_events square_platform_api viewport zoom_viewport EventStateManager renderer_gl; do
  $CXX -c $CXXFLAGS src/$f.cpp -o $OUT/$f.o &
done
wait_all
echo "[8/10] libsquare.so"
$CXX -shared -o $OUT/libsquare.so \
  $OUT/qjs_*.o $OUT/fonts_embed.o $OUT/webp/*.o $OUT/pluto_*.o $OUT/luna_*.o $OUT/brotli_*.o $OUT/harfbuzz.o \
  $OUT/square_css.o $OUT/square_style.o $OUT/square_content.o $OUT/square_layout_common.o $OUT/square_layout_inline.o $OUT/square_layout_block.o $OUT/square_layout_flex.o $OUT/square_layout_grid.o $OUT/square_layout_table.o $OUT/square_layout_paint.o $OUT/square_css_selectors.o $OUT/square_css_values.o $OUT/square_font.o $OUT/square_image.o $OUT/square_svg.o $OUT/square_gfx.o \
  $OUT/square_net.o $OUT/square_platform.o $OUT/square_platform_dom.o $OUT/square_platform_js.o $OUT/square_platform_js_events.o $OUT/square_platform_api.o $OUT/viewport.o $OUT/zoom_viewport.o $OUT/EventStateManager.o \
  $OUT/renderer_gl.o \
  -lz -lssl -lcrypto -lpthread -ldl -lm -lEGL -lGL

echo "[9/10] square_engine (engine test harness)"
$CXX -std=c++17 -O2 -Iinclude test/engine_main.cpp -o $OUT/square_engine \
  -L$OUT -lsquare -Wl,-rpath,'$ORIGIN' -lpthread

echo "[9b/10] square_tab_process (per-tab engine process)"
$CXX -std=c++17 -O2 -Iinclude app/tab_main.cpp -o $OUT/square_tab_process \
  -L$OUT -lsquare -Wl,-rpath,'$ORIGIN' -lpthread

echo "[10/10] square (browser app with CUI; engine runs in square_tab_process processes)"
$CXX -std=c++17 -O2 -Iinclude -Ithirdparty/CUI/include app/browser_main.cpp app/browser_x11.cpp app/cui_browser_ui.cpp app/remote_instance.cpp \
  $CUI_OBJS \
  -o $OUT/square \
  -lpthread -lX11 -lm

echo "Done: $OUT/libsquare.so $OUT/square_engine $OUT/square_tab_process $OUT/square"
