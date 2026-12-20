# Fonts, Images, and SVG

## Fonts

`square_font.cpp` resolves embedded Inter, platform font files and registered web faces. It maintains font data/face caches, uses stb_truetype for font metrics/glyph raster data and HarfBuzz for shaping. Shaping produces positioned glyphs used by inline layout and paint, so changes to font choice or shaping affect measured widths, wrapping, baselines, and final pixels.

The page loader collects `@font-face` rules and fetches candidate files before initial layout. Current registration accepts formats that stb_truetype can open (TTF/OTF); WOFF is not supported by this path. Font selection/caching is global code in the font module, while each document carries its own stylesheet declarations.

## Images

`square_image.cpp` recognizes/decode paths for PNG/JPEG/GIF through stb_image, WebP through vendored libwebp, and SVG through the SVG wrapper. Decoded images are converted to engine pixel storage and assigned dimensions. The platform `ImageCache` resolves URL keys against the base URL, prevents duplicate in-flight requests, and applies an LRU metadata cap (`SQRL_IMAGE_CACHE_MAX`, default 256). Decode work is separate from network fetch work.

Layout can query image dimensions through `ImageCacheView`; when a resource becomes available, refresh allows intrinsic sizing and paint to update. Cache eviction may drop metadata while underlying gfx pixels are retained until cleanup, as noted in the implementation.

## SVG

`square_svg.cpp` is a narrow adapter around vendored LunaSVG/PlutoVG. It accepts serialized markup and rasterizes to the engine target. Inline SVG is serialized by the DOM utility path; external SVG images enter through image decoding. The wrapper rejects oversized/deep hostile markup before handing it to the recursive parser. This does not imply full integration of all SVG DOM, scripting, or external resource semantics.

## Where to change things

- Font lookup/weight/fallback: `square_font.cpp`.
- Web font candidate policy/loading: CSS `@font-face` parsing plus page loader in `square_platform.cpp`.
- Image format sniff/decode and dimension extraction: `square_image.cpp`.
- URL cache, fetch deduplication and completion: `ImageCache` in `square_platform_internal.h` and hooks in `square_platform.cpp`.
- SVG security/raster behavior: `square_svg.cpp` and its call sites in `square_image.cpp`/paint.
- On-screen image placement: replaced-element sizing in layout and painting in `square_layout_paint.cpp`.
