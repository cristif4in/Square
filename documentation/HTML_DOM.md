# HTML and DOM

## Parser and tree

`src/square_content.cpp` implements HTML tokenization, tree construction, serialization, entity/string helpers, and document metadata extraction. `square_content_internal.h` holds parser-side contracts; `square_internal.h` defines persistent `Node` and `Document` structures. Nodes carry a type, normalized tag/namespace, text or attributes, parent/children, style/box links, and mutation bookkeeping. The document root is an internal document node with the HTML/head/body structure beneath it.

Parsing creates a native tree; QuickJS bindings expose wrapper objects and DOM methods. JavaScript mutation entry points are primarily in `square_platform_dom.cpp`. DOM methods that alter attributes, children, text, inline style, or resource-bearing attributes must mark appropriate dirty state and keep node lifetime safe for layout references.

## Parsing and loading order

The platform loader parses the main response, establishes base URL/title, and then discovers stylesheet links and style blocks. Initial CSS/layout/paint happens before script evaluation. Resource scanners and JS-created resources schedule work through platform hooks; they do not normally decode or mutate directly on network workers. Iframes are fetched and parsed into cached nested documents for static rendering.

## Tree and style relationships

Selector matching relies on parent/child/sibling order. `Node::attr`/attribute storage and `child_index()` are common helpers. Computed styles are attached to element nodes; text nodes participate in inline flattening and selection but do not get ordinary element style. Pseudo styles live on their originating element. Boxes are rebuilt independently and link back to nodes.

## Mutation guidance

When adding a DOM operation:

- Define behavior and wrapper in `square_platform_js.cpp` prelude/bindings.
- Implement tree or attribute changes in `square_platform_dom.cpp`.
- Update owner/parent/child links and preserve node ownership; detached nodes may need the graveyard.
- Mark style/layout dirty; for changes that affect resource URLs, invoke the dynamic resource path.
- Ensure the page event loop sees the dirty flag and refreshes the frame.

## Limits

The parser and bindings cover a useful subset of browser DOM behavior. Avoid assuming full HTML error recovery, custom elements, shadow DOM, mutation observers, or complete standards semantics unless the corresponding implementation is present. `JAVASCRIPT.md` describes exposed API strategy and async update flow.
