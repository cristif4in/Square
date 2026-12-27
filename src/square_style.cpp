/* CSS value parsing (lengths, calc, colors, gradients), declaration, application (apply_declaration) and the cascade (style_tree) */
#include "square_content_internal.h"
#include "square_style_internal.h"

#include <algorithm>
#include <atomic>
#include <thread>
#include <chrono>
#include <cctype>
#include <cstdlib>
#include <utility>

namespace sqrl {

static float anim_time_s(); /* defined below; used by css_starting_active */

/* g_any_transitions: some style in the current document declares a
 * transition. That alone must NOT drive the animation frame loop: nearly
 * every site declares transitions, and a declaration with no change never
 * finishes, so the loop would relayout and repaint the whole page forever
 * (the Wikipedia freeze). g_trans_running means a transition is actually in
 * flight right now; it is cleared at the start of each style pass and set by
 * apply_transitions() while any transition has progress < 1. */
static std::atomic<bool> g_any_transitions{false};
static std::atomic<bool> g_trans_running{false};
/* a keyframe animation is still playing (finite ones stop driving frames) */
static std::atomic<bool> g_anim_running{false};
static double g_starting_until = -1;
bool css_starting_active() { return g_any_transitions && anim_time_s() < g_starting_until; }

/* scroll-driven animation context, populated by style_reanimate() from the
 * instance's current scroll position and page height. Thread-local so the
 * deep evaluate_animation() recursion can read it without an extra parameter. */
struct AnimScrollCtx {
  bool valid = false;
  int scroll_y = 0;
  int viewport_h = 0;
  int page_h = 0;
  /* for view() timelines: the box of the element whose animation we're
   * currently evaluating. Set per-element by style_reanimate before calling
   * evaluate_animation. */
  const void* elem_box = nullptr;
  float elem_box_y = 0;
  float elem_box_h = 0;
};
static thread_local AnimScrollCtx g_anim_scroll_ctx;

/* apply one declaration to computed style */
static bool apply_declaration(ComputedStyle* cs, const std::string& prop_in, const std::string& raw_value,
                              ResolveCtx& rc, CustomProps* own_vars) {
  std::string prop = lc(trim(prop_in));
  std::string v = trim(raw_value);
  if (v.empty()) return false;
  if (starts_with(prop, "--")) {
    if (own_vars) (*own_vars)[prop] = v;
    return true;
  }
  if (v == "inherit") return false; /* handled by inheritance defaults */
  if (v == "initial" || v == "unset" || v == "revert") return false;

  /* font-size first (em basis for the rest) */
  if (prop == "font-size") {
    std::string s = lc(v);
    if (s == "small" || s == "smaller") { cs->font_size = rc.em * 0.85f; return true; }
    if (s == "large" || s == "larger") { cs->font_size = rc.em * 1.2f; return true; }
    if (s == "x-large") { cs->font_size = rc.em * 1.5f; return true; }
    if (s == "xx-large") { cs->font_size = rc.em * 2; return true; }
    if (s == "medium") { cs->font_size = 16; return true; }
    Length L;
    std::string sub = substitute_vars(v, rc);
    parse_length(sub, &L, rc);
    if (L.unit == L_AUTO || L.unit == L_NORMAL) return false;
    float val = resolve_length(L, rc.em /* % of parent font size */, rc.em, rc.rem, rc.vw, rc.vh);
    if (val > 0) cs->font_size = val;
    return true;
  }
  /* keep rc.em in sync once font-size applied externally */

  if (prop == "display") { cs->display = parse_display(v); return true; }
  if (prop == "visibility") {
    std::string s = lc(trim(v));
    cs->visibility_hidden = s == "hidden" || s == "collapse";
    return true;
  }
  if (prop == "cursor") {
    std::string s = lc(trim(v));
    static const char* values[] = {"auto", "default", "pointer", "text", "wait", "progress",
                                   "crosshair", "move", "not-allowed", "ew-resize", "ns-resize",
                                   "help", "grab", "grabbing"};
    for (const char* value : values) {
      if (s == value) { cs->cursor = s; return true; }
    }
    return false;
  }
  if (prop == "position") {
    std::string s = lc(v);
    if (s == "static") cs->position = P_STATIC;
    else if (s == "relative") cs->position = P_RELATIVE;
    else if (s == "absolute") cs->position = P_ABSOLUTE;
    else if (s == "fixed") cs->position = P_FIXED;
    else if (s == "sticky") cs->position = P_STICKY;
    return true;
  }
  if (prop == "box-sizing") { cs->box_border = lc(v).find("border") != std::string::npos; return true; }
  if (prop == "z-index") {
    if (v == "auto") cs->z_auto = true;
    else { cs->z_auto = false; cs->z_index = atoi(v.c_str()); }
    return true;
  }
  if (prop == "top" || prop == "right" || prop == "bottom" || prop == "left") {
    /* anchor positioning: detect "anchor(<edge>[<pct>][, <fallback-length>])"
     * and store the spec instead of resolving as a normal length. Layout will
     * find the anchor element (by position-anchor or implicit anchor) and
     * compute the px offset at layout time. */
    std::string lv = lc(trim(v));
    int side_idx = -1;
    if (prop == "top") side_idx = 0;
    else if (prop == "right") side_idx = 1;
    else if (prop == "bottom") side_idx = 2;
    else if (prop == "left") side_idx = 3;
    if (lv.rfind("anchor(", 0) == 0) {
      /* extract arg between first '(' and the matching ')' */
      size_t rp = lv.rfind(')');
      if (rp != std::string::npos && rp > 7) {
        std::string arg = trim(lv.substr(7, rp - 7));
        /* the first token is the edge keyword or a percentage; any further
         * comma-separated tokens are fallback lengths which we ignore for
         * now. */
        std::string first_tok;
        size_t comma = arg.find(',');
        first_tok = trim(comma == std::string::npos ? arg : arg.substr(0, comma));
        uint8_t edge = 0; float pct = 0;
        if (first_tok == "top") edge = 0;
        else if (first_tok == "right") edge = 1;
        else if (first_tok == "bottom") edge = 2;
        else if (first_tok == "left") edge = 3;
        else if (first_tok == "center") edge = 4; /* axis resolved by side */
        else if (first_tok == "start") edge = 6;
        else if (first_tok == "end") edge = 7;
        else if (!first_tok.empty() && first_tok.back() == '%') {
          edge = 8; pct = (float)atof(first_tok.c_str());
        } else if (!first_tok.empty() && first_tok.find_first_not_of("0123456789.") == std::string::npos) {
          edge = 8; pct = (float)atof(first_tok.c_str());
        }
        cs->anchor_active[side_idx] = true;
        cs->anchor_edge[side_idx] = edge;
        cs->anchor_pct[side_idx] = pct;
        /* still parse a zero-length so the field is well-defined */
        cs->anchor_resolved_ok[side_idx] = false;
        return true;
      }
    } else {
      cs->anchor_active[side_idx] = false;
    }
    Length L;
    parse_length(substitute_vars(v, rc), &L, rc);
    if (prop == "top") cs->top = L;
    else if (prop == "right") cs->right = L;
    else if (prop == "bottom") cs->bottom = L;
    else cs->left = L;
    return true;
  }
  if (prop == "inset") {
    Length L[4];
    parse_side_values(substitute_vars(v, rc), rc, L);
    cs->top = L[0]; cs->right = L[1]; cs->bottom = L[2]; cs->left = L[3];
    return true;
  }
  if (starts_with(prop, "inset-")) {
    std::string side = prop.substr(6);
    Length L;
    parse_length(substitute_vars(v, rc), &L, rc);
    if (side == "top") cs->top = L;
    else if (side == "bottom") cs->bottom = L;
    else if (side == "left" || side == "inline-start") cs->left = L;
    else if (side == "right" || side == "inline-end") cs->right = L;
    else if (side == "inline") { cs->left = L; cs->right = L; }
    else if (side == "block") { cs->top = L; cs->bottom = L; }
    return true;
  }
  if (prop == "width" || prop == "height" || prop == "min-width" || prop == "max-width" ||
      prop == "min-height" || prop == "max-height") {
    std::string sub = substitute_vars(v, rc);
    Length L;
    parse_length(sub, &L, rc);
    if (v == "auto") L.unit = L_AUTO;
    if (v == "fit-content" || v == "max-content") { L.unit = L_AUTO; cs->width_content_mode = 1; }
    else if (v == "min-content") { L.unit = L_AUTO; cs->width_content_mode = 2; }
    else if (prop == "width") cs->width_content_mode = 0;
    if (v == "none") L.unit = L_NORMAL;
    if (prop == "width") cs->width = L;
    else if (prop == "height") cs->height = L;
    else if (prop == "min-width") cs->min_w = L;
    else if (prop == "max-width") cs->max_w = L;
    else if (prop == "min-height") cs->min_h = L;
    else cs->max_h = L;
    return true;
  }
  if (prop == "aspect-ratio") {
    size_t sl = v.find('/');
    if (sl != std::string::npos) {
      float a = (float)atof(trim(v.substr(0, sl)).c_str());
      float b = (float)atof(trim(v.substr(sl + 1)).c_str());
      if (a > 0 && b > 0) cs->aspect_ratio = a / b;
    } else {
      float a = (float)atof(v.c_str());
      if (a > 0) cs->aspect_ratio = a;
    }
    return true;
  }
  if (prop == "margin" || prop == "padding") {
    Length L[4];
    parse_side_values(substitute_vars(v, rc), rc, L);
    if (prop == "margin") { for (int i = 0; i < 4; i++) cs->margin[i] = L[i]; }
    else { for (int i = 0; i < 4; i++) cs->padding[i] = L[i]; }
    return true;
  }
  if (starts_with(prop, "margin-")) {
    std::string side = prop.substr(7);
    Length L;
    parse_length(substitute_vars(v, rc), &L, rc);
    if (side == "top") cs->margin[0] = L;
    else if (side == "right" || side == "inline-end") cs->margin[1] = L;
    else if (side == "bottom") cs->margin[2] = L;
    else if (side == "left" || side == "inline-start") cs->margin[3] = L;
    else if (side == "inline") { cs->margin[3] = L; cs->margin[1] = L; }
    else if (side == "block") { cs->margin[0] = L; cs->margin[2] = L; }
    return true;
  }
  if (starts_with(prop, "padding-")) {
    std::string side = prop.substr(8);
    Length L;
    parse_length(substitute_vars(v, rc), &L, rc);
    if (side == "top") cs->padding[0] = L;
    else if (side == "right" || side == "inline-end") cs->padding[1] = L;
    else if (side == "bottom") cs->padding[2] = L;
    else if (side == "left" || side == "inline-start") cs->padding[3] = L;
    else if (side == "inline") { cs->padding[3] = L; cs->padding[1] = L; }
    else if (side == "block") { cs->padding[0] = L; cs->padding[2] = L; }
    return true;
  }
  if (prop == "border" || starts_with(prop, "border-top") || starts_with(prop, "border-right") ||
      starts_with(prop, "border-bottom") || starts_with(prop, "border-left") ||
      starts_with(prop, "border-inline") || starts_with(prop, "border-block") ||
      prop == "border-width" ||
      prop == "border-color" || prop == "border-style") {
    /* find side index */
    int side = -1;
    if (prop.find("-top") != std::string::npos) side = 0;
    else if (prop.find("-right") != std::string::npos) side = 1;
    else if (prop.find("-bottom") != std::string::npos) side = 2;
    else if (prop.find("-left") != std::string::npos) side = 3;
    else if (prop.find("-inline-start") != std::string::npos) side = 3;
    else if (prop.find("-inline-end") != std::string::npos) side = 1;
    else if (prop == "border-inline") side = -2; /* both inline sides */
    else if (prop == "border-block") side = -3;  /* both block sides */
    std::vector<std::string> toks;
    split_values(v, &toks);
    auto apply_side = [&](int s) {
      for (auto& t : toks) {
        std::string lt = lc(t);
        if (lt == "solid") cs->border_style[s] = 1;
        else if (lt == "dashed") cs->border_style[s] = 2;
        else if (lt == "dotted") cs->border_style[s] = 3;
        else if (lt == "none" || lt == "hidden") cs->border_style[s] = 0;
        else if (lt == "thin") cs->border_width[s] = parse_length_component("1px");
        else if (lt == "medium") cs->border_width[s] = parse_length_component("3px");
        else if (lt == "thick") cs->border_width[s] = parse_length_component("5px");
        else {
          Color c;
          if (parse_css_color(t, rc, &c)) cs->border_color[s] = c;
          else {
            Length L;
            parse_length(t, &L, rc);
            if (L.unit == L_PX || L.unit == L_CALC || L.unit == L_EM || L.unit == L_REM) cs->border_width[s] = L;
          }
        }
      }
    };
    if (prop == "border") {
      for (int s = 0; s < 4; s++) apply_side(s);
      if (cs->border_style[0] == 0 && toks.size() >= 2) { /* style missing to still none */ }
    } else if (side == -2) { /* border-inline: start + end */
      apply_side(3);
      apply_side(1);
    } else if (side == -3) { /* border-block: top + bottom */
      apply_side(0);
      apply_side(2);
    } else if (side >= 0) {
      if (prop.find("-width") != std::string::npos) {
        Length L;
        parse_length(substitute_vars(v, rc), &L, rc);
        cs->border_width[side] = L;
      } else if (prop.find("-color") != std::string::npos) {
        Color c;
        if (parse_css_color(v, rc, &c)) cs->border_color[side] = c;
      } else if (prop.find("-style") != std::string::npos) {
        std::string lt = lc(v);
        cs->border_style[side] = lt == "solid" ? 1 : lt == "dashed" ? 2 : lt == "dotted" ? 3 : 0;
      } else if (prop.find("-radius") != std::string::npos) {
        Length L;
        parse_length(substitute_vars(v, rc), &L, rc);
        cs->radius[side] = L;
      } else apply_side(side);
    } else if (prop == "border-width") {
      Length L[4];
      parse_side_values(substitute_vars(v, rc), rc, L);
      for (int s = 0; s < 4; s++) cs->border_width[s] = L[s];
    } else if (prop == "border-color") {
      Color c[4];
      std::vector<std::string> ct;
      split_values(v, &ct);
      for (int s = 0; s < 4; s++) {
        if (parse_css_color(ct[std::min(s, (int)ct.size() - 1)], rc, &c[s])) cs->border_color[s] = c[s];
      }
    } else if (prop == "border-style") {
      std::vector<std::string> st;
      split_values(v, &st);
      for (int s = 0; s < 4; s++) {
        std::string lt = lc(st[std::min(s, (int)st.size() - 1)]);
        cs->border_style[s] = lt == "solid" ? 1 : lt == "dashed" ? 2 : lt == "dotted" ? 3 : 0;
      }
    }
    return true;
  }
  if (prop == "border-radius") {
    /* may contain "/" for elliptical: ignore elliptical second part */
    std::string main = v;
    size_t sl = v.find('/');
    if (sl != std::string::npos) main = v.substr(0, sl);
    Length L[4];
    parse_side_values(substitute_vars(main, rc), rc, L);
    cs->radius[0] = L[0];
    cs->radius[1] = L[1];
    cs->radius[2] = L[2];
    cs->radius[3] = L[3];
    return true;
  }
  if (prop == "background") {
    parse_background(substitute_vars(v, rc), cs, rc);
    return true;
  }
  if (prop == "background-color") {
    Color c;
    if (parse_css_color(substitute_vars(v, rc), rc, &c)) cs->bg_color = c;
    return true;
  }
  if (prop == "background-image") {
    if (lc(trim(v)) == "none") return true;
    std::vector<std::string> imgs;
    {
      std::string cur;
      int paren = 0;
      for (char c : v) {
        if (c == '(') paren++;
        if (c == ')') paren--;
        if (c == ',' && paren == 0) {
          if (!trim(cur).empty()) imgs.push_back(trim(cur));
          cur.clear();
          continue;
        }
        cur += c;
      }
      if (!trim(cur).empty()) imgs.push_back(trim(cur));
    }
    for (auto& img : imgs) {
      BgLayer layer;
      std::string li = lc(img);
      if (li.rfind("url(", 0) == 0) {
        layer.kind = BG_URL;
        CssCursor tc(img);
        layer.url = tc.read_url();
        /* longhand position/size/repeat may already have created a pending
         * layer: fill it instead of pushing a fresh one */
        if (!cs->bgs.empty() && cs->bgs.back().kind == BG_NONE && cs->bgs.back().url.empty())
          cs->bgs.back() = layer;
        else
          cs->bgs.push_back(layer);
      } else if (li.find("gradient(") != std::string::npos) {
        if (parse_gradient(img, &layer, rc)) {
          if (!cs->bgs.empty() && cs->bgs.back().kind == BG_NONE && cs->bgs.back().url.empty())
            cs->bgs.back() = layer;
          else
            cs->bgs.push_back(layer);
        }
      }
    }
    return true;
  }
  if (prop == "background-size") {
    if (cs->bgs.empty()) cs->bgs.push_back(BgLayer());
    BgLayer& L = cs->bgs.back();
    std::string s = lc(trim(v));
    if (s == "cover") L.size_kind = 1;
    else if (s == "contain") L.size_kind = 2;
    else {
      L.size_kind = 3;
      std::vector<std::string> toks;
      split_values(v, &toks);
      parse_length(substitute_vars(toks[0], rc), &L.size_w, rc);
      if (toks.size() > 1) parse_length(substitute_vars(toks[1], rc), &L.size_h, rc);
      else L.size_h.unit = L_AUTO;
    }
    return true;
  }
  if (prop == "background-position") {
    if (cs->bgs.empty()) cs->bgs.push_back(BgLayer());
    BgLayer& L = cs->bgs.back();
    std::vector<std::string> toks;
    split_values(v, &toks);
    if (toks.empty()) return true;
    auto one = [&](const std::string& t, bool isx) {
      std::string lt = lc(t);
      if (lt == "left" || lt == "top") { (isx ? L.pos_x : L.pos_y) = parse_length_component("0%"); }
      else if (lt == "right" || lt == "bottom") { (isx ? L.pos_x : L.pos_y) = parse_length_component("100%"); }
      else if (lt == "center") { (isx ? L.pos_x : L.pos_y) = parse_length_component("50%"); }
      else parse_length(substitute_vars(t, rc), &(isx ? L.pos_x : L.pos_y), rc);
    };
    if (toks.size() >= 2) { one(toks[0], true); one(toks[1], false); }
    else one(toks[0], true);
    return true;
  }
  if (prop == "background-repeat") {
    if (!cs->bgs.empty()) {
      std::string s2 = lc(trim(v));
      BgLayer& L = cs->bgs.back();
      L.repeat = s2 != "no-repeat";
      L.repeat_x = L.repeat && s2 != "repeat-y";
      L.repeat_y = L.repeat && s2 != "repeat-x";
    }
    return true;
  }
  if (prop == "color") {
    Color c;
    if (parse_css_color(substitute_vars(v, rc), rc, &c)) cs->color = c;
    return true;
  }
  if (prop == "font-family") {
    cs->font_family.clear();
    std::vector<std::string> fams;
    {
      std::string cur;
      bool in_q = false;
      char q = 0;
      for (char c : v) {
        if (in_q) {
          if (c == q) in_q = false;
          else cur += c;
          continue;
        }
        if (c == '"' || c == '\'') { in_q = true; q = c; continue; }
        if (c == ',') {
          fams.push_back(trim(cur));
          cur.clear();
          continue;
        }
        cur += c;
      }
      fams.push_back(trim(cur));
    }
    for (auto& f : fams) {
      std::string t = trim(f);
      if (t.empty()) continue;
      /* Untrusted CSS must not plant an unbounded string in computed style. */
      if (t.size() > kMaxFontFamilyName) t.resize(kMaxFontFamilyName);
      cs->font_family.push_back(std::move(t));
    }
    return true;
  }
  if (prop == "font-weight") {
    std::string s = lc(trim(v));
    if (s == "bold" || s == "bolder") cs->font_weight = 700;
    else if (s == "normal") cs->font_weight = 400;
    else if (s == "light") cs->font_weight = 300;
    else cs->font_weight = atoi(s.c_str());
    return true;
  }
  if (prop == "font-style") { cs->italic = lc(v).find("italic") != std::string::npos || lc(v).find("oblique") != std::string::npos; return true; }
  if (prop == "line-height") {
    std::string s = lc(trim(v));
    if (s == "normal") { cs->lh_normal = true; cs->line_height_mul = 1.2f; return true; }
    char* end = nullptr;
    double num = strtod(s.c_str(), &end);
    if (end && *end == 0) {
      cs->lh_normal = false;
      cs->line_height_mul = (float)num;
      cs->line_height.unit = L_NORMAL;
      return true;
    }
    Length L;
    parse_length(substitute_vars(v, rc), &L, rc);
    cs->lh_normal = false;
    cs->line_height = L;
    if (L.unit == L_PCT) cs->line_height_mul = L.val / 100.f;
    return true;
  }
  if (prop == "letter-spacing") {
    if (lc(v) == "normal") { cs->letter_spacing = 0; return true; }
    Length L;
    parse_length(substitute_vars(v, rc), &L, rc);
    cs->letter_spacing = resolve_length(L, cs->font_size, cs->font_size, rc.rem, 0, 0);
    return true;
  }
  if (prop == "word-spacing") {
    if (lc(v) == "normal") { cs->word_spacing = 0; return true; }
    Length L;
    parse_length(substitute_vars(v, rc), &L, rc);
    cs->word_spacing = resolve_length(L, cs->font_size, cs->font_size, rc.rem, 0, 0);
    return true;
  }
  if (prop == "text-align") {
    std::string s = lc(v);
    if (s == "center") cs->text_align = TA_CENTER;
    else if (s == "right" || s == "end") cs->text_align = TA_END;
    else if (s == "justify") cs->text_align = TA_JUSTIFY;
    else cs->text_align = TA_START;
    return true;
  }
  if (prop == "text-transform") {
    std::string s = lc(v);
    if (s == "uppercase") cs->text_transform = TT_UPPER;
    else if (s == "lowercase") cs->text_transform = TT_LOWER;
    else if (s == "capitalize") cs->text_transform = TT_CAP;
    else cs->text_transform = TT_NONE;
    return true;
  }
  if (prop == "white-space") {
    std::string s = lc(v);
    if (s == "nowrap") cs->white_space = WS_NOWRAP;
    else if (s == "pre") cs->white_space = WS_PRE;
    else if (s == "pre-wrap") cs->white_space = WS_PRE_WRAP;
    else if (s == "pre-line") cs->white_space = WS_PRE_LINE;
    else cs->white_space = WS_NORMAL;
    return true;
  }
  if (prop == "text-decoration" || starts_with(prop, "text-decoration-")) {
    std::string s = lc(v);
    if (s.find("underline") != std::string::npos) cs->deco |= 1;
    if (s.find("line-through") != std::string::npos) cs->deco |= 2;
    if (s.find("overline") != std::string::npos) cs->deco |= 4;
    if (s == "none") cs->deco = 0;
    return true;
  }
  if (prop == "vertical-align") {
    std::string s = lc(trim(v));
    if (s == "top") cs->vert_align = VA_TOP;
    else if (s == "middle") cs->vert_align = VA_MIDDLE;
    else if (s == "bottom") cs->vert_align = VA_BOTTOM;
    else if (s == "baseline") cs->vert_align = VA_BASELINE;
    else if (s == "sub") {
      cs->vert_align = VA_LEN;
      cs->vert_len = Length();
      cs->vert_len.unit = L_EM;
      cs->vert_len.val = -0.25f;
    } else if (s == "super") {
      cs->vert_align = VA_LEN;
      cs->vert_len = Length();
      cs->vert_len.unit = L_EM;
      cs->vert_len.val = 0.35f;
    } else {
      cs->vert_align = VA_LEN;
      parse_length(substitute_vars(v, rc), &cs->vert_len, rc);
    }
    return true;
  }
  if (prop == "flex-direction") {
    std::string s = lc(v);
    if (s == "row") cs->flex_dir = FD_ROW;
    else if (s == "row-reverse") cs->flex_dir = FD_ROW_REV;
    else if (s == "column") cs->flex_dir = FD_COL;
    else if (s == "column-reverse") cs->flex_dir = FD_COL_REV;
    return true;
  }
  if (prop == "flex-wrap") { cs->flex_wrap = lc(v).find("wrap") != std::string::npos ? (lc(v).find("reverse") != std::string::npos ? FW_WRAP_REV : FW_WRAP) : FW_NOWRAP; return true; }
  if (prop == "justify-content") {
    std::string s = lc(v);
    if (s == "flex-end" || s == "end") cs->justify = J_END;
    else if (s == "center") cs->justify = J_CENTER;
    else if (s == "space-between") cs->justify = J_BETWEEN;
    else if (s == "space-around") cs->justify = J_AROUND;
    else if (s == "space-evenly") cs->justify = J_EVENLY;
    else cs->justify = J_START;
    return true;
  }
  if (prop == "align-items") {
    std::string s = lc(v);
    if (s == "flex-start" || s == "start") cs->align = A_START;
    else if (s == "flex-end" || s == "end") cs->align = A_END;
    else if (s == "center") cs->align = A_CENTER;
    else if (s == "baseline") cs->align = A_BASELINE;
    else cs->align = A_STRETCH;
    return true;
  }
  if (prop == "place-items" || prop == "justify-items") {
    std::string s = lc(v);
    for (char& c : s) if (c == '/') c = ' ';
    std::vector<std::string> toks;
    split_values(s, &toks);
    auto to_align = [](const std::string& s2) -> Align {
      if (s2 == "flex-start" || s2 == "start") return A_START;
      if (s2 == "flex-end" || s2 == "end") return A_END;
      if (s2 == "center") return A_CENTER;
      if (s2 == "baseline") return A_BASELINE;
      return A_STRETCH;
    };
    if (prop == "justify-items") {
      if (!toks.empty()) cs->justify_items = to_align(toks[0]);
    } else {
      /* place-items: <align-items> <justify-items> */
      if (!toks.empty()) cs->align = to_align(toks[0]);
      if (toks.size() > 1) cs->justify_items = to_align(toks[1]);
    }
    return true;
  }
  if (prop == "align-self") {
    if (lc(v) == "auto") { cs->align_self_auto = true; return true; }
    cs->align_self_auto = false;
    std::string s = lc(v);
    if (s == "flex-start" || s == "start") cs->align_self = A_START;
    else if (s == "flex-end" || s == "end") cs->align_self = A_END;
    else if (s == "center") cs->align_self = A_CENTER;
    else if (s == "baseline") cs->align_self = A_BASELINE;
    else cs->align_self = A_STRETCH;
    return true;
  }
  if (prop == "align-content") {
    std::string s = lc(v);
    if (s == "flex-start" || s == "start") cs->align_content = 1;
    else if (s == "center") cs->align_content = 2;
    else if (s == "flex-end" || s == "end") cs->align_content = 3;
    else if (s == "space-between") cs->align_content = 4;
    else cs->align_content = 0;
    return true;
  }
  if (prop == "gap" || prop == "row-gap" || prop == "column-gap") {
    if (prop == "gap") {
      std::vector<std::string> toks;
      split_values(substitute_vars(v, rc), &toks);
      parse_length(toks[0], &cs->gap_row, rc);
      if (toks.size() > 1) parse_length(toks[1], &cs->gap_col, rc);
      else cs->gap_col = cs->gap_row;
    } else if (prop == "row-gap") parse_length(substitute_vars(v, rc), &cs->gap_row, rc);
    else parse_length(substitute_vars(v, rc), &cs->gap_col, rc);
    return true;
  }
  if (prop == "flex") {
    std::string s = lc(trim(v));
    if (s == "none") { cs->flex_grow = 0; cs->flex_shrink = 0; cs->flex_basis.unit = L_AUTO; return true; }
    if (s == "auto") { cs->flex_grow = 1; cs->flex_shrink = 1; cs->flex_basis.unit = L_AUTO; return true; }
    if (s == "initial") { cs->flex_grow = 0; cs->flex_shrink = 1; cs->flex_basis.unit = L_AUTO; return true; }
    std::vector<std::string> toks;
    split_values(s, &toks);
    if (!toks.empty()) cs->flex_grow = (float)atof(toks[0].c_str());
    if (toks.size() > 1) cs->flex_shrink = (float)atof(toks[1].c_str());
    if (toks.size() > 2) parse_length(substitute_vars(toks[2], rc), &cs->flex_basis, rc);
    else cs->flex_basis.unit = L_PCT, cs->flex_basis.val = 0; /* flex:1 to basis 0% */
    return true;
  }
  if (prop == "flex-grow") { cs->flex_grow = (float)atof(v.c_str()); return true; }
  if (prop == "flex-shrink") { cs->flex_shrink = (float)atof(v.c_str()); return true; }
  if (prop == "flex-basis") {
    parse_length(substitute_vars(v, rc), &cs->flex_basis, rc);
    if (v == "auto") cs->flex_basis.unit = L_AUTO;
    return true;
  }
  if (prop == "order") { cs->order = atoi(v.c_str()); return true; }
  if (prop == "grid-template-columns" || prop == "grid-template-rows") {
    /* cascade: later declarations REPLACE earlier tracks, never append */
    auto* vec = prop == "grid-template-columns" ? &cs->grid_cols : &cs->grid_rows;
    vec->clear();
    if (prop == "grid-template-columns") {
      cs->grid_auto_template.clear();
      cs->grid_auto_mode = 0;
      parse_grid_tracks(substitute_vars(v, rc), vec, &cs->grid_auto_template,
                        &cs->grid_auto_mode);
    } else {
      parse_grid_tracks(substitute_vars(v, rc), vec);
    }
    return true;
  }
  if (prop == "grid-column" || prop == "grid-row" || prop == "grid-area") {
    std::string s = lc(trim(v));
    std::vector<std::string> parts;
    size_t p = 0;
    while (true) {
      size_t q = s.find('/', p);
      parts.push_back(trim(s.substr(p, q == std::string::npos ? std::string::npos : q - p)));
      if (q == std::string::npos) break;
      p = q + 1;
    }
    auto parse_token = [](const std::string& tok, int* line, int* span) {
      if (tok.empty() || tok == "auto") return;
      if (tok.rfind("span", 0) == 0) {
        int n = atoi(tok.c_str() + 4);
        if (n > 0) *span = std::max(1, n);
        return;
      }
      int n = atoi(tok.c_str());
      if (n != 0) *line = n;
    };
    int rsp = cs->grid_row_span, csp = cs->grid_col_span;
    int rs = cs->grid_row_start, re = cs->grid_row_end;
    int cst = cs->grid_col_start, ce = cs->grid_col_end;
    if (prop == "grid-area") {
      if (parts.size() > 0) parse_token(parts[0], &rs, &rsp);
      if (parts.size() > 1) parse_token(parts[1], &cst, &csp);
      if (parts.size() > 2) parse_token(parts[2], &re, &rsp);
      if (parts.size() > 3) parse_token(parts[3], &ce, &csp);
    } else if (prop == "grid-column") {
      if (parts.size() > 0) parse_token(parts[0], &cst, &csp);
      if (parts.size() > 1) parse_token(parts[1], &ce, &csp);
    } else {
      if (parts.size() > 0) parse_token(parts[0], &rs, &rsp);
      if (parts.size() > 1) parse_token(parts[1], &re, &rsp);
    }
    cs->grid_row_start = rs; cs->grid_row_end = re;
    cs->grid_col_start = cst; cs->grid_col_end = ce;
    cs->grid_row_span = rsp; cs->grid_col_span = csp;
    return true;
  }
  if (prop == "overflow" || prop == "overflow-x" || prop == "overflow-y") {
    Overflow o = O_VISIBLE;
    std::string s = lc(trim(v));
    if (s == "hidden" || s == "clip") o = s == "hidden" ? O_HIDDEN : O_CLIP;
    else if (s == "scroll") o = O_SCROLL;
    else if (s == "auto") o = O_AUTO;
    if (prop == "overflow") { cs->overflow_x = cs->overflow_y = o; }
    else if (prop == "overflow-x") cs->overflow_x = o;
    else cs->overflow_y = o;
    return true;
  }
  if (prop == "opacity") {
    std::string s = lc(trim(v));
    float val = (float)atof(s.c_str());
    if (!s.empty() && s.back() == '%') val /= 100.f; /* opacity: 50% == 0.5 */
    cs->opacity = clamp01(val);
    return true;
  }
  if (prop == "contain") {
    /* CSS Containment: parse space-separated keyword list. The spec keywords:
     *   none | strict | content | size | inline-size | block-size |
     *   layout | style | paint
     * 'strict' = layout+style+paint, 'content' = layout+style+paint+size.
     * Multiple keywords accumulate. "none" clears everything. */
    std::string s = lc(trim(v));
    cs->contain_flags = 0;
    if (s == "none" || s.empty()) return true;
    if (s == "strict")      { cs->contain_flags = 2|8|4; return true; }
    if (s == "content")     { cs->contain_flags = 2|8|4|1; return true; }
    /* composite list */
    std::string cur;
    auto flush = [&](const std::string& kw) {
      if (kw == "size")          cs->contain_flags |= 1;
      else if (kw == "layout")   cs->contain_flags |= 2;
      else if (kw == "paint")    cs->contain_flags |= 4;
      else if (kw == "style")    cs->contain_flags |= 8;
      else if (kw == "inline-size")  cs->contain_flags |= 16;
      else if (kw == "block-size")   cs->contain_flags |= 32;
      else if (kw == "inline-block-size") cs->contain_flags |= (16|32);
    };
    for (char c : s) {
      if (isspace((unsigned char)c)) { if (!cur.empty()) { flush(cur); cur.clear(); } }
      else cur += c;
    }
    if (!cur.empty()) flush(cur);
    return true;
  }
  if (prop == "content-visibility") {
    std::string s = lc(trim(v));
    if (s == "visible") cs->content_visibility = 0;
    else if (s == "auto") cs->content_visibility = 1;
    else if (s == "hidden") cs->content_visibility = 2;
    return true;
  }
  if (prop == "contain-intrinsic-size" || prop == "contain-intrinsic-width" ||
      prop == "contain-intrinsic-height") {
    /* accept forms: "<w>px"  "<w>px <h>px"  "auto <w>px <h>px"  "auto none"
     * we only honour the numeric px lengths; "auto" prefix is accepted but
     * size-derivation from last-rendered-size is not stored across passes. */
    std::string s = lc(trim(v));
    /* drop a leading "auto" token if present */
    if (s.rfind("auto", 0) == 0) {
      s.erase(0, 4);
      while (!s.empty() && isspace((unsigned char)s[0])) s.erase(s.begin());
    }
    /* split remaining into whitespace-separated tokens */
    std::vector<std::string> toks;
    std::string cur;
    for (char c : s) {
      if (isspace((unsigned char)c)) { if (!cur.empty()) { toks.push_back(cur); cur.clear(); } }
      else cur += c;
    }
    if (!cur.empty()) toks.push_back(cur);
    float w = 0, h = 0;
    bool wset = false, hset = false;
    for (auto& t : toks) {
      if (t == "none") continue;
      float val = (float)atof(t.c_str());
      if (val > 0) {
        if (!wset) { w = val; wset = true; }
        else if (!hset) { h = val; hset = true; }
      }
    }
    if (prop == "contain-intrinsic-size") {
      /* one value applies to both axes; two values are width then height */
      if (wset) {
        cs->contain_intrinsic_w = w;
        cs->contain_intrinsic_h = hset ? h : w;
        cs->contain_intrinsic_set = true;
      }
    } else if (prop == "contain-intrinsic-width") {
      if (wset) { cs->contain_intrinsic_w = w; cs->contain_intrinsic_set = true; }
    } else { /* height */
      if (wset) { cs->contain_intrinsic_h = w; cs->contain_intrinsic_set = true; }
    }
    return true;
  }
  if (prop == "container-type") {
    std::string s = lc(trim(v));
    cs->container_type = 0;
    if (s == "inline-size")      cs->container_type = 1;
    else if (s == "block-size")  cs->container_type = 2;
    else if (s == "size")        cs->container_type = 3;
    else if (s == "inline-block-size") cs->container_type = 4;
    return true;
  }
  if (prop == "container-name") {
    std::string s = trim(v);
    if (lc(s) == "none") cs->container_name.clear();
    else if (lc(s) == "normal") cs->container_name.clear();
    else {
      /* strip quotes */
      if (s.size() >= 2 && (s.front() == '"' || s.front() == '\'') && s.back() == s.front())
        s = s.substr(1, s.size() - 2);
      cs->container_name = s;
    }
    return true;
  }
  if (prop == "view-transition-name") {
    std::string s = trim(v);
    if (lc(s) == "none") cs->view_transition_name.clear();
    else cs->view_transition_name = s;
    return true;
  }
  if (prop == "anchor-name") {
    std::string s = trim(v);
    if (lc(s) == "none") cs->anchor_name.clear();
    else cs->anchor_name = s;
    return true;
  }
  if (prop == "position-anchor") {
    std::string s = trim(v);
    if (lc(s) == "auto" || lc(s) == "none") cs->position_anchor.clear();
    else cs->position_anchor = s;
    return true;
  }
  if (prop == "animation-timeline") {
    /* accepted forms: "auto" (default), "none", "scroll()", "scroll(nearest/root)",
     * "view()", "view(nearest/root)", we record the kind; the actual timeline
     * progress is computed during reanimate. */
    std::string s = lc(trim(v));
    cs->anim_timeline_kind = 0;
    if (s == "none" || s == "auto") return true;
    if (s.rfind("scroll(", 0) == 0) {
      std::string inner = s.substr(7, s.size() - 8);
      cs->anim_timeline_kind = (inner.find("root") != std::string::npos) ? 2 : 1;
    } else if (s.rfind("view(", 0) == 0) {
      std::string inner = s.substr(5, s.size() - 6);
      cs->anim_timeline_kind = (inner.find("root") != std::string::npos) ? 4 : 3;
    }
    return true;
  }
  if (prop == "box-shadow") {
    parse_box_shadows(substitute_vars(v, rc), cs, rc);
    return true;
  }
  if (prop == "text-shadow") {
    parse_box_shadows(substitute_vars(v, rc), cs, rc); /* reuse: fills text_shadows */
    auto& src = cs->shadows;
    cs->text_shadows.insert(cs->text_shadows.end(), src.begin(), src.end());
    src.clear();
    return true;
  }
  if (prop == "transform") {
    if (lc(trim(v)) == "none") { cs->has_transform = false; return true; }
    parse_transform(substitute_vars(v, rc), cs);
    return true;
  }
  if (prop == "transform-origin") {
    std::vector<std::string> toks;
    split_values(v, &toks);
    auto one = [&](const std::string& t, Length& L, bool isx) {
      std::string lt = lc(t);
      if (lt == "left" || lt == "top") { L.unit = L_PCT; L.val = 0; }
      else if (lt == "right" || lt == "bottom") { L.unit = L_PCT; L.val = 100; }
      else if (lt == "center") { L.unit = L_PCT; L.val = 50; }
      else parse_length(substitute_vars(t, rc), &L, rc);
    };
    if (toks.size() >= 2) { one(toks[0], cs->tx_ox, true); one(toks[1], cs->tx_oy, false); }
    else if (toks.size() == 1) { one(toks[0], cs->tx_ox, true); cs->tx_oy.unit = L_PCT, cs->tx_oy.val = 50; }
    return true;
  }
  if (prop == "object-fit") {
    std::string s = lc(trim(v));
    if (s == "cover") cs->object_fit = FIT_COVER;
    else if (s == "contain") cs->object_fit = FIT_CONTAIN;
    else if (s == "none") cs->object_fit = FIT_NONE;
    else cs->object_fit = FIT_FILL;
    return true;
  }
  if (prop == "filter" || prop == "backdrop-filter") {
    std::string s = substitute_vars(v, rc);
    std::string ls = lc(s);
    bool is_backdrop = prop == "backdrop-filter";
    if (ls == "none" || trim(ls).empty()) {
      if (is_backdrop) cs->backdrop_filter = FilterSpec{};
      else cs->filter = FilterSpec{};
      return true;
    }
    FilterSpec fx;
    size_t i = 0;
    while (i < ls.size()) {
      size_t po = ls.find('(', i);
      if (po == std::string::npos) break;
      std::string fn = trim(ls.substr(i, po - i));
      size_t pc = ls.find(')', po);
      if (pc == std::string::npos) break;
      std::string arg = trim(ls.substr(po + 1, pc - po - 1));
      float val = (float)atof(arg.c_str());
      bool pct = !arg.empty() && arg.back() == '%';
      bool deg = arg.size() > 3 && arg.compare(arg.size() - 3, 3, "deg") == 0;
      if (fn == "blur") {
        if (is_backdrop) cs->backdrop_blur_px = val;
        else cs->blur_px = val;
      } else if (fn == "brightness") fx.brightness = pct ? val / 100.f : val;
      else if (fn == "contrast") fx.contrast = pct ? val / 100.f : val;
      else if (fn == "saturate") fx.saturate = pct ? val / 100.f : val;
      else if (fn == "grayscale") fx.grayscale = pct ? val / 100.f : val;
      else if (fn == "sepia") fx.sepia = pct ? val / 100.f : val;
      else if (fn == "invert") fx.invert = pct ? val / 100.f : val;
      else if (fn == "opacity") fx.opacity = pct ? val / 100.f : val;
      else if (fn == "hue-rotate")
        fx.hue_rotate = deg ? val : (arg.find("turn") != std::string::npos ? val * 360 : val);
      i = pc + 1;
    }
    if (is_backdrop) cs->backdrop_filter = fx;
    else cs->filter = fx;
    return true;
  }
  if (prop == "content") {
    std::string s = trim(v);
    if (s == "none" || s == "normal") { cs->content_set = false; return true; }
    if (s.size() >= 2 && (s.front() == '"' || s.front() == '\'')) {
      cs->content = s.substr(1, s.size() - 2);
      cs->content_set = true;
      return true;
    }
    std::string ls2 = lc(s);
    if (ls2.rfind("attr(", 0) == 0 && ls2.back() == ')') {
      cs->content_kind = 1;
      cs->content_name = trim(s.substr(5, s.size() - 6));
      cs->content_set = true;
      return true;
    }
    if (ls2.rfind("counters(", 0) == 0 && ls2.back() == ')') {
      std::vector<std::string> parts;
      {
        std::string inner = s.substr(9, s.size() - 10);
        int pd = 0;
        std::string cur;
        for (char c : inner) {
          if (c == '(') pd++;
          if (c == ')') pd--;
          if (c == ',' && pd == 0) { parts.push_back(trim(cur)); cur.clear(); continue; }
          cur += c;
        }
        if (!trim(cur).empty()) parts.push_back(trim(cur));
      }
      if (!parts.empty()) {
        cs->content_kind = 3;
        cs->content_name = strip_quotes(trim(parts[0]));
        cs->content_sep = parts.size() > 1 ? strip_quotes(trim(parts[1])) : "";
        cs->content_set = true;
      }
      return true;
    }
    if (ls2.rfind("counter(", 0) == 0 && ls2.back() == ')') {
      std::string inner = s.substr(8, s.size() - 9);
      size_t cm = inner.find(',');
      cs->content_kind = 2;
      cs->content_name = strip_quotes(trim(cm == std::string::npos ? inner : inner.substr(0, cm)));
      cs->content_set = true;
      return true;
    }
    if (s == "\"\"" || s == "''") { cs->content = ""; cs->content_set = true; return true; }
    return true;
  }
  if (prop == "font") {
    /* shorthand: [style/weight/variant] size[/line-height] family */
    std::vector<std::string> toks;
    split_values(v, &toks);
    size_t size_idx = toks.size();
    for (size_t i = 0; i < toks.size(); i++) {
      std::string s = lc(toks[i]);
      bool has_unit = s.find("px") != std::string::npos || s.find("pt") != std::string::npos ||
                      s.find("rem") != std::string::npos || s.find("em") != std::string::npos ||
                      s.find('%') != std::string::npos;
      bool has_slash = s.find('/') != std::string::npos;
      /* numeric-only tokens ("500") are weights, never the size */
      if (has_unit || has_slash) {
        size_idx = i;
        break;
      }
    }
    for (size_t i = 0; i < size_idx && i < toks.size(); i++) {
      std::string s = lc(toks[i]);
      if (s == "bold" || s == "bolder" || s == "700" || s == "800" || s == "900")
        cs->font_weight = 700;
      else if (s == "500" || s == "600") cs->font_weight = atoi(s.c_str());
      else if (s == "light" || s == "lighter" || s == "300") cs->font_weight = 300;
      else if (s == "italic" || s == "oblique") cs->italic = true;
    }
    if (size_idx < toks.size()) {
      std::string size_tok = toks[size_idx];
      std::string lh;
      size_t slash = size_tok.find('/');
      if (slash != std::string::npos) {
        lh = size_tok.substr(slash + 1);
        size_tok = size_tok.substr(0, slash);
      }
      float sz = (float)atof(size_tok.c_str());
      if (sz > 0) {
        if (size_tok.find("pt") != std::string::npos) sz = sz * 96.f / 72.f;
        else if (size_tok.size() > 3 && size_tok.substr(size_tok.size() - 3) == "rem") sz *= 16;
        else if (size_tok.size() > 2 && size_tok.substr(size_tok.size() - 2) == "em") sz *= cs->font_size;
        cs->font_size = sz;
        rc.em = sz;
      }
      if (!lh.empty()) {
        float n = (float)atof(lh.c_str());
        if (n > 0) { cs->lh_normal = false; cs->line_height_mul = n; cs->line_height.unit = L_NORMAL; }
      }
      /* family = everything after the size */
      std::string fam;
      for (size_t i = size_idx + 1; i < toks.size(); i++) {
        if (!fam.empty()) fam += ",";
        fam += toks[i];
      }
      if (!fam.empty()) {
        std::vector<std::string> fams;
        std::string cur;
        bool in_q = false;
        char q = 0;
        for (char c : fam) {
          if (in_q) { if (c == q) in_q = false; else cur += c; continue; }
          if (c == '"' || c == '\'') { in_q = true; q = c; continue; }
          if (c == ',') { fams.push_back(trim(cur)); cur.clear(); continue; }
          cur += c;
        }
        fams.push_back(trim(cur));
        cs->font_family.clear();
        for (auto& f2 : fams) {
          if (f2.empty()) continue;
          std::string t = f2;
          if (t.size() > kMaxFontFamilyName) t.resize(kMaxFontFamilyName);
          cs->font_family.push_back(std::move(t));
        }
      }
    }
    return true;
  }
  if (prop == "animation" || starts_with(prop, "animation-")) {
    if (prop == "animation-name") { cs->anim_name = trim(v); return true; }
    if (prop == "animation-duration") {
      std::string s = lc(trim(v));
      cs->anim_duration = (float)atof(s.c_str()) * (s.find("ms") != std::string::npos ? 0.001f : 1.f);
      return true;
    }
    if (prop == "animation-delay") {
      std::string s = lc(trim(v));
      cs->anim_delay = (float)atof(s.c_str()) * (s.find("ms") != std::string::npos ? 0.001f : 1.f);
      return true;
    }
    if (prop == "animation-iteration-count") {
      std::string s = lc(trim(v));
      if (s == "infinite") cs->anim_infinite = true;
      else cs->anim_iterations = atoi(s.c_str());
      return true;
    }
    if (prop == "animation-timing-function") { cs->anim_timing = lc(trim(v)); return true; }
    if (prop == "animation") {
      /* shorthand: name duration timing-function delay iteration-count ... */
      std::vector<std::string> toks;
      split_values(v, &toks);
      int times = 0;
      for (auto& tk : toks) {
        std::string s = lc(trim(tk));
        if (s == "infinite") { cs->anim_infinite = true; continue; }
        bool numeric = !s.empty() && (isdigit((unsigned char)s[0]) || s[0] == '.');
        if (numeric && (s.back() == 's' || s.find("ms") == s.size() - 2)) {
          float val = (float)atof(s.c_str()) * (s.find("ms") == s.size() - 2 ? 0.001f : 1.f);
          if (times == 0) cs->anim_duration = val;
          else if (times == 1) cs->anim_delay = val;
          times++;
          continue;
        }
        if (s == "linear" || s == "ease" || s == "ease-in" || s == "ease-out" ||
            s == "ease-in-out" || s == "step-start" || s == "step-end") {
          cs->anim_timing = s;
          continue;
        }
        if (numeric) { cs->anim_iterations = atoi(s.c_str()); continue; }
        if (cs->anim_name.empty()) cs->anim_name = tk;
      }
      return true;
    }
    return true; /* animation-direction / fill-mode / play-state: consumed */
  }
  if (prop == "counter-reset") {
    std::vector<std::string> toks;
    split_values(lc(trim(substitute_vars(v, rc))), &toks);
    cs->counter_reset.clear();
    for (size_t qi = 0; qi < toks.size(); qi++) {
      float v2 = 0;
      if (qi + 1 < toks.size() && (isdigit((unsigned char)toks[qi + 1][0]) || toks[qi + 1][0] == '-')) {
        v2 = (float)atof(toks[qi + 1].c_str());
        qi++;
      }
      cs->counter_reset.push_back({toks[qi], v2});
    }
    return true;
  }
  if (prop == "counter-increment") {
    std::vector<std::string> toks;
    split_values(lc(trim(substitute_vars(v, rc))), &toks);
    cs->counter_increment.clear();
    for (auto& t : toks)
      if (!t.empty() && !(isdigit((unsigned char)t[0]) || t[0] == '-')) cs->counter_increment.push_back(t);
    return true;
  }
  if (prop == "list-style-type") {
    std::string t = lc(trim(v));
    if (t == "none") { cs->list_style = 0; cs->list_kind = 0; }
    else if (t == "disc") cs->list_kind = 1;
    else if (t == "circle") cs->list_kind = 2;
    else if (t == "square") cs->list_kind = 3;
    else if (t == "decimal") cs->list_kind = 4;
    else if (t == "lower-alpha" || t == "lower-latin") cs->list_kind = 5;
    else if (t == "upper-alpha" || t == "upper-latin") cs->list_kind = 6;
    else if (t == "lower-roman") cs->list_kind = 7;
    else if (t == "upper-roman") cs->list_kind = 8;
    else cs->list_kind = 1;
    if (cs->list_kind != 0) cs->list_style = 1;
    return true;
  }
  if (prop == "list-style") {
    std::string lv = lc(v);
    if (lv.find("none") != std::string::npos) { cs->list_style = 0; cs->list_kind = 0; }
    else {
      std::vector<std::string> toks;
      split_values(v, &toks);
      bool set = false;
      for (auto& t : toks) {
        std::string lt = lc(trim(t));
        uint8_t k = 0;
        if (lt == "disc") k = 1; else if (lt == "circle") k = 2; else if (lt == "square") k = 3;
        else if (lt == "decimal") k = 4;
        else if (lt == "lower-alpha" || lt == "lower-latin") k = 5;
        else if (lt == "upper-alpha" || lt == "upper-latin") k = 6;
        else if (lt == "lower-roman") k = 7; else if (lt == "upper-roman") k = 8;
        if (k) { cs->list_kind = k; set = true; }
      }
      if (!set && cs->list_kind == 0) cs->list_kind = 1;
      cs->list_style = 1;
    }
    return true;
  }
  if (prop == "border-collapse") { cs->border_collapse = lc(v) == "collapse"; return true; }
  if (prop == "clear") {
    std::string s = lc(v);
    cs->clear = s == "left" ? 1 : (s == "right" ? 2 : (s == "both" ? 3 : 0));
    return true;
  }
  if (prop == "float") {
    std::string s = lc(v);
    cs->css_float = s == "left" ? 1 : (s == "right" ? 2 : 0);
    return true;
  }
  if (prop == "scroll-snap-type") {
    std::string s2 = lc(trim(substitute_vars(v, rc)));
    cs->snap_type = s2 == "none" || s2.empty() ? 0 : 1;
    return true;
  }
  if (prop == "scroll-snap-align") {
    std::string s2 = lc(trim(substitute_vars(v, rc)));
    if (s2.find("center") != std::string::npos) cs->snap_align = 2;
    else if (s2.find("end") != std::string::npos) cs->snap_align = 3;
    else cs->snap_align = s2 == "none" ? 0 : 1;
    return true;
  }
  if (prop == "columns") {
    /* shorthand: <column-count> || <column-width> (resets unspecified parts) */
    cs->column_count = 0;
    cs->column_width = Length{};
    std::vector<std::string> toks;
    split_values(lc(trim(substitute_vars(v, rc))), &toks);
    for (auto& t0 : toks) {
      std::string t = trim(t0);
      if (t.empty() || t == "auto") continue;
      bool all_digits = true;
      for (char c : t)
        if (!isdigit((unsigned char)c)) { all_digits = false; break; }
      if (all_digits) {
        cs->column_count = atoi(t.c_str());
      } else {
        Length L;
        parse_length(t, &L, rc);
        if (L.unit != L_AUTO && L.unit != L_NORMAL) cs->column_width = L;
      }
    }
    return true;
  }
  if (prop == "column-count") {
    std::string s2 = lc(trim(substitute_vars(v, rc)));
    cs->column_count = s2 == "auto" ? 0 : atoi(s2.c_str());
    return true;
  }
  if (prop == "column-width") {
    parse_length(substitute_vars(v, rc), &cs->column_width, rc);
    if (cs->column_width.unit == L_AUTO || cs->column_width.unit == L_NORMAL)
      cs->column_width = Length{};
    return true;
  }
  if (prop == "column-gap") {
    parse_length(substitute_vars(v, rc), &cs->column_gap, rc);
    if (cs->column_gap.unit == L_NORMAL || cs->column_gap.unit == L_AUTO)
      cs->column_gap = Length{};
    return true;
  }
  if (prop == "column-rule" || starts_with(prop, "column-rule-")) {
    std::string body = lc(trim(substitute_vars(v, rc)));
    if (body == "none") { cs->column_rule_style = 0; return true; }
    std::vector<std::string> toks;
    split_values(body, &toks);
    for (auto& t : toks) {
      if (t == "solid" || t == "dashed" || t == "dotted" || t == "double")
        cs->column_rule_style = t == "solid" ? 1 : (t == "dashed" ? 2 : (t == "dotted" ? 3 : 4));
      else if (!t.empty() && (isdigit((unsigned char)t[0]) || t[0] == '.'))
        cs->column_rule_w = (float)atof(t.c_str());
      else {
        Color c;
        if (parse_css_color(trim(substitute_vars(v, rc)), rc, &c)) {
          cs->column_rule_color = c;
          cs->column_rule_color_set = true;
        }
      }
    }
    return true;
  }
  if (prop == "transition-property" || prop == "transition-duration" ||
      prop == "transition-delay" || prop == "transition-timing-function") {
    std::string body = substitute_vars(v, rc);
    auto parse_time = [](const std::string& tok) {
      std::string s2 = lc(trim(tok));
      float v = (float)atof(s2.c_str());
      return s2.find("ms") != std::string::npos ? v * 0.001f : v;
    };
    if (prop == "transition-duration" || prop == "transition-delay") {
      std::vector<std::string> ts;
      split_values(lc(body), &ts);
      if (!ts.empty()) {
        if (prop == "transition-duration") cs->trans_dur = parse_time(ts[0]);
        else cs->trans_delay = parse_time(ts[0]);
      }
      for (size_t qi = 0; qi < ts.size() && qi < cs->trans_list.size(); qi++) {
        if (prop == "transition-duration") cs->trans_list[qi].dur = parse_time(ts[qi]);
        else cs->trans_list[qi].delay = parse_time(ts[qi]);
      }
      if (cs->trans_list.empty() && !ts.empty()) {
        ComputedStyle::TransDef d;
        d.prop = "all";
        d.dur = prop == "transition-duration" ? cs->trans_dur : 0;
        d.delay = prop == "transition-delay" ? cs->trans_delay : 0;
        d.timing = cs->trans_timing;
        cs->trans_list.push_back(d);
      }
      if (!cs->trans_list.empty()) g_any_transitions = true;
      return true;
    }
    if (prop == "transition-property") {
      std::vector<std::string> ts;
      split_values(lc(body), &ts);
      cs->trans_list.clear();
      for (auto& t : ts) {
        std::string pn = lc(trim(t));
        if (pn.empty() || pn == "none") continue;
        ComputedStyle::TransDef d;
        d.prop = pn;
        d.dur = cs->trans_dur;
        d.delay = cs->trans_delay;
        d.timing = cs->trans_timing;
        cs->trans_list.push_back(d);
      }
      if (!cs->trans_list.empty()) g_any_transitions = true;
      return true;
    }
    if (prop == "transition-timing-function") {
      cs->trans_timing = lc(trim(substitute_vars(v, rc)));
      for (auto& d : cs->trans_list) d.timing = cs->trans_timing;
      return true;
    }
    std::vector<std::string> toks;
    {
      std::string cur;
      for (char c : body) {
        if (isspace((unsigned char)c)) {
          if (!cur.empty()) { toks.push_back(cur); cur.clear(); }
        } else cur += c;
      }
      if (!cur.empty()) toks.push_back(cur);
    }
    cs->trans_props = 0;
    cs->trans_dur = 0;
    cs->trans_timing = "ease";
    cs->trans_list.clear();
    ComputedStyle::TransDef cur_def;
    cur_def.prop = "all";
    bool have_def = false;
    for (auto& t : toks) {
      std::string s = lc(t);
      if (s == "all") cs->trans_props = 15;
      else if (s == "opacity") cs->trans_props |= 1;
      else if (s == "color") cs->trans_props |= 2;
      else if (s == "background-color") cs->trans_props |= 4;
      else if (s == "transform") cs->trans_props |= 8;
      else if (s.rfind("cubic-bezier(", 0) == 0)
        cs->trans_timing = s;
      else if (s == "ease" || s == "linear" || s == "ease-in" || s == "ease-out" || s == "ease-in-out")
        cs->trans_timing = s;
      else if (!s.empty() && (isdigit((unsigned char)s[0]) || s[0] == '.') &&
               (s.back() == 's' || s.find("ms") == s.size() - 2)) {
        float tv2 = (float)atof(s.c_str()) * (s.find("ms") != std::string::npos ? 0.001f : 1.f);
        if (have_def && cur_def.dur > 0) {
          cs->trans_list.push_back(cur_def);
          cur_def = ComputedStyle::TransDef{};
          cur_def.prop = "all";
        }
        cur_def.dur = tv2;
        have_def = true;
      }
    }
    if (have_def) cs->trans_list.push_back(cur_def);
    if (cs->trans_props && cs->trans_dur > 0) g_any_transitions = true;
    if (!cs->trans_list.empty()) g_any_transitions = true;
    return true;
  }
  /* ignored-but-consumed properties (animations, transitions, will-change, etc.) */
  static const char* kIgnored[] = {
    "transition", "transition-property", "transition-duration", "transition-timing-function",
    "transition-delay", "will-change", "pointer-events", "user-select", "touch-action",
    "outline", "outline-width", "outline-style", "outline-color", "outline-offset", "resize",
    "scroll-behavior", "scroll-margin", "scroll-padding", "visibility",
    "unicode-bidi", "direction", "quotes", "tab-size",
    "text-overflow", "word-break", "overflow-wrap", "word-wrap", "hyphens", "text-justify",
    "font-variant", "font-feature-settings", "font-kerning", "font-stretch", "font-display",
    "src", "unicode-range", "text-rendering", "-webkit-font-smoothing", "-moz-osx-font-smoothing",
    "mix-blend-mode", "isolation", "contain", "all", "grid-area", "grid-auto-flow", "grid-auto-rows",
    "grid-auto-columns", "grid-template-areas", "place-content", "place-self",
    "mask", "mask-image", "clip-path",
    "text-wrap", "text-indent", "caret-color", "accent-color", "color-scheme",
    "forced-color-adjust", "appearance", "-webkit-appearance", "-webkit-box-orient",
    "-webkit-line-clamp", "-webkit-box-pack", "-webkit-align-items", "-webkit-flex-direction",
    "zoom", "vector-effect", nullptr
  };
  for (int i = 0; kIgnored[i]; i++)
    if (prop == kIgnored[i]) return true;
  /* vendor prefixed anything else: swallow */
  if (starts_with(prop, "-webkit-") || starts_with(prop, "-moz-") || starts_with(prop, "-ms-") ||
      starts_with(prop, "-o-"))
    return true;
  return false;
}

struct UaSheet {
  StyleSheet sheet;
  UaSheet() {
    static const char* ua_css =
      "html{display:block}"
      "body{display:block;margin:8px;}"
      "head,meta,title,link,style,script,template,base,noscript,dialog{display:none}"
      "dialog[open]{display:block}"
      "[popover]:not([open]){display:none}"
      "[popover][open]{display:block;position:fixed;z-index:2147483000;left:50%;top:50%;transform:translate(-50%,-50%)}"
      "dialog[data-sq-modal]{position:fixed;z-index:2147483001;left:10%;top:10%;width:80%;max-height:80%;overflow:auto}"
      "[data-sq-fullscreen]{position:fixed!important;z-index:2147483002!important;left:0!important;top:0!important;width:100vw!important;height:100vh!important;margin:0!important}"
      "div,section,article,header,footer,nav,main,aside,figure,figcaption,form,fieldset,"
      "address,blockquote,pre,hr,dl,dt,dd{display:block}"
      "center{display:block;text-align:center}"
      "h1{display:block;font-size:2em;font-weight:700;margin:0.67em 0}"
      "h2{display:block;font-size:1.5em;font-weight:700;margin:0.83em 0}"
      "h3{display:block;font-size:1.17em;font-weight:700;margin:1em 0}"
      "h4{display:block;font-size:1em;font-weight:700;margin:1.33em 0}"
      "h5{display:block;font-size:0.83em;font-weight:700;margin:1.67em 0}"
      "h6{display:block;font-size:0.67em;font-weight:700;margin:2.33em 0}"
      "p{display:block;margin:1em 0}"
      "ul,ol{display:block;margin:1em 0;padding-left:40px}"
      "ol{list-style-type:decimal}"
      "li{display:list-item}"
      "li{counter-increment:list-item}"
      "dd{margin-left:40px}"
      "b,strong{font-weight:700}"
      "i,em,cite,var{font-style:italic}"
      "u,ins{text-decoration:underline}"
      "s,strike,del{text-decoration:line-through}"
      "small{font-size:0.83em}"
      "big{font-size:1.17em}"
      "sub{font-size:0.83em}"
      "sup{font-size:0.83em}"
      "a{color:#0000EE;text-decoration:underline}"
      "img,svg,video,canvas,picture,iframe,object,embed{display:inline-block}"
      "input,button,select,textarea{display:inline-block}"
      "button{font-weight:400}"
      "table{display:table;border-collapse:collapse}"
      "caption{display:block;text-align:center}"
      "col,colgroup{display:none}"
      "hr{display:block;margin:0.5em auto;border-width:1px;border-style:solid;border-color:#808080}"
      "tbody,thead,tfoot{display:table-row-group}"
      "tr{display:table-row}"
      "td,th{display:table-cell;padding:1px;vertical-align:middle}"
      "th{font-weight:700;text-align:center}"
      "legend,label,option,optgroup{display:block}"
      "mark{background-color:#ff0;color:#000}"
      "input[type=hidden]{display:none}"
      "input:not([type=checkbox]):not([type=radio]):not([type=submit]):not([type=button]):not([type=reset]):not([type=hidden]):not([type=range]):not([type=color]),"
      "textarea,select{background:#ffffff;border:1px solid #767676;border-radius:4px;padding:4px 8px}"
      "input:focus,textarea:focus,select:focus,button:focus{box-shadow:0 0 0 2px rgba(59,91,219,.45)}"
      "input[type=submit],input[type=button],input[type=reset],button{background:#e9e9ed;border:1px solid #8a8a8a;border-radius:6px;padding:5px 14px}"
      "code,tt,kbd,samp,pre{font-family:monospace}"
      "pre{white-space:pre;margin:1em 0}"
      "blockquote{margin:1em 40px}"
      "fieldset{margin:0 2px;padding:0.35em 0.75em 0.625em}"
      "br{display:inline}";
    css_parse_stylesheet(ua_css, &sheet, 99999, 99999);
    for (auto& r : sheet.rules) r.origin = 0;
  }
};

static UaSheet& ua_sheet() {
  static UaSheet ua;
  return ua;
}

/* initial computed style */
static void init_computed(ComputedStyle* cs, const ComputedStyle* parent) {
  if (parent) {
    /* inherited props */
    cs->color = parent->color;
    cs->cursor = parent->cursor;
    cs->font_family = parent->font_family;
    cs->font_weight = parent->font_weight;
    cs->italic = parent->italic;
    cs->letter_spacing = parent->letter_spacing;
    cs->word_spacing = parent->word_spacing;
    cs->text_align = parent->text_align;
    cs->text_transform = parent->text_transform;
    cs->white_space = parent->white_space;
    cs->line_height_mul = parent->line_height_mul;
    cs->lh_normal = parent->lh_normal;
    cs->line_height = parent->line_height;
    cs->list_style = parent->list_style;
    cs->font_size = parent->font_size;
  } else {
    cs->color = Color{255, 0, 0, 0};
    cs->font_family = {"Inter"};
    cs->font_weight = 400;
    cs->font_size = 16;
    cs->lh_normal = true;
    cs->line_height_mul = 1.2f;
  }
}

struct MatchedRule {
  const Rule* rule;
  const Selector* sel;
  uint32_t sort_key; /* origin<<24 | spec<<8 | order */
};

/* general performance: CSS rule index by tag.
 *
 * The cascade's hot loop is collect_rules_for(), which used to walk every
 * rule in the stylesheet and try selector_matches() on each. On a
 * utility-generated page with ~5000 rules, that's 5000 selector-match
 * attempts per element,
 * most of which fail at the rightmost compound because the tag or class
 * doesn't match. We pre-build a hash index keyed by the *rightmost*
 * compound's tag (and "*" / "" for universal rules), so collect_rules_for
 * can fetch only the rules that could possibly match an element of a given
 * tag, plus the universal bucket.
 *
 * The index is rebuilt whenever the stylesheet changes (style_tree() at
 * the top of each restyle). Building it is O(rules × selectors) which is
 * the same cost as a single collect pass, so it pays for itself after one
 * element's worth of cascade work, and there are always many elements. */
struct RuleIndex {
  /* tag -> list of rule* + selector* (pointers into the stylesheet, which
   * must outlive the index). Stable as long as the StyleSheet's rules
   * vector isn't resized (style_tree rebuilds the index after a parse). */
  std::unordered_map<std::string, std::vector<std::pair<const Rule*, const Selector*>>> by_tag;
  /* rules whose rightmost compound has no tag (e.g. ".foo", "#bar", "*") */
  std::vector<std::pair<const Rule*, const Selector*>> universal;
  /* the sheet this index was built from; collect_rules_for compares the
   * sheet pointer it was given against this to know whether to use the
   * index or fall back to the linear scan. UA sheet (a different object)
   * thus falls back to linear scan, which is fine, it's tiny. */
  const StyleSheet* source = nullptr;
  bool built = false;
};
static RuleIndex g_rule_index;
static std::mutex g_rule_index_mtx;

static void build_rule_index(const StyleSheet& sheet) {
  std::lock_guard<std::mutex> lk(g_rule_index_mtx);
  g_rule_index.by_tag.clear();
  g_rule_index.universal.clear();
  for (const Rule& r : sheet.rules) {
    if (r.starting) continue; /* starting-style rules need their own gate */
    for (const Selector& sel : r.sels) {
      if (sel.parts.empty()) continue;
      const SelPart& last = sel.parts.back();
      if (!last.pseudo_element.empty()) continue; /* pseudo-element rules */
      if (!last.tag.empty() && last.tag != "*") {
        g_rule_index.by_tag[last.tag].push_back({&r, &sel});
      } else {
        g_rule_index.universal.push_back({&r, &sel});
      }
    }
  }
  g_rule_index.source = &sheet;
  g_rule_index.built = true;
}

/* Find the nearest ancestor element of `el` that is a CSS container (has
 * container_type != 0) and whose container-name tokens include `name_filter`
 * (empty filter = any container, including unnamed ones). Returns the
 * container node (whose cq_w / cq_h carry the size measured by the previous
 * layout pass) or nullptr when no eligible container exists.
 *
 * The spec query context for an element's own @container rules is the nearest
 * *ancestor* container, not the element itself, so we skip el and start at
 * el->parent. */
static bool container_name_matches(const std::string& names, const std::string& filter) {
  size_t p = 0;
  while (p < names.size()) {
    while (p < names.size() && isspace((unsigned char)names[p])) p++;
    size_t e = p;
    while (e < names.size() && !isspace((unsigned char)names[e])) e++;
    if (e > p && names.compare(p, e - p, filter) == 0) return true;
    p = e;
  }
  return false;
}

static const Node* find_container_for(const Node* el, const std::string& name_filter) {
  for (const Node* p = el->parent; p; p = p->parent) {
    if (p->type != N_ELEMENT) continue;
    const ComputedStyle* pcs = p->cs;
    if (!pcs || pcs->container_type == 0) continue;
    /* name filter: empty = any container; else one of the space-separated
     * container-name tokens must equal it. */
    if (!name_filter.empty()) {
      if (!container_name_matches(pcs->container_name, name_filter)) continue;
    }
    return p;
  }
  return nullptr;
}

static void collect_rules_for(const Node* el, const StyleSheet& sheet, std::vector<MatchedRule>* out) {
  std::lock_guard<std::mutex> lk(g_rule_index_mtx);
  /* if the index was built against THIS sheet, use it; otherwise fall back
   * to the linear scan. The UA sheet is a different object and is small, so
   * it always goes through the linear path. */
  if (g_rule_index.built && g_rule_index.source == &sheet) {
    const auto& tag_bucket = g_rule_index.by_tag.find(el->tag);
    const std::vector<std::pair<const Rule*, const Selector*>>* buckets[2] = {
        tag_bucket != g_rule_index.by_tag.end() ? &tag_bucket->second : nullptr,
        &g_rule_index.universal,
    };
    for (int b = 0; b < 2; b++) {
      if (!buckets[b]) continue;
      for (const auto& rs : *buckets[b]) {
        const Rule* r = rs.first;
        const Selector* sel = rs.second;
        if (r->starting && !css_starting_active()) continue;
        /* @container evaluation: walk up from el's parent to find the nearest
         * container matching the rule's name filter, then evaluate the query
         * against that container's last-known size. If no eligible container,
         * the rule does not apply. */
        if (r->container_query) {
          const Node* ctr = find_container_for(el, r->container_name_filter);
          if (!ctr) continue;
          bool ok = r->container_query->eval((int)ctr->cq_w, (int)ctr->cq_h);
          if (!ok) continue;
        }
        if (selector_matches(el, *sel)) {
          uint32_t key = (uint32_t)r->origin << 24 | (uint32_t)sel->specificity << 8 | (uint32_t)(r->order & 0xFFFF);
          out->push_back(MatchedRule{r, sel, key});
        }
      }
    }
    return;
  }
  /* fallback: linear scan (UA sheet, or before first style_tree) */
  for (const Rule& r : sheet.rules) {
    if (r.starting && !css_starting_active()) continue;
    if (r.container_query) {
      const Node* ctr = find_container_for(el, r.container_name_filter);
      if (!ctr) continue;
      bool ok = r.container_query->eval((int)ctr->cq_w, (int)ctr->cq_h);
      if (!ok) continue;
    }
    for (const Selector& sel : r.sels) {
      const std::string& pe = sel.parts.back().pseudo_element;
      if (!pe.empty()) continue;
      if (selector_matches(el, sel)) {
        uint32_t key = (uint32_t)r.origin << 24 | (uint32_t)sel.specificity << 8 | (uint32_t)(r.order & 0xFFFF);
        out->push_back(MatchedRule{&r, &sel, key});
        break;
      }
    }
  }
}

static void collect_pseudo_rules(const Node* el, const char* pe_name, const StyleSheet& sheet,
                                 std::vector<MatchedRule>* out) {
  for (const Rule& r : sheet.rules) {
    for (const Selector& sel : r.sels) {
      if (sel.parts.back().pseudo_element != pe_name) continue;
      Selector sel_no_pe = sel;
      sel_no_pe.parts.back().pseudo_element = "";
      if (selector_matches(el, sel_no_pe)) {
        uint32_t key = (uint32_t)r.origin << 24 | (uint32_t)sel.specificity << 8 | (uint32_t)(r.order & 0xFFFF);
        out->push_back(MatchedRule{&r, &sel, key});
        break;
      }
    }
  }
}

static void sort_rules(std::vector<MatchedRule>* rules) {
  std::stable_sort(rules->begin(), rules->end(),
                   [](const MatchedRule& a, const MatchedRule& b) { return a.sort_key < b.sort_key; });
}

static void compute_style_for(Node* el, const ComputedStyle* parent, const CustomProps* parent_vars,
                              const StyleSheet& sheet, float rem, int vw, int vh, bool recurse = true,
                              int depth = 0);

/* parallel style resolution: top-level subtrees under the body are styled
 * concurrently (cascade state only flows downward: inherited props, custom
 * properties and counters; shared mutation points are atomic/mutexed) */
static void style_subtree_parallel(Document* doc, int vw, int vh);

void style_tree(Document* doc, int vw, int vh) {
  PerfScope ps(g_perf.layout_us, perf_layout_depth());
  ua_sheet(); /* ensure built */
  /* general performance: (re)build the CSS rule index against the document's
   * stylesheet. The index is consulted by collect_rules_for() to skip rules
   * whose rightmost compound tag can't possibly match the element being
   * styled. Rebuild whenever style_tree() is called because the sheet may
   * have grown (new @import resolved, dynamic <style> insertions, etc.). */
  build_rule_index(doc->sheet);
  g_trans_running = false; /* a fresh cascade decides again what is in flight */
  g_anim_running = false;
  bool first_pass = !doc->starting_done;
  if (first_pass && !doc->sheet.rules.empty()) {
    bool has_starting = false;
    for (auto& r : doc->sheet.rules)
      if (r.starting) { has_starting = true; break; }
    if (has_starting) g_starting_until = anim_time_s() + 0.05;
  }
  ComputedStyle initial;
  init_computed(&initial, nullptr);
  compute_style_for(doc->html ? doc->html : doc->root, &initial, &doc->root_vars, doc->sheet, doc->root_font_size, vw, vh);
  if (doc->html && doc->html->cs) {
    doc->root_font_size = doc->html->cs->font_size;
    /* recompute html + subtree if font-size changed rem basis */
    compute_style_for(doc->html, &initial, &doc->root_vars, doc->sheet, doc->root_font_size, vw, vh);
  }
  /* parallel pass: style top-level body subtrees on worker threads */
  if (doc->body && doc->body->cs) {
    std::vector<Node*> tops;
    for (Node* c : doc->body->children)
      if (c->type == N_ELEMENT) tops.push_back(c);
    if (tops.size() >= 3) {
      unsigned hw = std::thread::hardware_concurrency();
      size_t nthreads = std::min(tops.size(), (size_t)std::max(1u, hw ? hw - 1 : 1u));
      std::atomic<size_t> next{0};
      auto worker = [&]() {
        for (;;) {
          size_t q = next.fetch_add(1);
          if (q >= tops.size()) break;
          compute_style_for(tops[q], doc->body->cs, &doc->root_vars, doc->sheet,
                            doc->root_font_size, vw, vh);
        }
      };
      std::vector<std::thread> pool;
      for (size_t t = 1; t < nthreads; t++) pool.emplace_back(worker);
      worker();
      for (auto& th : pool) th.join();
    }
  }
  if (first_pass && g_starting_until > 0) doc->starting_done = true;
  if (g_starting_until > 0 && anim_time_s() >= g_starting_until) {
    doc->starting_done2 = true;
    g_starting_until = -1;
  }
}

void style_subtree(Document* doc, Node* root, int vw, int vh) {
  if (!doc || !root || root->type != N_ELEMENT) return;
  PerfScope ps(g_perf.layout_us, perf_layout_depth());
  ComputedStyle* parent_cs = root->parent && root->parent->cs ? root->parent->cs : nullptr;
  if (!parent_cs) {
    style_tree(doc, vw, vh);
    return;
  }
  compute_style_for(root, parent_cs, &doc->root_vars, doc->sheet, doc->root_font_size, vw, vh);
}

static float anim_time_s() {
  using clock = std::chrono::steady_clock;
  static clock::time_point base = clock::now();
  return std::chrono::duration<float>(clock::now() - base).count();
}

static float cubic_bezier_ease(float x1, float y1, float x2, float y2, float t) {
  /* solve bezier x(u) = t by bisection, then evaluate y(u) */
  if (t <= 0) return 0;
  if (t >= 1) return 1;
  auto bez = [](float p0, float p1, float p2, float p3, float u) {
    float v = 1 - u;
    return v * v * v * p0 + 3 * v * v * u * p1 + 3 * v * u * u * p2 + u * u * u * p3;
  };
  float lo = 0, hi = 1;
  for (int it = 0; it < 24; it++) {
    float mid = (lo + hi) / 2;
    float x = bez(0, x1, x2, 1, mid);
    if (x < t) lo = mid;
    else hi = mid;
  }
  float u = (lo + hi) / 2;
  return bez(0, y1, y2, 1, u);
}

static float anim_ease(const std::string& tf, float t) {
  if (t <= 0) return 0;
  if (t >= 1) return 1;
  if (tf.rfind("cubic-bezier(", 0) == 0) {
    float x1 = 0.25f, y1 = 0.1f, x2 = 0.25f, y2 = 1.f;
    if (sscanf(tf.c_str() + 13, "%f , %f , %f , %f", &x1, &y1, &x2, &y2) == 4 ||
        sscanf(tf.c_str() + 13, "%f,%f,%f,%f", &x1, &y1, &x2, &y2) == 4) {
      return cubic_bezier_ease(x1, y1, x2, y2, t);
    }
  }
  if (tf == "ease-in-out") return t * t * (3 - 2 * t);
  if (tf == "ease-in") return t * t;
  if (tf == "ease-out") return 1 - (1 - t) * (1 - t);
  if (tf == "ease") return t < 0.5f ? 2 * t * t : 1 - 2 * (1 - t) * (1 - t);
  return t; /* linear, steps (approximated) */
}

/* apply the keyframe-animated values for `cs` at the current time */
static void evaluate_animation(ComputedStyle* cs, const StyleSheet& sheet, ResolveCtx& rc) {
  if (cs->anim_name.empty() || cs->anim_duration <= 0) return;
  const KeyframesRule* kr = nullptr;
  for (auto& k : sheet.keyframes)
    if (k.name == cs->anim_name) { kr = &k; break; }
  if (!kr || kr->steps.size() < 2) return;

  float t;
  /* scroll-driven animations: when anim_timeline_kind is non-zero the
   * animation's progress comes from scroll position, not wall-clock time.
   *   1=scroll(nearest)   2=scroll(root)   3=view(nearest)   4=view(root)
   * The thread-local scroll context (g_anim_scroll_ctx) is populated by
   * style_reanimate() from Instance::scroll_y and the root box. For
   * scroll timelines, progress = scroll_y / (page_h - viewport_h).
   * For view timelines, progress depends on the element's box position
   * relative to the viewport (0 when entering, 1 when leaving). */
  if (cs->anim_timeline_kind != 0 && g_anim_scroll_ctx.valid) {
    float vh = (float)g_anim_scroll_ctx.viewport_h;
    float page_h = (float)g_anim_scroll_ctx.page_h;
    float sy = (float)g_anim_scroll_ctx.scroll_y;
    if (cs->anim_timeline_kind == 1 || cs->anim_timeline_kind == 2) {
      /* scroll timeline: 0..1 across the scrollable range. */
      float range = page_h - vh;
      if (range <= 0) t = 0;
      else t = clamp01(sy / range) * cs->anim_duration;
    } else {
      /* view timeline: progress based on the element's box position
       * relative to the viewport. 0 = element bottom at viewport top
       * (about to enter), 1 = element top at viewport bottom (fully
       * scrolled past). */
      if (g_anim_scroll_ctx.elem_box) {
        /* elem_box is set by style_reanimate() right before calling us,
         * for the element whose animation we're evaluating. */
        float ey = g_anim_scroll_ctx.elem_box_y;
        float eh = g_anim_scroll_ctx.elem_box_h;
        /* element enters when ey + eh > sy, leaves when ey < sy + vh */
        float enter = ey + eh - sy;          /* 0 when fully entered */
        float leave = (sy + vh) - ey;        /* > eh when fully past */
        /* progress: map [enter=vh, leave=-eh] -> [0, 1] */
        float span = vh + eh;
        if (span <= 0) t = 0;
        else {
          float prog = (vh - enter) / span;  /* 0 at start, 1 at end */
          prog = clamp01(prog);
          t = prog * cs->anim_duration;
        }
      } else {
        t = 0;
      }
    }
    /* skip the wall-clock delay for scroll-driven animations */
  } else {
    t = anim_time_s() - cs->anim_delay;
  }
  if (t < 0) t = 0;
  /* remember whether this animation still advances, so the frame loop can
   * stop once finite animations have played out instead of relayouting and
   * repainting the whole document forever */
  if (cs->anim_timeline_kind != 0 || cs->anim_infinite) {
    g_anim_running = true;
  } else {
    int iters = cs->anim_iterations > 0 ? cs->anim_iterations : 1;
    if (t < cs->anim_duration * (float)iters) g_anim_running = true;
  }
  float prog;
  if (cs->anim_infinite && cs->anim_timeline_kind == 0) {
    prog = fmodf(t, cs->anim_duration) / cs->anim_duration;
  } else {
    prog = t / cs->anim_duration;
    if (prog > 1) prog = 1;
  }
  float pct = prog * 100.f;

  /* gather per-property (pct, value) lists */
  std::vector<std::string> props;
  for (auto& st : kr->steps)
    for (auto& d : st.second)
      if (std::find(props.begin(), props.end(), d.prop) == props.end()) props.push_back(d.prop);

  for (auto& prop : props) {
    /* bracketing steps for this property */
    float lo_p = -1, hi_p = -1;
    std::string lo_v, hi_v;
    for (auto& st : kr->steps) {
      for (auto& d : st.second) {
        if (d.prop != prop) continue;
        if (st.first <= pct && st.first >= lo_p) { lo_p = st.first; lo_v = d.value; }
        if (st.first > pct && (hi_p < 0 || st.first < hi_p)) { hi_p = st.first; hi_v = d.value; }
      }
    }
    if (lo_p < 0) {
      /* only a `to` step: CSS implies from = the current (identity) value */
      if (prop == "transform" && hi_p >= 0) { lo_p = 0; lo_v = "translateX(0%)"; }
      else continue;
    }
    std::string val;
    if (hi_p < 0) {
      val = lo_v; /* past the last keyframe */
    } else {
      /* interpolate when both sides resolve to the same length unit */
      Length L1, L2;
      parse_length(substitute_vars(lo_v, rc), &L1, rc);
      parse_length(substitute_vars(hi_v, rc), &L2, rc);
      float f = anim_ease(cs->anim_timing, (pct - lo_p) / (hi_p - lo_p));
      if (L1.unit == L2.unit && (L1.unit == L_PX || L1.unit == L_PCT)) {
        float v = L1.val + (L2.val - L1.val) * f;
        char buf[64];
        snprintf(buf, sizeof(buf), L1.unit == L_PX ? "%.2fpx" : "%.2f%%", v);
        val = buf;
      } else if (prop == "transform") {
        /* interpolate translateX(<n>%) between keyframes */
        auto txpct = [](const std::string& v) -> float {
          size_t p = v.find("translateX");
          if (p == std::string::npos) return 0;
          return (float)atof(v.c_str() + p + 10);
        };
        cs->anim_tx = true;
        cs->anim_tx_pct = txpct(lo_v) + (txpct(hi_v) - txpct(lo_v)) * f;
        return; /* transform handled, no declaration re-apply */
      } else {
        val = f >= 1 ? hi_v : lo_v; /* non-interpolable: step */
      }
    }
    apply_declaration(cs, prop, val, rc, nullptr);
  }
}

struct TransVal {
  float from = 0, to = 0;                 /* opacity */
  Color c_from{}, c_to{};                 /* color / background-color */
  bool c_valid = false;
  float m_from[6] = {1, 0, 0, 1, 0, 0};   /* transform */
  float m_to[6] = {1, 0, 0, 1, 0, 0};
  bool m_valid = false;
  double t0 = 0;
  float dur = 0;
  float delay = 0;
  float prop_dur = 0, prop_delay = 0;
  std::string prop_timing;
  std::string timing;
};
static std::unordered_map<Node*, std::map<std::string, TransVal>> g_transitions;
static std::mutex g_trans_mtx; /* guards g_transitions (parallel styling) */

void transitions_reset() {
  std::lock_guard<std::mutex> lk(g_trans_mtx);
  g_transitions.clear();
  g_any_transitions = false;
  g_trans_running = false;
  g_anim_running = false;
}

void transitions_forget(Document* doc) {
  if (!doc || !doc->root) return;
  {
    std::lock_guard<std::mutex> lk(g_trans_mtx);
    std::vector<Node*> stack{doc->root};
    while (!stack.empty()) {
      Node* n = stack.back();
      stack.pop_back();
      g_transitions.erase(n);
      for (Node* child : n->children) stack.push_back(child);
    }
  }
  {
    std::lock_guard<std::mutex> lk(g_rule_index_mtx);
    if (g_rule_index.source == &doc->sheet) {
      g_rule_index.built = false;
      g_rule_index.source = nullptr;
      g_rule_index.by_tag.clear();
      g_rule_index.universal.clear();
    }
  }
}

/* drop every global cache that holds pointers into a document being torn
 * down, so a new document can't inherit stale rule matches or transitions */
void style_reset_global_state() {
  std::lock_guard<std::mutex> lk(g_rule_index_mtx);
  g_rule_index.built = false;
  g_rule_index.source = nullptr;
  g_rule_index.by_tag.clear();
  g_rule_index.universal.clear();
  transitions_reset();
  g_starting_until = -1;
}
bool css_has_transitions() { return g_trans_running; }
bool css_has_animations() { return g_anim_running; }

static Color transition_lerp_color(const Color& a, const Color& b, float t) {
  Color r;
  r.a = (uint8_t)(a.a + ((int)b.a - (int)a.a) * t);
  r.r = (uint8_t)(a.r + ((int)b.r - (int)a.r) * t);
  r.g = (uint8_t)(a.g + ((int)b.g - (int)a.g) * t);
  r.b = (uint8_t)(a.b + ((int)b.b - (int)a.b) * t);
  return r;
}

static void apply_transitions(Node* el, ComputedStyle* cs) {
  if (!el || !cs || cs->trans_props == 0 || cs->trans_dur <= 0) return;
  double now = anim_time_s();
  std::lock_guard<std::mutex> tlk(g_trans_mtx);
  std::map<std::string, TransVal>& st = g_transitions[el];
  bool running = false;
  auto def_for = [&](const char* prop) -> const ComputedStyle::TransDef* {
    for (auto& d : cs->trans_list)
      if (d.prop == prop) return &d;
    for (auto& d : cs->trans_list)
      if (d.prop == "all") return &d;
    return nullptr;
  };
  auto prop_enabled = [&](const char* prop, uint8_t bit) -> bool {
    if (def_for(prop)) return true;
    return (cs->trans_props & bit) != 0;
  };
  auto timing_for = [&](const char* prop) -> std::string {
    const ComputedStyle::TransDef* d = def_for(prop);
    return d ? d->timing : std::string();
  };
  auto dur_for = [&](const char* prop) -> float {
    const ComputedStyle::TransDef* d = def_for(prop);
    return d && d->dur > 0 ? d->dur : cs->trans_dur;
  };
  auto delay_for = [&](const char* prop) -> float {
    const ComputedStyle::TransDef* d = def_for(prop);
    return d ? d->delay : cs->trans_delay;
  };
  auto progress = [&](const TransVal& tv, double now) {
    if (tv.dur <= 0) return 1.f;
    float e = (float)((now - tv.t0 - tv.delay) / tv.dur);
    if (e <= 0) return 0.f;
    return anim_ease(tv.timing, std::min(1.f, e));
  };
  auto retarget = [&](TransVal& tv, double now) {
    float p = progress(tv, now);
    if (tv.t0 != 0) {
      if (tv.c_valid) tv.c_from = transition_lerp_color(tv.c_from, tv.c_to, p);
      if (tv.m_valid)
        for (int i = 0; i < 6; i++) tv.m_from[i] += (tv.m_to[i] - tv.m_from[i]) * p;
      tv.from += (tv.to - tv.from) * p;
    }
    tv.t0 = now;
    tv.dur = tv.prop_dur > 0 ? tv.prop_dur : cs->trans_dur;
    tv.delay = tv.prop_delay;
    tv.timing = tv.prop_timing.empty() ? cs->trans_timing : tv.prop_timing;
  };
  if (prop_enabled("opacity", 1)) {
    TransVal& tv = st["opacity"];
    if (tv.t0 == 0) {
      tv.from = tv.to = cs->opacity;
      tv.t0 = now;
      tv.prop_dur = dur_for("opacity");
      tv.prop_delay = delay_for("opacity");
      tv.prop_timing = timing_for("opacity");
      tv.dur = tv.prop_dur;
      tv.delay = tv.prop_delay;
      tv.timing = tv.prop_timing.empty() ? cs->trans_timing : tv.prop_timing;
    } else if (tv.to != cs->opacity) {
      retarget(tv, now);
      tv.to = cs->opacity;
    }
    float p = progress(tv, now);
    if (p < 1.f) running = true;
    cs->opacity = tv.from + (tv.to - tv.from) * p;
  }
  if (prop_enabled("color", 2)) {
    TransVal& tv = st["color"];
    if (tv.t0 == 0) {
      tv.c_from = tv.c_to = cs->color;
      tv.c_valid = true;
      tv.t0 = now;
      tv.prop_dur = dur_for("color");
      tv.prop_delay = delay_for("color");
      tv.prop_timing = timing_for("color");
      tv.dur = tv.prop_dur;
      tv.delay = tv.prop_delay;
      tv.timing = tv.prop_timing.empty() ? cs->trans_timing : tv.prop_timing;
    } else if (!(tv.c_to == cs->color)) {
      retarget(tv, now);
      tv.c_to = cs->color;
      tv.c_valid = true;
    }
    float p = progress(tv, now);
    if (p < 1.f) running = true;
    cs->color = transition_lerp_color(tv.c_from, tv.c_to, p);
  }
  if (prop_enabled("background-color", 4)) {
    TransVal& tv = st["background-color"];
    if (tv.t0 == 0) {
      tv.c_from = tv.c_to = cs->bg_color;
      tv.c_valid = true;
      tv.t0 = now;
      tv.prop_dur = dur_for("background-color");
      tv.prop_delay = delay_for("background-color");
      tv.prop_timing = timing_for("background-color");
      tv.dur = tv.prop_dur;
      tv.delay = tv.prop_delay;
      tv.timing = tv.prop_timing.empty() ? cs->trans_timing : tv.prop_timing;
    } else if (!(tv.c_to == cs->bg_color)) {
      retarget(tv, now);
      tv.c_to = cs->bg_color;
      tv.c_valid = true;
    }
    float p = progress(tv, now);
    if (p < 1.f) running = true;
    cs->bg_color = transition_lerp_color(tv.c_from, tv.c_to, p);
  }
  if (prop_enabled("transform", 8)) {
    TransVal& tv = st["transform"];
    bool differs = !tv.m_valid || memcmp(tv.m_to, cs->mat, sizeof(tv.m_to)) != 0;
    if (tv.t0 == 0) {
      memcpy(tv.m_from, cs->mat, sizeof(tv.m_from));
      memcpy(tv.m_to, cs->mat, sizeof(tv.m_to));
      tv.m_valid = true;
      tv.t0 = now;
      tv.prop_dur = dur_for("transform");
      tv.prop_delay = delay_for("transform");
      tv.prop_timing = timing_for("transform");
      tv.dur = tv.prop_dur;
      tv.delay = tv.prop_delay;
      tv.timing = tv.prop_timing.empty() ? cs->trans_timing : tv.prop_timing;
    } else if (differs) {
      retarget(tv, now);
      memcpy(tv.m_to, cs->mat, sizeof(tv.m_to));
      tv.m_valid = true;
    }
    float p = progress(tv, now);
    if (p < 1.f) running = true;
    for (int i = 0; i < 6; i++) cs->mat[i] = tv.m_from[i] + (tv.m_to[i] - tv.m_from[i]) * p;
    static const float kIdentity[6] = {1, 0, 0, 1, 0, 0};
    if (memcmp(cs->mat, kIdentity, sizeof(kIdentity)) != 0) cs->has_transform = true;
  }
  if (running) g_trans_running = true;
}

static void compute_style_for(Node* el, const ComputedStyle* parent, const CustomProps* parent_vars,
                              const StyleSheet& sheet, float rem, int vw, int vh, bool recurse, int depth) {
  /* clear old */
  if (el->cs) { delete el->cs; el->cs = nullptr; }
  ComputedStyle* cs = new ComputedStyle();
  init_computed(cs, parent);
  el->cs = cs;

  /* own custom props */
  CustomProps own_vars;
  if (parent_vars) own_vars = *parent_vars;

  /* inline style attr: highest priority, parse as declarations applied last */
  std::vector<Declaration> inline_decls;
  if (el->type == N_ELEMENT) {
    const std::string* style_attr = el->attr("style");
    if (style_attr && !style_attr->empty()) parse_declarations(*style_attr, &inline_decls);
  }

  /* pass 0: collect declarations (author rules + inline) */
  std::vector<MatchedRule> matched;
  collect_rules_for(el, sheet, &matched);
  sort_rules(&matched);

  struct Pending { const std::string* prop; const std::string* val; bool important; };
  std::vector<Pending> pending;
  /* UA rules are applied first (lowest priority), then author rules and
   * inline styles. This also makes shorthand/longhand overlap behave like
   * the cascade: an author background-color wins over the UA background
   * shorthand on inputs/buttons instead of being overwritten by it. */
  {
    std::vector<MatchedRule> uam;
    collect_rules_for(el, ua_sheet().sheet, &uam);
    sort_rules(&uam);
    for (auto& m : uam)
      for (auto& d : m.rule->decls) pending.push_back({&d.prop, &d.value, d.important});
  }
  for (auto& m : matched)
    for (auto& d : m.rule->decls) pending.push_back({&d.prop, &d.value, d.important});
  for (auto& d : inline_decls) pending.push_back({&d.prop, &d.value, d.important});
  /* important flags: re-sort so importants win */
  std::stable_sort(pending.begin(), pending.end(), [](const Pending& a, const Pending& b) {
    return a.important < b.important;
  });

  /* pass 1: custom properties + font-size (needs var resolution context that includes
   * only inherited vars + own custom prop declarations) */
  ResolveCtx rc;
  rc.vars = &own_vars;
  rc.rem = rem;
  rc.em = cs->font_size;
  rc.vw = (float)vw;
  rc.vh = (float)vh;
  rc.current_color = cs->color;
  for (auto& p : pending) {
    if (starts_with(*p.prop, "--")) apply_declaration(cs, *p.prop, *p.val, rc, &own_vars);
  }
  rc.vars = &own_vars;
  /* font-size */
  for (auto& p : pending) {
    if (*p.prop == "font-size") {
      ResolveCtx rc2 = rc;
      rc2.em = parent ? parent->font_size : 16;
      apply_declaration(cs, *p.prop, *p.val, rc2, &own_vars);
    }
  }
  rc.em = cs->font_size;
  /* color next (for currentColor) */
  for (auto& p : pending)
    if (*p.prop == "color") apply_declaration(cs, *p.prop, *p.val, rc, &own_vars);
  rc.current_color = cs->color;
  /* pass 2: everything else */
  for (auto& p : pending) {
    if (*p.prop == "font-size" || *p.prop == "color" || starts_with(*p.prop, "--")) continue;
    apply_declaration(cs, *p.prop, *p.val, rc, &own_vars);
  }

  /* animations (evaluated after all declarations are in) */
  evaluate_animation(cs, sheet, rc);
  apply_transitions(el, cs);

  /* elements hidden by UA (head/script/...) handled via UA display:none */
  el->needs_style = false;

  /* pseudo elements */
  for (int pe = 0; pe < 2; pe++) {
    const char* pe_name = pe == 0 ? "before" : "after";
    std::vector<MatchedRule> pm;
    collect_pseudo_rules(el, pe_name, sheet, &pm);
    if (pm.empty()) continue;
    ComputedStyle* pcs = new ComputedStyle();
    init_computed(pcs, cs);
    ResolveCtx rc2;
    rc2.vars = &own_vars;
    rc2.rem = rem;
    rc2.em = cs->font_size;
    rc2.current_color = cs->color;
    bool content_set = false;
    std::vector<Pending> ppending;
    for (auto& m : pm)
      for (auto& d : m.rule->decls) ppending.push_back({&d.prop, &d.value, d.important});
    std::stable_sort(ppending.begin(), ppending.end(), [](const Pending& a, const Pending& b) {
      return a.important < b.important;
    });
    for (auto& p : ppending) {
      if (*p.prop == "content") {
        apply_declaration(pcs, *p.prop, *p.val, rc2, nullptr);
        content_set = pcs->content_set;
      }
    }
    if (!content_set) { delete pcs; continue; }
    for (auto& p : ppending) {
      if (*p.prop == "content") continue;
      apply_declaration(pcs, *p.prop, *p.val, rc2, nullptr);
    }
    evaluate_animation(pcs, sheet, rc2);
    pcs->pseudo_before = pe == 0;
    pcs->pseudo_after = pe == 1;
    if (el->pseudo[pe]) delete el->pseudo[pe];
    el->pseudo[pe] = pcs;
  }

  /* ::selection pseudo-element */
  {
    std::vector<MatchedRule> sm;
    collect_pseudo_rules(el, "selection", sheet, &sm);
    if (el->sel_style) { delete el->sel_style; el->sel_style = nullptr; }
    if (!sm.empty()) {
      ComputedStyle* scs = new ComputedStyle();
      init_computed(scs, cs);
      ResolveCtx rc3;
      rc3.vars = &own_vars;
      rc3.rem = rem;
      rc3.em = cs->font_size;
      rc3.current_color = cs->color;
      std::vector<Pending> spending;
      for (auto& m : sm)
        for (auto& d : m.rule->decls) spending.push_back({&d.prop, &d.value, d.important});
      std::stable_sort(spending.begin(), spending.end(), [](const Pending& a, const Pending& b) {
        return a.important < b.important;
      });
      for (auto& p : spending) apply_declaration(scs, *p.prop, *p.val, rc3, nullptr);
      el->sel_style = scs;
    }
  }

  /* recurse children (bounded so hostile nesting cannot overflow the stack) */
  if (recurse && depth < 512) {
    for (Node* c : el->children) {
      if (c->type == N_ELEMENT) compute_style_for(c, cs, &own_vars, sheet, rem, vw, vh, true, depth + 1);
    }
  }
}

/* restyle a single element (no recursion): used by the incremental hover path */
void style_node_single(Document* doc, Node* n, int vw, int vh) {
  if (!doc || !n || n->type != N_ELEMENT) return;
  PerfScope ps(g_perf.layout_us, perf_layout_depth());
  ComputedStyle* parent_cs = n->parent && n->parent->cs ? n->parent->cs : nullptr;
  if (!parent_cs) return;
  compute_style_for(n, parent_cs, &doc->root_vars, doc->sheet, doc->root_font_size, vw, vh, false);
}


/* simplified entry point used by the scrollbar rule parser (square_css.cpp) */
bool parse_css_color(const std::string& raw, Color* out) {
  ResolveCtx rc;
  rc.current_color = Color{255, 0, 0, 0};
  return parse_css_color(raw, rc, out);
}

/* animation-only pass: walk the tree and re-apply keyframe values */
void style_reanimate(Document* doc, int vw, int vh) {
  PerfScope ps(g_perf.layout_us, perf_layout_depth());
  if (!doc || !doc->root || (doc->sheet.keyframes.empty() && !g_any_transitions)) return;
  g_trans_running = false; /* set again below while any transition is in flight */
  g_anim_running = false;
  std::function<void(Node*)> walk = [&](Node* n) {
    if (!n) return;
    if (n->cs) {
      ResolveCtx rc;
      rc.vars = &doc->root_vars;
      rc.em = n->cs->font_size;
      rc.rem = doc->root_font_size;
      rc.vw = (float)vw;
      rc.vh = (float)vh;
      rc.current_color = n->cs->color;
      /* for view() timelines: stash this element's box position so
       * evaluate_animation() can compute view progress against the viewport. */
      if (n->cs->anim_timeline_kind >= 3 && n->box) {
        g_anim_scroll_ctx.elem_box = n->box;
        g_anim_scroll_ctx.elem_box_y = n->box->y;
        g_anim_scroll_ctx.elem_box_h = n->box->h;
      } else {
        g_anim_scroll_ctx.elem_box = nullptr;
      }
      evaluate_animation(n->cs, doc->sheet, rc);
      apply_transitions(n, n->cs);
    }
    for (int pe = 0; pe < 2; pe++) {
      if (n->pseudo[pe]) {
        ResolveCtx rc;
        rc.vars = &doc->root_vars;
        rc.em = n->pseudo[pe]->font_size;
        rc.rem = doc->root_font_size;
        rc.vw = (float)vw;
        rc.vh = (float)vh;
        rc.current_color = n->pseudo[pe]->color;
        g_anim_scroll_ctx.elem_box = nullptr;
        evaluate_animation(n->pseudo[pe], doc->sheet, rc);
      }
    }
    for (Node* c : n->children) walk(c);
  };
  walk(doc->root);
}

void style_set_scroll_anim_ctx(int scroll_y, int viewport_h, int page_h) {
  g_anim_scroll_ctx.scroll_y = scroll_y;
  g_anim_scroll_ctx.viewport_h = viewport_h;
  g_anim_scroll_ctx.page_h = page_h;
  g_anim_scroll_ctx.valid = true;
}
} /* namespace sqrl */
