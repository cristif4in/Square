#include "square_platform_internal.h"

#include <cctype>

namespace sqrl {

/* Nearest element node at or above `hit`; used for :hover and hit tests. */
Node* event_hover_target(Node* hit) {
  for (Node* n = hit; n; n = n->parent)
    if (n->type == N_ELEMENT) return n;
  return nullptr;
}

/* Move :hover immediately and mark the document dirty so the next frame
 * restyles without waiting for any timer. Returns true when the target
 * changed. */
bool event_set_hover(Instance* inst, Node* hit) {
  if (!inst) return false;
  Node* effective = event_hover_target(hit);
  if (effective == g_hover_node) return false;
  g_hover_node = effective;
  /* Force a full cascade on the next frame: descendant selectors such as
   * `.parent:hover .child` affect nodes below the hover target, which the
   * incremental dirty-node path would not restyle. */
  inst->force_full_style = true;
  inst->dirty = true;
  return true;
}

/* Map an explicit CSS cursor value to the public cursor code.
 * "auto" (the inherited initial value) returns -1: no override, so the
 * element/tag defaults below decide the cursor. */
static int event_css_cursor(const std::string& cursor) {
  if (cursor.empty() || cursor == "auto") return -1;
  if (cursor == "default") return 0;
  if (cursor == "pointer") return 1;
  if (cursor == "text") return 2;
  if (cursor == "wait" || cursor == "progress") return 3;
  if (cursor == "crosshair") return 4;
  if (cursor == "move" || cursor == "grab" || cursor == "grabbing") return 5;
  if (cursor == "not-allowed") return 6;
  if (cursor == "ew-resize") return 7;
  if (cursor == "ns-resize") return 8;
  if (cursor == "help") return 9;
  return -1;
}

int event_cursor_at(Instance* inst, Node* hit) {
  if (!inst || !hit) return 0;

  /* An explicit CSS cursor on the nearest styled ancestor wins. The value is
   * inherited in ComputedStyle, so checking the nearest element is enough. */
  for (Node* n = hit; n; n = n->parent) {
    if (n->type != N_ELEMENT || !n->cs) continue;
    int css = event_css_cursor(n->cs->cursor);
    if (css >= 0) return css;
    break;
  }

  /* Links, buttons and form controls keep their expected cursor even when
   * CSS leaves cursor at auto. */
  for (Node* n = hit; n; n = n->parent) {
    if (n->type != N_ELEMENT) continue;
    if (n->tag == "a" && n->attr("href")) return 1;
    if (n->tag == "button" || n->tag == "select" || n->tag == "option" ||
        n->tag == "label" || n->tag == "summary") return 1;
    if (n->tag == "textarea") return 2;
    if (n->tag == "input") {
      const std::string* type = n->attr("type");
      std::string value = type ? *type : "text";
      for (char& ch : value) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
      if (value == "button" || value == "submit" || value == "reset" ||
          value == "checkbox" || value == "radio" || value == "range" ||
          value == "color" || value == "file" || value == "image") return 1;
      if (value != "hidden") return 2;
      return 0;
    }
    const std::string* editable = n->attr("contenteditable");
    if (editable && *editable != "false") return 2;
  }

  /* Plain selectable text gets the I-beam cursor. */
  if (hit->type == N_TEXT) return 2;
  return 0;
}

} /* namespace sqrl */
