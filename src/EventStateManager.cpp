#include "square_platform_internal.h"

#include <cctype>

namespace sqrl {

int event_cursor_at(Instance* inst, Node* hit) {
  if (!inst) return 0;
  Node* effective = nullptr;
  for (Node* n = hit; n; n = n->parent) {
    if (n->type == N_ELEMENT) {
      effective = n;
      break;
    }
  }

  if (effective && effective->cs) {
    const std::string& cursor = effective->cs->cursor;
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
  }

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
  return hit && hit->type == N_TEXT ? 2 : 0;
}

}
