# CSS and Style Computation

## Files and responsibilities

- `src/square_css_internal.h`: stylesheet, rule, selector, declaration, media-query, and value-parser types/contracts.
- `src/square_css.cpp`: CSS cursor/token helpers, stylesheet and at-rule parsing, declarations, media queries, scrollbar rules.
- `src/square_css_selectors.cpp`: selector matching against the DOM, including structural and state pseudo-classes.
- `src/square_css_values.cpp`: parse CSS values such as lengths, colors, gradients, transforms, filters, and related structured values.
- `src/square_style.cpp`: declaration cascade, inheritance/default initialization, custom property resolution, pseudo styles, animations/transitions, and style-tree entry points.
- `src/square_internal.h`: `ComputedStyle` fields that downstream layout/paint read.

## Data flow

Stylesheets are parsed into `StyleSheet` records. Rules retain selector(s), declarations, source order, and optional media/container metadata. At style time the engine visits elements and:

1. Collects candidate rules (with a tag-oriented rule index where available).
2. Matches selectors right-to-left against node/ancestor/sibling relationships.
3. Sorts matches by specificity and source order, then combines UA rules, author rules, and inline declarations.
4. Initializes inherited/default computed values from the parent, applies custom properties, resolves `font-size` and `color` early, then resolves the remaining declarations.
5. Applies animation and transition values and constructs pseudo-element styles.
6. Marks the node styled; layout later consumes the resulting `ComputedStyle`.

Style entry points include `style_tree` for a full pass, subtree/single-node helpers for incremental paths, and `style_reanimate` for animation-only updates. Hover changes may force broader restyle because descendant selectors can depend on ancestor state.

## Selectors and matching

Selectors are represented as compound parts plus combinators and matched from the rightmost compound toward ancestors/previous siblings. The parser supports the common tag, universal, class, ID, attribute, descendant/child/adjacent/general-sibling forms and pseudo-classes implemented by the matcher. README-listed examples include `:nth-child` and `:not`; inspect the matcher switch before assuming a browser pseudo-class is supported. Pseudo-elements are represented separately for `::before`, `::after`, selection, marker, placeholder, scrollbar, and view-transition families where implemented.

Specificity is stored in a compact integer with saturated ID/class/type buckets. It is an implementation approximation: CSS features that alter specificity, such as `:where()` and complex functional selector rules, should be checked in parser and matcher before relying on standards behavior.

## Cascade and values

UA rules are intentionally fed before author rules and inline declarations. Matching author rules are sorted by specificity/source order. Important declarations are sorted to apply after normal declarations. The current pipeline should not be assumed to implement every full CSS cascade origin/layer rule; `@layer` is parsed as a matching nested stylesheet, and `@supports` is treated as matching rather than feature-tested.

Custom properties (`--name`) are inherited in a per-node map and substituted through `var()` during value resolution. `font-size` uses the parent size as the `em` basis; `color` is resolved before properties that use `currentColor`. Viewport and root sizes are carried in a resolve context. Length parsing/resolution is shared with layout, so a parsed unit may still have context-sensitive behavior at use time.

## At-rules and stylesheet loading

Implemented parsing includes common rule blocks and selected at-rules such as `@media`, `@supports`, `@layer`, `@container`, `@starting-style`, `@font-face`, `@keyframes`, and imports. Media queries are evaluated against viewport dimensions during parse. Container rules are retained with a query and evaluated later when ancestor container measurements exist. External stylesheets are fetched concurrently but merged in document order by the load pipeline. Imports are handled by the platform loader rather than a general recursive network-aware CSS parser.

## Animations, transitions, pseudo styles

Keyframe rules are retained in the stylesheet and evaluated against computed styles. Transition state is tracked per node/property in style code; current interpolation includes selected property classes and transforms, while unsupported/non-interpolable values step. Reanimation runs periodically from the page loop and leads to layout/paint refresh. Scroll/view animation context is supplied from layout/page state. Pseudo-element computed styles are created when applicable content is set; pseudo boxes/fragments are integrated by layout.

## Adding a property

1. Add a field/default to `ComputedStyle` in `square_internal.h` (or an existing grouped structure).
2. Parse its text in `square_css_values.cpp` or a helper there.
3. Route the property through `apply_declaration` in `square_style.cpp`, including shorthand behavior if needed.
4. Decide whether it inherits and initialize it accordingly.
5. Consume it in layout (`square_layout_*`) or paint (`square_layout_paint.cpp`).
6. Check interactions with inline styles, pseudo-elements, custom properties, animation, and incremental restyle.

## Debugging a style mismatch

Trace in this order: was the stylesheet fetched and parsed → was the rule retained (media/container context) → did selector match → what specificity/source order won → did value parsing succeed → was the computed field consumed by layout/paint? Use `SQRL_DEBUG=1` for engine diagnostics and inspect the nearest parser/matcher/application path. Do not start by editing paint if the computed field is already wrong.
