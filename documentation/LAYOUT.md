# Layout

## Files and contracts

`src/square_layout_internal.h` is the contract shared by layout modules. `square_layout_common.cpp` contains sizing helpers, style predicates, font/line metrics, intrinsic sizing, and box utilities. `square_layout_block.cpp` owns element dispatch, block flow, out-of-flow placement, and document entry. Specialized algorithms live in `square_layout_inline.cpp`, `square_layout_flex.cpp`, `square_layout_grid.cpp`, and `square_layout_table.cpp`. `square_layout_paint.cpp` consumes boxes but is covered in [RENDERING.md](RENDERING.md).

The central contract: parent code creates/configures a `Box`, setting its border-box origin and width/content width; `layout_element()` resolves edges and content, dispatches by display/type, computes height, and returns it. A box belongs to one layout pass. `layout_document()` creates the root box and updates document/page dimensions; old boxes are released by `free_box_tree` before replacement.

## Layout viewport and page scale

The layout viewport size (`Instance::vw`/`vh`) is derived by `sqrl::Viewport`: device rectangle divided by `device_pixel_ratio * initial_scale`, where `device_pixel_ratio` is the HiDPI scale factor times page zoom (pinch excluded). `<meta name="viewport">` content is parsed by `ViewportDescription` (comma/semicolon separated `key=value` pairs; scales in 0..10, `user-scalable` yes/no or 1/0; initial scale clamped to min/max) and applied before the first style/layout pass, resetting pinch. Resizing the device, changing HiDPI scale or page zoom and loading a new document recompute `vw`/`vh` and request relayout; pinch zoom and pan in `ZoomViewport` never change layout dimensions. Script visual viewport values come from `ZoomViewport::visual_rect_css(viewport_scale)`.

## Geometry and units

Coordinates are CSS pixels in document/page space. A box stores border-box `x,y,w,h`; `cw,ch` describe content dimensions. Padding and borders are stored separately. Layout helpers resolve `px`, percentages, font-relative units, viewport units, and supported calculated/min/max/clamp forms using `LayoutCtx` (viewport, fonts, image access, and related context).

Horizontal percentage sizes generally use the containing content width. Vertical percentage lengths only resolve against a definite parent content height; an auto-height containing block makes them behave as zero/auto in `res_pct_h`. This is a key source of differences from cases where a browser can establish a definite height through a more complex formatting context.

## Dispatch and formatting

`layout_element` handles invisible nodes, replaced elements, and display modes. Block layout groups adjacent inline content into anonymous inline containers, lays block children in flow, handles margins/floats/clear, then positions out-of-flow children. Inline layout flattens text and inline descendants into items and emits line fragments with glyph runs, inline/replaced boxes, and breaks. Flex and grid collect items (including anonymous text groups), size/place them, then call child layout. Table layout creates anonymous table structures as needed and sizes rows/cells/spans.

Do not assume these modules are isolated: all use common length and intrinsic-size routines and eventually produce the same `Box`/`InlineFrag` model for paint. A feature that changes intrinsic sizing can affect flex/grid/table and block shrink-to-fit behavior.

## Flow and positioning

Normal-flow children contribute to parent height. Absolute/fixed children are collected separately and positioned after in-flow layout against the selected containing block. Relative offsets adjust a laid-out box; sticky behavior needs scroll context and is applied through the layout/paint path. Floats alter available inline bands and `clear` advances past matching float bottoms. Margin collapse and BFC boundaries are explicit block-layout concerns; atomic inline, float, absolute, and fixed boxes establish containment boundaries in current logic.

## Container queries and incremental updates

Container sizes are recorded on nodes (`cq_w/cq_h`). The page refresh path can first establish dimensions, recompute query-dependent styles, and lay out again. A DOM/style update marks dirty state; some paths can restyle a node/subtree, while selector dependencies such as hover can demand a full style pass. Scroll usually reuses geometry and repaints; viewport changes can require a full relayout.

## Replaced elements and intrinsic size

Images, SVG and certain controls use intrinsic size helpers and image metadata. `replaced_intrinsic` is the common entry point; missing dimensions may use intrinsic information or fallback sizing. Image decode completion updates cache metadata and triggers a new layout/paint so the element can acquire its final dimensions.

## Practical change paths

- Text wrapping/line height/alignment: inspect `flatten_nodes`, `layout_inline_seq`, font metrics, and `InlineFrag` generation.
- Block width/height/margins/float behavior: `layout_block_content` and `layout_element`.
- Flex sizing/alignment/order: `layout_flex_content` and `FlexItem` collection.
- Grid tracks/placement/spans/subgrid: `layout_grid_content` and track parsing in CSS values/style.
- Table sizing/anonymous boxes: `layout_table_content`.
- Position/containing block: `layout_out_of_flow_children` and layout context propagation.
- A value parses correctly but geometry is wrong: inspect which basis and definiteness flag is passed to `res_l`/`res_pct_h`.

## Cautions

The layout engine is bespoke, not a standards conformance implementation. Grid/flex algorithms and CSS edge cases can have partial coverage. Treat tests or observed rendering as evidence for a specific feature, and read the actual module before expanding a support claim.
