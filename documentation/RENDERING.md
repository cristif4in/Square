# Rendering and Painting

## Pipeline

Layout produces a `Box` tree and inline fragments. `paint_document` in `square_layout_paint.cpp` traverses it into a `Surface` using the software graphics routines in `square_gfx.cpp`. The resulting surface is stored as the latest instance frame and exposed through the C API or copied through tab IPC.

## Paint responsibilities

The paint traversal handles box backgrounds and layered backgrounds, borders, shadows, text and inline fragments, replaced content (images/SVG/controls), scrollbars, and positioned descendants. It establishes clipping for overflow/rounded corners/clip regions, tracks opacity, applies transforms and filters, and orders descendants that create stacking behavior. Paint order is not the same as DOM order in all cases; when diagnosing z-order, inspect the traversal and stacking-context collection in `square_layout_paint.cpp`.

`InlineFrag` is the bridge from inline layout to paint: text runs carry shaping/font/position data; other fragments represent inline boxes, replaced items, and breaks. Selection painting uses DOM text offsets and can repaint without rebuilding layout.

## Rasterizer and pixels

`square_gfx.cpp` provides CPU drawing primitives: fills, gradients, rounded geometry, shadows/blur, images, paths and glyphs, plus PNG output. `Surface` is top-down BGRA with straight alpha; on little-endian systems the bytes correspond to B,G,R,A. The public render API copies rows using the caller-provided stride and destination height. PNG saving is separate from the host window blit path.

There is one engine renderer backend today: CPU. The `SQRL_RENDERER` value accepts `auto`, `cpu`, and `gpu`, but GPU selection falls back to CPU and logs that GPU drawing is unavailable. Do not interpret the accepted setting as an implemented GPU pipeline.

## Two-stage viewport compositing

Paint targets the layout-resolution `Instance::layout_surface` (`vw x vh` CSS pixels). The device-resolution `Instance::latest` is produced by `composite_surfaces(viewport, zoom_vp, latest, layout_surface)`: the layout surface is transformed by the base viewport scale (`Viewport::viewport_scale()`, covering HiDPI, page zoom and the meta initial scale) combined with the pinch transform from `ZoomViewport`, then blitted with `gfx_blit_matrix`. Because the destination accumulates blends, it is zero-filled before non-identity blits; the identity case (scale 1, no pinch, matching size) is a plain row copy. Pinch zoom, pan and page zoom only need a recomposite (`recomposite_current`) unless layout CSS dimensions changed. The loading placeholder is also device-sized and drops stale layout pixels.

## Frame lifetime and repaint

`Instance::latest` is protected by `paint_mtx`; `Instance::layout_surface` is protected by the same mutex. Layout/paint refresh increments `frame_version`; browser host clients compare versions to avoid copying unchanged frames. Scroll can update paint using existing layout; selection changes similarly repaint. DOM/style/image/viewport changes can require style and/or layout before paint. Paint must not retain pointers to temporary nodes or boxes beyond the owning document/layout lifetime.

## How to trace a visual bug

1. Confirm the DOM node exists and has expected computed style.
2. Confirm its box and fragment geometry in layout.
3. Confirm paint traversal reaches it in the intended order and clip.
4. Check the primitive called by the painter and resulting alpha/blend behavior.
5. Check the latest surface copy/stride and host presentation only after engine pixels are correct.

Box-tree dump helpers and debug counters are in layout/paint code. Image-specific diagnostics can be enabled with `SQRL_DBG_IMG`; general diagnostics use `SQRL_DEBUG`.
