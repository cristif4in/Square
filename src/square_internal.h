/* Modules:, square_content.cpp HTML parser, CSS parser, cascade, computed styles, square_layout_*.cpp box tree, layout (block/inline/flex/grid/abs), paint (see square_layout_internal.h for the map), square_gfx.cpp software rasterizer, fonts, images, SVG, square_net.cpp HTTP/1.1 + TLS + gzip + URL + thread pool, square_platform.cpp engine instance, load pipeline, QuickJS + DOM API */
#pragma once

#include "square.h"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace sqrl {


struct Color {
  uint8_t a = 255, r = 0, g = 0, b = 0;
  static Color rgba(int rr, int gg, int bb, int aa) {
    return Color{(uint8_t)aa, (uint8_t)rr, (uint8_t)gg, (uint8_t)bb};
  }
  bool operator==(const Color& o) const { return a == o.a && r == o.r && g == o.g && b == o.b; }
};
inline uint32_t color_u32(Color c) { return ((uint32_t)c.a << 24) | ((uint32_t)c.r << 16) | ((uint32_t)c.g << 8) | c.b; }

struct Rect {
  float x = 0, y = 0, w = 0, h = 0;
  bool empty() const { return w <= 0 || h <= 0; }
  bool contains(float px, float py) const { return px >= x && px < x + w && py >= y && py < y + h; }
};

/* rounded-corner clip region (children clipped to a rounded rect) */
struct RoundedClip {
  bool active = false;
  Rect bounds;
  float radius[4] = {0, 0, 0, 0}; /* tl tr br bl */
};

/* length / units */
enum LUnit : uint8_t { L_AUTO = 0, L_PX, L_PCT, L_EM, L_REM, L_VW, L_VH, L_CH, L_FR, L_DEG, L_CALC, L_NORMAL, L_CLAMP, L_MM, L_VMIN, L_VMAX };
struct CalcTerm { float val = 0; uint8_t unit = L_PX; float mul = 1; };
struct Length {
  LUnit unit = L_AUTO;
  float val = 0;                 /* px / percent / em factor / fr factor / deg */
  uint8_t ncalc = 0;             /* when unit==L_CALC: number of terms */
  CalcTerm terms[8];             /* flat sum: sum(term.val * mul) px+percent mixed */
  uint8_t has_clamp = 0;         /* unit==L_CLAMP: base in terms[], bounds below */
  uint8_t mm_op = 0;             /* 1 = min(arg1,arg2), 2 = max(...) (args in nmin/nmax) */
  uint8_t nmin = 0, nmax = 0;    /* clamp bounds as flat term lists (value type) */
  CalcTerm terms_min[8];
  CalcTerm terms_max[8];
  bool is_auto() const { return unit == L_AUTO; }
  bool is_none() const { return unit == L_NORMAL; }
};

/* zero length (margins/paddings/borders default to 0, not auto) */
static inline Length length_zero() { Length L; L.unit = L_PX; L.val = 0; return L; }

/* resolved gradients */
struct GradStop { float pos = -1; Color c; };
struct GradSpec {
  int kind = 2;                  /* 2=linear, 3=radial, 4=conic */
  float angle = 180;             /* linear, css degrees (0 = to top) */
  float cx = 0.5f, cy = 0.5f;    /* radial center (fractions of box) */
  float radius = -1;             /* radial, px; -1 = farthest corner */
  std::vector<GradStop> stops;
};

struct Shadow { Color color; float dx = 0, dy = 0, blur = 0, spread = 0; bool inset = false; };

/* grid track: type + value; minmax keeps nested min/max */
enum TrackType : uint8_t { TR_AUTO = 0, TR_PX, TR_PCT, TR_FR, TR_MINMAX, TR_SUBGRID };
struct Track {
  TrackType type = TR_AUTO;
  float v = 0;                   /* px / pct / fr factor */
  std::shared_ptr<Track> mn;     /* minmax: owned (shared_ptr to deep-copyable) */
  std::shared_ptr<Track> mx;
  Track() {}
  Track(TrackType t) : type(t), v(t == TR_FR ? 1.f : 0.f) {}
};


enum NodeType : uint8_t { N_DOCUMENT = 0, N_ELEMENT, N_TEXT, N_COMMENT, N_DOCTYPE };
struct Attr { std::string name, value; };

struct ComputedStyle;
struct Box;
struct Node {
  NodeType type = N_ELEMENT;
  std::string tag;               /* lowercase element name ("" for non-elements) */
  std::string data;              /* text / comment payload */
  std::string ns;                /* "" html, "svg" */
  Node* parent = nullptr;
  std::vector<Node*> children;
  std::vector<Attr> attrs;
  ComputedStyle* cs = nullptr;   /* computed style (elements) */
  ComputedStyle* pseudo[2] = {nullptr, nullptr}; /* ::before, ::after */
  ComputedStyle* sel_style = nullptr;            /* ::selection */
  Box* box = nullptr;            /* generated box */
  bool needs_style = true;
  bool in_svg = false;           /* inside <svg> subtree */
  /* container-query size measured by the previous layout pass. Stored on the
   * node (not the computed style) so it survives a restyle and lets the next
   * cascade evaluate @container rules against a real size. */
  float cq_w = 0, cq_h = 0;

  const std::string* attr(const char* name) const {
    for (auto& a : attrs) if (a.name == name) return &a.value;
    return nullptr;
  }
  void set_attr(const std::string& n, const std::string& v) {
    for (auto& a : attrs) if (a.name == n) { a.value = v; return; }
    attrs.push_back(Attr{n, v});
  }
  void remove_attr(const std::string& n) {
    for (size_t i = 0; i < attrs.size(); i++) if (attrs[i].name == n) { attrs.erase(attrs.begin() + i); return; }
  }
  bool has_class(const char* c) const {
    const std::string* cl = attr("class");
    if (!cl) return false;
    size_t p = 0;
    while (p < cl->size()) {
      size_t e = cl->find(' ', p);
      if (e == std::string::npos) e = cl->size();
      if (e - p == strlen(c) && cl->compare(p, e - p, c) == 0) return true;
      p = e + 1;
    }
    return false;
  }
  /* concatenated text of descendant text nodes (select options, etc.) */
  std::string text_content() const {
    std::string out;
    std::function<void(const Node*)> walk = [&](const Node* m) {
      if (m->type == N_TEXT) out += m->data;
      for (const Node* k : m->children) walk(k);
    };
    walk(this);
    return out;
  }
  int child_index() const {
    if (!parent) return 0;
    for (size_t i = 0; i < parent->children.size(); i++) if (parent->children[i] == this) return (int)i;
    return -1;
  }
};

/* hovered element (for :hover matching); owned/set by square_platform */
extern Node* g_hover_node;
extern Node* g_focus_node; /* last clicked focusable element (:focus) */


struct AttrSel { std::string name, val; char op = 0; /* 0 exists, '=', '~', '|', '^', '$', '*' */ };
struct SelPart {
  std::string tag;                       /* "" or "*" = any */
  std::vector<std::string> ids, classes;
  std::vector<AttrSel> attrs;
  std::vector<std::string> pseudo_classes; /* hover, focus, first-child, nth-child(2n+1), not(<simple>), root, ... */
  std::string pseudo_element;              /* "", "before", "after" */
  uint8_t combinator = 0;                  /* combinator LEFT of this part: 0=none/descendant,1=child,2=adjacent,3=sibling */
};
struct Selector {
  std::vector<SelPart> parts;              /* document order, leftmost first */
  uint16_t specificity = 0;                /* (ids<<8)|(classes)<<4|tags roughly */
  bool valid = true;
};

struct Declaration { std::string prop, value; bool important = false; };

struct FontFaceSrc { std::string url, format; };
struct FontFaceRule { std::string family; int weight = 400; bool italic = false; std::vector<FontFaceSrc> srcs; };

struct MediaQuery {
  float minw = -1, maxw = -1, minh = -1, maxh = -1;
  bool negative = false;
  /* non-numeric features: name:value pairs evaluated against the environment */
  std::vector<std::pair<std::string, std::string>> features;
  std::vector<std::string> bool_features; /* bare (feature) names, e.g. (hover) */
  bool eval(int vw, int vh) const {
    bool ok = true;
    if (minw >= 0) ok = ok && vw >= minw;
    if (maxw >= 0) ok = ok && vw <= maxw;
    if (minh >= 0) ok = ok && vh >= minh;
    if (maxh >= 0) ok = ok && vh <= maxh;
    for (auto& f : features) {
      const std::string& n = f.first;
      const std::string& v = f.second;
      bool m = false;
      if (n == "prefers-color-scheme") {
        const char* sch = getenv("SQRL_COLOR_SCHEME");
        std::string cur = sch ? sch : "light";
        m = v == cur;
      } else if (n == "prefers-reduced-motion") {
        const char* rm = getenv("SQRL_REDUCED_MOTION");
        m = v == (rm && *rm ? "reduce" : "no-preference");
      } else if (n == "hover") {
        m = v == "hover"; /* pointer-driven desktop UI */
      } else if (n == "pointer") {
        m = v == "fine";
      } else if (n == "orientation") {
        m = v == "landscape" ? vw >= vh : vw < vh;
      } else if (n == "resolution" || n == "grid") {
        m = true;
      }
      ok = ok && m;
    }
    for (auto& n : bool_features) {
      /* bare (feature) = true when the capability exists */
      bool m = n == "hover" || n == "pointer" || n == "grid";
      ok = ok && m;
    }
    return negative ? !ok : ok;
  }
};

struct Rule {
  std::vector<Selector> sels;
  std::vector<Declaration> decls;
  bool media_ok = true;
  int origin = 1;                /* 0 = user-agent, 1 = author */
  int order = 0;                 /* document order for tie-breaks */
  bool starting = false;         /* @starting-style rule */
  /* @container <name>? (<features>), when non-empty, the rule applies only
   * to elements whose nearest containing ancestor (container-type != none)
   * satisfies the size conditions. name_filter empty = "any container". */
  std::shared_ptr<MediaQuery> container_query;
  std::string container_name_filter;  /* empty = match any named container */
};

/* scrollbar appearance (scrollbar pseudo-elements / scrollbar-width / scrollbar-color) */
struct ScrollbarStyle {
  float width = 14;                    /* px; 0 = hidden */
  Color track{255, 241, 241, 241};     /* field order: a,r,g,b */
  Color thumb{255, 193, 193, 193};
  Color thumb_hover{0, 0, 0, 0};       /* a==0 = not set (use thumb) */
  float radius = 0;
  float thumb_border = 0;
  Color thumb_border_color{0, 0, 0, 0};
};

struct KeyframesRule {
  std::string name;
  std::vector<std::pair<float, std::vector<Declaration>>> steps; /* pct 0..100 */
};

struct StyleSheet {
  std::vector<Rule> rules;
  std::vector<FontFaceRule> fontfaces;
  std::vector<std::string> imports;   /* @import urls to fetch */
  ScrollbarStyle sbstyle;             /* last scrollbar declaration wins */
  std::vector<KeyframesRule> keyframes;
  bool has_animations = false;
  /* View Transitions API: ::view-transition, ::view-transition-group(name),
   * ::view-transition-image-pair(name), ::view-transition-old(name),
   * ::view-transition-new(name). These are document-level pseudo-element
   * rules; we collect them by name so the transition animation step can
   * read each pair's overriding style. Empty key = the bare ::view-transition
   * root pseudo (applies to all). */
  struct VTRule {
    std::string kind;      /* "" = root, "group", "image-pair", "old", "new" */
    std::string name;      /* view-transition-name; empty = "*" (matches all) */
    std::vector<Declaration> decls;
  };
  std::vector<VTRule> view_transition_rules;
};

/* custom properties held per node */
typedef std::unordered_map<std::string, std::string> CustomProps;

/* parsed document (square_content.cpp) */
struct Document {
  uint64_t font_scope_id = 0;
  bool starting_done = false;
  bool starting_done2 = false;
  Node* root = nullptr;               /* N_DOCUMENT */
  Node* html = nullptr;               /* <html> element */
  Node* head = nullptr;
  Node* body = nullptr;
  StyleSheet sheet;                   /* UA + author rules combined */
  std::string title;
  std::string base_url;               /* base for url resolution */
  float root_font_size = 16;          /* rem basis */
  CustomProps root_vars;              /* :root custom properties */
  ~Document();
};


enum Display : uint8_t {
  D_NONE = 0, D_BLOCK, D_INLINE, D_INLINE_BLOCK, D_FLEX, D_INLINE_FLEX,
  D_GRID, D_INLINE_GRID, D_TABLE, D_TABLE_ROW, D_TABLE_CELL, D_LIST_ITEM,
  D_INLINE_FLEX_BOX /*internal*/, D_TEXT,
  D_TABLE_ROW_GROUP, D_INLINE_TABLE
};
enum PosKind : uint8_t { P_STATIC = 0, P_RELATIVE, P_ABSOLUTE, P_FIXED, P_STICKY };
enum Overflow : uint8_t { O_VISIBLE = 0, O_HIDDEN, O_SCROLL, O_AUTO, O_CLIP };
enum BgKind : uint8_t { BG_NONE = 0, BG_URL, BG_LINEAR, BG_RADIAL };
enum ObjectFit : uint8_t { FIT_FILL = 0, FIT_COVER, FIT_CONTAIN, FIT_NONE };
enum FlexDir : uint8_t { FD_ROW = 0, FD_ROW_REV, FD_COL, FD_COL_REV };
enum FlexWrap : uint8_t { FW_NOWRAP = 0, FW_WRAP, FW_WRAP_REV };
enum Justify : uint8_t { J_START = 0, J_END, J_CENTER, J_BETWEEN, J_AROUND, J_EVENLY };
enum Align : uint8_t { A_STRETCH = 0, A_START, A_END, A_CENTER, A_BASELINE };
enum TextAlign : uint8_t { TA_START = 0, TA_CENTER, TA_END, TA_JUSTIFY };
enum TextTransform : uint8_t { TT_NONE = 0, TT_UPPER, TT_LOWER, TT_CAP };
enum WhiteSpace : uint8_t { WS_NORMAL = 0, WS_NOWRAP, WS_PRE, WS_PRE_WRAP, WS_PRE_LINE };
enum VertAlign : uint8_t { VA_BASELINE = 0, VA_TOP, VA_MIDDLE, VA_BOTTOM, VA_LEN };

struct BgLayer {
  BgKind kind = BG_NONE;
  std::string url;                       /* raw url (resolved at layout) */
  int image_id = -1;                     /* decoded image handle (-1 none) */
  GradSpec grad;
  uint8_t size_kind = 0;                 /* 0 auto, 1 cover, 2 contain, 3 lengths */
  Length size_w, size_h;
  Length pos_x, pos_y;                   /* offsets (px or %) */
  bool pos_pct_x = true, pos_pct_y = true;
  bool repeat = true;
  bool repeat_x = true;                  /* repeat-x: tile horizontally only */
  bool repeat_y = true;                  /* repeat-y: tile vertically only */
};

/* CSS filter() chain (filter / backdrop-filter) */
struct FilterSpec {
  float brightness = 1, contrast = 1, saturate = 1;
  float grayscale = 0, sepia = 0, invert = 0;
  float opacity = 1, hue_rotate = 0;
  bool active() const {
    return brightness != 1 || contrast != 1 || saturate != 1 || grayscale > 0 ||
           sepia > 0 || invert > 0 || opacity < 1 || hue_rotate != 0;
  }
};

struct ComputedStyle {
  /* boxes */
  Display display = D_INLINE;
  PosKind position = P_STATIC;
  bool box_border = false;               /* box-sizing: border-box */
  bool z_auto = true; int z_index = 0;
  Length top, right, bottom, left;
  Length width, height, min_w, max_w, min_h, max_h;
  uint8_t width_content_mode = 0;        /* 0 normal, 1 max-content/fit-content, 2 min-content */
  Length margin[4] = {length_zero(), length_zero(), length_zero(), length_zero()};          /* css order: top right bottom left */
  Length padding[4] = {length_zero(), length_zero(), length_zero(), length_zero()};
  Length border_width[4] = {length_zero(), length_zero(), length_zero(), length_zero()};
  uint8_t border_style[4] = {0, 0, 0, 0};/* 0 none, 1 solid, 2 dashed, 3 dotted */
  Color border_color[4];
  Length radius[4];                      /* tl tr br bl */
  /* background */
  Color bg_color{0, 0, 0, 0};            /* transparent (field order: a,r,g,b) */
  std::vector<BgLayer> bgs;
  /* font/text (inherited) */
  Color color{255, 0, 0, 0};
  std::vector<std::string> font_family;
  float font_size = 16;
  int font_weight = 400;
  bool italic = false;
  bool lh_normal = true;
  float line_height_mul = 1.2f;          /* unitless multiple */
  Length line_height;                    /* px / pct of font size */
  float letter_spacing = 0;
  float word_spacing = 0;
  TextAlign text_align = TA_START;
  TextTransform text_transform = TT_NONE;
  WhiteSpace white_space = WS_NORMAL;
  uint8_t deco = 0;                      /* bit1 underline, bit2 line-through */
  VertAlign vert_align = VA_BASELINE;
  Length vert_len;
  /* flex */
  FlexDir flex_dir = FD_ROW;
  FlexWrap flex_wrap = FW_NOWRAP;
  Justify justify = J_START;
  Align align = A_STRETCH;
  Align justify_items = A_STRETCH; /* grid inline-axis item alignment */
  Align align_self = A_STRETCH; bool align_self_auto = true;
  uint8_t align_content = 0;             /* 0 stretch, 1 start, 2 center, 3 end, 4 between */
  Length gap_row, gap_col;
  float flex_grow = 0, flex_shrink = 1;
  Length flex_basis;                     /* auto default */
  int order = 0;
  /* grid */
  std::vector<Track> grid_cols, grid_rows;
  std::vector<Track> grid_auto_template;         /* repeat(auto-fit|fill, T) */
  uint8_t grid_auto_mode = 0;                    /* 0 off, 1 auto-fit, 2 auto-fill */
  int grid_col_span = 1, grid_row_span = 1;
  /* explicit grid lines (1-based; 0 = auto, negative counts from the end) */
  int grid_col_start = 0, grid_col_end = 0;
  int grid_row_start = 0, grid_row_end = 0;
  /* misc */
  Overflow overflow_x = O_VISIBLE, overflow_y = O_VISIBLE;
  float opacity = 1;
  std::vector<Shadow> shadows;
  std::vector<Shadow> text_shadows;
  bool has_transform = false;
  float mat[6] = {1, 0, 0, 1, 0, 0};     /* a b c d e f */
  float mat4[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}; /* row-major, column-vector */
  bool has_3d = false;                   /* transform uses 3D functions */
  Length tx_ox, tx_oy;                   /* transform-origin, default 50% 50% */
  ObjectFit object_fit = FIT_FILL;
  std::string cursor = "auto";
  float aspect_ratio = 0;                /* width/height, 0 = none */
  float blur_px = 0;
  float backdrop_blur_px = 0;
  FilterSpec filter, backdrop_filter;
  std::string content;                   /* pseudo-elements */
  bool content_set = false;
  /* content(): 0 string, 1 attr(name), 2 counter(name[, style]), 3 counters(name, sep) */
  int content_kind = 0;
  std::string content_name;              /* attr name / counter name */
  std::string content_sep;               /* counters separator */
  /* counters */
  std::vector<std::pair<std::string, float>> counter_reset;
  std::vector<std::string> counter_increment;
  /* animation (subset: name/duration/delay/timing/iterations) */
  std::string anim_name;
  std::string anim_timing = "linear";
  bool anim_tx = false;          /* animated transform: translateX(pct% of width) */
  float anim_tx_pct = 0;
  float anim_duration = 0, anim_delay = 0;
  bool anim_infinite = false;
  int anim_iterations = 1;
  uint8_t list_style = 0;                /* 0 none, 1 marker shown */
  /* marker kind: 1 disc, 2 circle, 3 square, 4 decimal, 5 lower-alpha,
   * 6 upper-alpha, 7 lower-roman, 8 upper-roman */
  uint8_t list_kind = 1;
  bool visibility_hidden = false;        /* visibility: hidden (subtree skipped) */
  /* tables */
  bool border_collapse = false;          /* border-collapse: collapse */
  /* block flow */
  uint8_t snap_type = 0;                 /* scroll-snap-type: 1 = proximity-ish snap on */
  uint8_t snap_align = 0;                /* scroll-snap-align: 1 start, 2 center, 3 end */
  uint8_t clear = 0;                     /* 0 none, 1 left, 2 right, 3 both */
  /* CSS multicol */
  int column_count = 0;                  /* 0 = auto (no columns) */
  Length column_width;                   /* preferred column width (auto = unset) */
  Length column_gap;                     /* length; normal = 1em */
  uint8_t column_rule_style = 0;         /* 0 none, else like border styles */
  float column_rule_w = 1;
  Color column_rule_color{255, 28, 34, 48}; /* currentColor-ish default */
  bool column_rule_color_set = false;
  uint8_t css_float = 0;                 /* 0 none, 1 left, 2 right */
  /* transitions (subset: opacity / color / background-color / transform) */
  uint8_t trans_props = 0;               /* bit1 opacity, bit2 color, bit4 bg-color, bit8 transform */
  float trans_dur = 0;                   /* seconds */
  float trans_delay = 0;                 /* seconds */
  std::string trans_timing = "ease";
  /* full transition definitions: one per transition-property entry */
  struct TransDef {
    std::string prop;                    /* property name or "all" */
    float dur = 0, delay = 0;            /* seconds */
    std::string timing = "ease";
  };
  std::vector<TransDef> trans_list;
  /* CSS Containment Module Level 1/2/3:
   *   contain: <bitmask>  1=size 2=layout 4=paint 8=style 16=inline-size
   *                        32=block-size 64=strict(=layout+paint+style) 128=content(=layout+paint+style+size)
   *   content-visibility: 0=visible 1=auto 2=hidden
   *   contain-intrinsic-size: <w>px <h>px (or "auto <w> <h>"); used as the
   *     placeholder size when content-visibility:hidden or auto (off-screen)
   *     skips the subtree's layout. */
  uint16_t contain_flags = 0;
  uint8_t content_visibility = 0;          /* 0 visible, 1 auto, 2 hidden */
  bool contain_intrinsic_set = false;
  float contain_intrinsic_w = 0;
  float contain_intrinsic_h = 0;
  /* container queries: container-type, container-name, and the resolved
   * container size (filled in by layout). container-type bitmask:
   *   0=none  1=inline-size  2=block-size  3=size  4=inline-block-size */
  uint8_t container_type = 0;
  std::string container_name;              /* empty = "normal" (matches any name) */
  float container_w = 0, container_h = 0;  /* populated by layout pass */
  /* view transitions: view-transition-name (empty = none). */
  std::string view_transition_name;
  /* anchor positioning: name (anchor-name), the anchor this element is
   * positioned relative to (position-anchor), and the four resolved insets
   * produced by anchor() functions inside top/right/bottom/left. */
  std::string anchor_name;
  std::string position_anchor;
  /* per-side anchor spec: when anchor_active[side] is true, the value of
   *   top/right/bottom/left
   * is the anchor() function result. anchor_edge[side] selects which edge of
   * the anchor to align to: 0=top,1=right,2=bottom,3=left,4=center-x,5=center-y,
   * 6=start,7=end,8=percentage (with anchor_pct[side] giving the % offset). */
  bool anchor_active[4] = {false, false, false, false};
  uint8_t anchor_edge[4] = {0, 0, 0, 0};
  float anchor_pct[4] = {0, 0, 0, 0};
  /* the resolved px value, computed by layout after the anchor's box is laid
   * out. layout reads anchor_active and overrides the inset with this. */
  float anchor_resolved[4] = {0, 0, 0, 0};
  bool anchor_resolved_ok[4] = {false, false, false, false};
  /* scroll-driven animations: 0=none, 1=scroll(nearest), 2=scroll(root),
   * 3=view(nearest), 4=view(root); stored on the animation timeline source
   * element (the scroll container for scroll(), or the animated element for
   * view()). */
  uint8_t anim_timeline_kind = 0;
  /* resolution context */
  bool pseudo_before = false, pseudo_after = false;
};

/* custom properties held per node */
typedef std::unordered_map<std::string, std::string> CustomProps;


struct GlyphPos { uint32_t gi; float x; void* font = nullptr; /* set when a fallback font supplied the glyph */ };

struct TextRun {
  std::string text;                      /* already transformed (upper/lower) */
  size_t src_off = 0;
  void* font = nullptr;                  /* gfx FontHandle */
  float size = 16, spacing = 0, wspace = 0;
  Color color{255, 0, 0, 0};
  float x = 0, y = 0;                    /* x = left, y = BASELINE (page coords) */
  float width = 0;
  float alpha = 1;
  uint8_t deco = 0;                      /* bit1 underline, bit2 line-through */
};

struct InlineFrag {
  enum Kind : uint8_t { F_TEXT = 0, F_BOX, F_REPLACED_IMG, F_REPLACED_SVG, F_BR } kind = F_TEXT;
  Node* node = nullptr;                  /* source node (text node / inline el / img) */
  Box* box = nullptr;                    /* box for F_BOX / replaced */
  TextRun run;                           /* F_TEXT */
  Rect rect;                             /* border-box rect for F_BOX / replaced / br marker */
  float baseline = 0;                    /* baseline offset from frag top (box/replaced) */
  float ascent = 0, descent = 0;         /* for line box math */
  float rise = 0;                        /* vertical-align offset applied */
  float alpha = 1;
};

struct Box {
  Node* node = nullptr;
  ComputedStyle* cs = nullptr;
  Box* parent = nullptr;
  std::vector<Box*> kids;                /* in-flow children (block/flex/grid) */
  std::vector<Box*> out_of_flow;         /* absolutely/fixed positioned children */
  std::vector<InlineFrag> frags;         /* inline content (block containers) */
  /* geometry: border box in page coordinates */
  float x = 0, y = 0, w = 0, h = 0;
  float cw = 0, ch = 0;                  /* content box size */
  float pad_t = 0, pad_r = 0, pad_b = 0, pad_l = 0;
  float bor_t = 0, bor_r = 0, bor_b = 0, bor_l = 0;
  float mar_t = 0, mar_r = 0, mar_b = 0, mar_l = 0;
  /* inline layout info */
  float ch_definite = 0;                 /* definite content height if height set, else 0 */
  float strut_ascent = 0, strut_descent = 0;
  float last_line_baseline = 0;          /* offset from box top to last line baseline */
  bool has_in_flow_abs_child = false;
  /* paint state */
  float eff_opacity = 1;
  int stack_order = 0;                   /* resolved paint order index */
  Rect abs_clip_rect;                    /* for fixed elements etc. */
  /* grid placement */
  int grid_col = 0, grid_row = 0;
  /* multicol info for rule painting */
  struct {
    int count = 0;
    float gap = 0, content_h = 0;
  } col_info;
  /* marker for list items */
  std::string marker_text;
  float marker_w = 0;
  uint8_t marker_kind = 0;   /* shape bullet kinds 1-3; 0 = text marker */
  int marker_num = 0;
  /* transform pivot */
  float pivot_x() const { return w / 2; }
  float pivot_y() const { return h / 2; }
};

/* resolved image entry (gfx owns pixel store) */
struct ImageInfo {
  int w = 0, h = 0;
  int gfx_id = -1;                       /* handle inside gfx image cache */
  bool decoded = false;
  bool failed = false;
  std::string url;
};


struct HttpHeader { std::string name, value; };

struct HttpResult {
  bool ok = false;                       /* transport-level success */
  int status = 0;
  bool http11 = false;                   /* peer replied HTTP/1.1 (keep-alive default) */
  std::vector<HttpHeader> headers;
  std::vector<uint8_t> body;             /* decoded (gunzipped) body */
  std::string final_url;
  std::string err;
  std::string header(const char* name) const {
    for (auto& h : headers)
      if (strcasecmp_h(h.name, name)) return h.value;
    return "";
  }
  static bool strcasecmp_h(const std::string& a, const char* b) {
    size_t i = 0;
    if (a.size() != strlen(b)) return false;
    for (char ca : a) { if (tolower((unsigned char)ca) != tolower((unsigned char)b[i++])) return false; }
    return true;
  }
};

struct CookieJar {
  struct Cookie {
    std::string host, name, value;
    bool secure = false;    /* only sent over https */
    bool http_only = false; /* hidden from document.cookie */
  };
  std::vector<Cookie> cookies;
  /* from_js: document.cookie writes cannot touch an HttpOnly cookie */
  void store(const std::string& host, const std::string& set_cookie_value, bool from_js = false);
  /* Host-only jar: no Domain attribute support, so the match is exact.
   * secure cookies are skipped on plain http; http_only are hidden from JS. */
  std::string get(const std::string& host, bool https, bool for_js) const;
 private:
  mutable std::mutex mtx;
};

/* implemented in square_net.cpp */
HttpResult net_http_get(const std::string& url, const std::vector<HttpHeader>& extra_headers,
                        const std::string& method, int timeout_ms, CookieJar* jar,
                        const std::atomic<bool>* cancel, bool block_private_addrs = false,
                        const std::atomic<bool>* cancel2 = nullptr);
void net_init();
void engine_log(int level, const char* fmt, ...);
std::string url_resolve(const std::string& base, const std::string& rel);
bool url_split(const std::string& url, std::string* scheme, std::string* host,
               std::string* port, std::string* path_query);
bool gzip_inflate(const uint8_t* in, size_t n, std::vector<uint8_t>* out);
bool brotli_decompress(const uint8_t* in, size_t n, std::vector<uint8_t>* out);
std::string base64_decode(const std::string& in);
bool data_url_parse(const std::string& url, std::string* mime, std::vector<uint8_t>* bytes);

class ThreadPool {
 public:
  explicit ThreadPool(int n_threads);
  ~ThreadPool();
  void submit(std::function<void()> f);
  /* queue ahead of normal jobs (styles/fonts/iframes/scripts should not
   * wait behind a backlog of image fetches) */
  void submit_priority(std::function<void()> f);
  void wait_idle();
  void drain();                          /* drop pending jobs (shutdown) */
  int  thread_count() const;
 private:
  struct Impl;
  Impl* impl_;
};


struct Surface {
  int w = 0, h = 0, stride = 0;          /* stride in bytes */
  uint8_t* pix = nullptr;
  bool own = false;
  class RendererBackend* renderer = nullptr; /* paint backend; CPU by default */
  bool hybrid_gpu_active = false;
  bool hybrid_cpu_synced = false;
  bool has_document_frame = false;
  const Document* document_frame_doc = nullptr;
  Surface() {}
  Surface(int ww, int hh) { alloc(ww, hh); }
  ~Surface() { free_pix(); }
  /* owning pixel store: no copies (prevents double-free / leaks) */
  Surface(const Surface&) = delete;
  Surface& operator=(const Surface&) = delete;
  void alloc(int ww, int hh);
  void free_pix();
  uint32_t* row32(int y) const {
    if (!pix || y < 0 || y >= h || w <= 0 || stride < w * 4) return nullptr;
    return (uint32_t*)(pix + (size_t)y * (size_t)stride);
  }
};

/* Font family names are untrusted CSS input. Keep a hard ceiling so a
 * malformed value cannot turn into a huge allocation during style/layout. */
constexpr size_t kMaxFontFamilyName = 256;

/* font request to cached handle. families in preference order ("Inter", "sans-serif"...) */
uint64_t font_new_scope();
void* font_resolve(const std::vector<std::string>& families, int weight, bool italic,
                   float size_px, uint64_t scope_id);
void font_register_webface(const std::string& family, int weight, bool italic,
                           std::vector<uint8_t> data, uint64_t scope_id);
void font_clear_webfaces(uint64_t scope_id);
/* logical -> visual reordering for bidi text (simple UAX#9 approximation:
 * reverse RTL+neutral runs as a whole, keep embedded LTR runs readable).
 * Arabic contextual shaping itself is done by HarfBuzz in font_shape(). */
std::string bidi_visual_reorder(const std::string& text);
float font_measure_text(void* font, const char* utf8, float letter_spacing, float word_spacing = 0);
float font_shape(void* font, const char* utf8, float letter_spacing, std::vector<GlyphPos>* out,
               float word_spacing = 0);
float font_ascent(void* font);
float font_descent(void* font);         /* positive value */

/* image cache */
int  image_add_rgba(int w, int h, std::vector<uint8_t> rgba); /* returns gfx id */
bool image_decode(const std::vector<uint8_t>& bytes, int* out_gfx_id, int* out_w, int* out_h);
/* Copy the pixels of a decoded image back out as RGBA bytes (used by the
 * favicon API, which keeps its own copy and frees the cache entry). */
bool image_get_pixels(int gfx_id, int* out_w, int* out_h, std::vector<uint8_t>* out_rgba);
void image_cache_clear();
void image_cache_remove(int gfx_id);

/* drawing primitives, all coordinates in surface space, already clipped rects are
 * passed via `clip` (axis-aligned, may be nullptr) and optional rounded clip `rc`. */
void gfx_ring_rect(Surface& s, const Rect& r, const float radius[4], const float bwd[4],
                   Color c, const Rect* clip, const RoundedClip* rc);
void gfx_prepare_cpu(Surface& s);
void gfx_fill_rect(Surface& s, const Rect& r, Color c, const float radius[4],
                   const Rect* clip, const RoundedClip* rc);
void gfx_fill_gradient(Surface& s, const Rect& r, const GradSpec& g,
                       const Rect* clip, const RoundedClip* rc);
void gfx_draw_image(Surface& s, int gfx_id, const Rect& dst, const Rect* src_crop,
                    uint8_t fit, const Rect* clip, const RoundedClip* rc,
                    float alpha);
void gfx_draw_shadow(Surface& s, const Rect& r, const float radius[4], const Shadow& sh,
                     const Rect* clip);
void gfx_draw_glyphs(Surface& s, void* font, float x, float y_baseline,
                     const std::vector<GlyphPos>& glyphs, Color color, float alpha,
                     const Rect* clip);
/* path: svg-flattened polyline/polygon/curve commands.
 * cmds: 0 = move, 1 = line, 2 = close. pts flat x,y pairs (post-transform). */
struct PathData {
  std::vector<float> pts;
  std::vector<uint8_t> cmds;
  Color fill{0, 0, 0, 0};                /* a==0 to no fill */
  Color stroke{0, 0, 0, 0};              /* a==0 to no stroke */
  float stroke_w = 1;
  uint8_t fill_rule = 0;                 /* 0 nonzero, 1 evenodd */
};
void gfx_draw_path(Surface& s, const PathData& p, const Rect* clip);

/* composite a full surface with alpha (+ optional 2x3 matrix applied to src) */
void gfx_blit(Surface& dst, const Surface& src, float alpha, const Rect* clip,
              const RoundedClip* rc);
/* composite with affine transform (a,b,c,d,e,f) around pivot (px,py) */
void gfx_blit_matrix(Surface& dst, const Surface& src, const float mat[6],
                     float pivot_x, float pivot_y, float alpha, const Rect* clip);
/* iframe nested-document cache: fetched HTML is parsed, laid out at the box
 * size and rasterized once, then blitted like an image */
struct IframeData {
  std::string html;
  Document* doc = nullptr;
  Box* root = nullptr;
  Surface frame;
  int frame_w = 0, frame_h = 0;
};
void iframe_cache_put(const std::string& url, std::string html);
IframeData* iframe_cache_get(const std::string& url);
/* lay out + rasterize a cached iframe's nested document at the given box size */
Surface* iframe_render(const std::string& url, int w, int h);

/* apply a filter() chain (brightness/contrast/...) to a region in place */
void gfx_apply_filter(Surface& s, const Rect& r, const FilterSpec& fx);
/* box-blur a rectangular region of a surface in place (for backdrop-filter) */
void gfx_blur_region(Surface& s, const Rect& r, float radius);

/* svg renderer: takes a serialized <svg> document (utf8), renders into a fresh
 * Surface sized ceil(w x h) css-px * zoom. Returns nullptr on failure.
 * current_color resolves `currentColor`. */
Surface* svg_render(const std::string& svg_text, float w, float h, Color current_color,
                    float zoom);

/* png writer (bgra input) */
bool gfx_write_png(const char* path, const uint8_t* bgra, int w, int h, int stride);

/* log helper used by all modules (set by platform) */
void engine_log(int level, const char* fmt, ...);

/* text selection state (byte offset into a text node's data) */
struct TextSelection {
  Node* anchor = nullptr;
  int anchor_off = 0;
  Node* focus = nullptr;
  int focus_off = 0;
};

/* GPU renderer configuration (see square_renderer.h for full docs). */
struct RendererConfig {
  bool prefer_gpu = true;   /* GPU (DX11/OpenGL) is the default; CPU is last resort */
  bool force_cpu = false;
  bool prefer_gl = false;   /* try OpenGL before DX11 on Windows */
  bool allow_gl_fallback = true;
  int max_texture_size = 4096;
  int max_layer_size = 2048;
  size_t per_tab_budget_bytes = 0;
  size_t browser_budget_bytes = 0;
};

/* Backend capabilities reported after initialize(). */
struct RendererCapabilities {
  bool gpu_available = false;
  bool texture_upload = false;
  bool readback = false;
  int max_texture_size = 0;
  int max_layer_size = 0;
  const char* backend_name = "cpu";
};

/* Internal page-paint boundary. Layout and paint ordering stay in the engine;
 * a backend owns rasterization of a complete document frame. The CPU backend
 * remains the reference implementation and is used by headless rendering. */
struct ImageCacheView;
class RendererBackend {
 public:
  virtual ~RendererBackend() = default;
  virtual const char* name() const = 0;
  virtual void paint_document(Document* doc, Box* root, Surface* surface,
                              ImageCacheView* images, float scroll_y,
                              const TextSelection* selection, const Rect* clip) = 0;
  /* GPU resource setup for the given surface size. Return false on failure. */
  virtual bool initialize(Surface* surface, const RendererConfig& cfg) { return true; }
  virtual void shutdown() {}
  virtual bool resize(Surface* surface, int w, int h) { return true; }
  virtual bool healthy() { return true; }
  virtual RendererCapabilities capabilities() const {
    RendererCapabilities c; c.backend_name = name(); return c;
  }
  /* Phase 3 ordered primitive path. A frame starts from the prior CPU pixels;
   * CPU-only primitives call flush_to_cpu and permanently take over that
   * Surface for the rest of the frame. */
  virtual bool begin_hybrid_frame(Surface*, Color) { return false; }
  virtual bool draw_fill_rect(Surface*, const Rect&, Color, const float[4],
                              const Rect*, const RoundedClip*, float) { return false; }
  virtual bool draw_ring_rect(Surface*, const Rect&, const float[4], const float[4],
                              Color, const Rect*, const RoundedClip*, float) { return false; }
  virtual bool draw_surface(Surface*, const Surface*, float, const Rect*, const RoundedClip*) { return false; }
  virtual bool draw_image_pixels(Surface*, int, int, const uint8_t*, const Rect&,
                                 const Rect&, const Rect*, float, bool = true) { return false; }
  virtual void flush_to_cpu(Surface*) {}
};
RendererBackend* cpu_renderer_backend();
RendererBackend* configured_renderer_backend();
#ifdef _WIN32
RendererBackend* dx11_renderer_backend();
#endif
RendererBackend* gl_renderer_backend();
RendererConfig renderer_config_from_env();
void renderer_gpu_budget_policy(size_t adapter_vram_bytes,
                                size_t* per_tab_bytes,
                                size_t* browser_bytes);

/* layout entry (square_layout_*.cpp) */
struct ImageCacheView {
  /* returns a COPY (the underlying map may rehash while pool threads decode) */
  virtual ImageInfo find(const std::string& url) = 0;
  virtual ~ImageCacheView() {}
};

struct LayoutCtx {
  Document* doc = nullptr;
  int vw = 1280, vh = 800;
  float rem = 16;
  ImageCacheView* images = nullptr;
  int warned = 0;
  int depth = 0; /* layout recursion depth guard */
  Box* root_box = nullptr;
  /* CSS counters (document-order state during flattening) */
  std::unordered_map<std::string, float> counters;
};

/* full layout pass: returns root box (caller frees via free_box_tree).
 * When resolve_containers is true, a second style+layout pass resolves
 * @container size queries against the sizes measured by the first pass. */
Box* layout_document(Document* doc, int vw, int vh, ImageCacheView* images,
                     bool resolve_containers = false);
float layout_page_height(Box* root);
void free_box_tree(Box* b);
void offset_box_recursive(Box* b, float dx, float dy);
/* paint whole document into surface; clip limits the repaint region
 * (used by blit-scroll: only the exposed strip is repainted) */
void paint_document(Document* doc, Box* root, Surface* s, ImageCacheView* images,
                    float scroll_y = 0, const TextSelection* sel = nullptr,
                    const Rect* clip = nullptr);
/* animation-only style update: re-evaluates keyframe values on the existing
 * computed styles WITHOUT the full selector cascade (cheap enough per frame) */
void style_reanimate(Document* doc, int vw, int vh);
/* scroll-driven animations: set the current scroll context before calling
 * style_reanimate(). scroll_y is the document scroll offset in CSS px,
 * page_h is the total laid-out page height, viewport_h is the visible area.
 * When set, elements whose animation-timeline is scroll() or view() will
 * derive their animation progress from scroll position instead of time. */
void style_set_scroll_anim_ctx(int scroll_y, int viewport_h, int page_h);
/* CSS transitions (square_style.cpp) */
void transitions_reset();
void transitions_forget(Document* doc);
void style_reset_global_state();
bool css_has_transitions();
/* a keyframe animation is still advancing (finite animations stop) */
bool css_has_animations();
bool css_starting_active();
/* scrollbar geometry shared by the painter and the drag API: returns the
 * effective scrollbar width (0 = hidden/not scrollable); fills thumb_y /
 * thumb_h (track coords, track spans 0..viewport_h) when the page scrolls */
float scrollbar_metrics(const Document* doc, float viewport_h, float page_h,
                        float scroll_y, float* thumb_y, float* thumb_h);
/* color parsing for the scrollbar rules (defined in square_style.cpp) */
bool parse_css_color(const std::string& raw, Color* out);
void paint_debug_counts(int* boxes, int* frags, int* imgs);


/* parse a full HTML document (utf8/latin bytes) */
Document* html_parse_document(const std::string& bytes);
/* parse an html fragment (innerHTML), returns detached nodes */
std::vector<Node*> html_parse_fragment(const std::string& html);
/* parse a css stylesheet; media evaluation against vw/vh */
void css_parse_stylesheet(const std::string& css, StyleSheet* out, int vw, int vh);
/* cascade: compute styles for the whole tree (clears old computed styles) */
void style_tree(Document* doc, int vw, int vh);
/* cascade recompute for one subtree (parent must already be styled) */
void style_subtree(Document* doc, Node* root, int vw, int vh);
/* restyle one element without recursing into children (incremental hover path) */
void style_node_single(Document* doc, Node* n, int vw, int vh);
/* serialize subtree back to html (innerHTML / svg export) */
std::string serialize_html(const Node* n);
/* free a detached node subtree */
void node_free(Node* n);
/* Drop :hover and :focus when they are inside a subtree that leaves the
 * document, before its memory is freed. */
void sqrl_forget_nodes(Node* removed);
/* selector matching used by JS querySelector */
bool selector_matches(const Node* el, const Selector& sel);
bool css_parse_selector_public(const char* text, Selector* out);

/* debug telemetry counters (active only when SQUARE_DEBUG is enabled) */
struct PerfCounters {
  std::atomic<uint64_t> frames{0};
  std::atomic<uint64_t> frame_us{0};
  std::atomic<uint64_t> frame_max_us{0};
  std::atomic<uint64_t> layout_us{0};
  std::atomic<uint64_t> paint_us{0};
  std::atomic<uint64_t> js_us{0};
  std::atomic<uint64_t> html_parse_us{0};
  std::atomic<uint64_t> css_parse_us{0};
  std::atomic<uint64_t> html_bytes{0};
  std::atomic<uint64_t> css_bytes{0};
  std::atomic<uint64_t> dom_nodes{0};
  std::atomic<uint64_t> dom_elements{0};
  std::atomic<uint64_t> nav_gen{0};
  std::atomic<uint64_t> nav_start_us{0};
  std::atomic<uint64_t> doc_loaded_us{0};
  std::atomic<uint64_t> parsed_us{0};
  std::atomic<uint64_t> styles_us{0};
  std::atomic<uint64_t> first_paint_us{0};
  std::atomic<uint64_t> dcl_us{0};
  std::atomic<uint64_t> load_us{0};
  std::atomic<uint64_t> ready_us{0};
};
extern PerfCounters g_perf;
bool perf_debug_enabled();
uint64_t perf_now_us();
void perf_note_nav_start();
void perf_milestone(std::atomic<uint64_t>& dst);

inline int& perf_layout_depth() { static thread_local int d = 0; return d; }
inline int& perf_paint_depth() { static thread_local int d = 0; return d; }
inline int& perf_js_depth() { static thread_local int d = 0; return d; }
inline int& perf_css_depth() { static thread_local int d = 0; return d; }
inline int& perf_html_depth() { static thread_local int d = 0; return d; }

struct PerfScope {
  std::atomic<uint64_t>* sum;
  std::atomic<uint64_t>* max;
  int* depth;
  uint64_t t0 = 0;
  bool track = false;
  bool outer = false;
  PerfScope(std::atomic<uint64_t>& s, int& d, std::atomic<uint64_t>* m = nullptr)
      : sum(&s), max(m), depth(&d) {
    if (perf_debug_enabled()) {
      track = true;
      outer = ((*depth)++ == 0);
      if (outer) t0 = perf_now_us();
    }
  }
  ~PerfScope() {
    if (!track) return;
    --(*depth);
    if (!outer) return;
    uint64_t dt = perf_now_us() - t0;
    sum->fetch_add(dt, std::memory_order_relaxed);
    if (max) {
      uint64_t cur = max->load(std::memory_order_relaxed);
      while (dt > cur && !max->compare_exchange_weak(cur, dt, std::memory_order_relaxed)) {}
    }
  }
  PerfScope(const PerfScope&) = delete;
  PerfScope& operator=(const PerfScope&) = delete;
};

inline void perf_add_bytes(std::atomic<uint64_t>& dst, size_t n) {
  if (perf_debug_enabled()) dst.fetch_add((uint64_t)n, std::memory_order_relaxed);
}

inline void perf_note_frame_us(uint64_t us) {
  if (g_perf.first_paint_us.load(std::memory_order_relaxed) == 0)
    perf_milestone(g_perf.first_paint_us);
  g_perf.frames.fetch_add(1, std::memory_order_relaxed);
  g_perf.frame_us.fetch_add(us, std::memory_order_relaxed);
  uint64_t cur = g_perf.frame_max_us.load(std::memory_order_relaxed);
  while (us > cur && !g_perf.frame_max_us.compare_exchange_weak(cur, us, std::memory_order_relaxed)) {}
}

struct PerfFrameTimer {
  uint64_t t0 = 0;
  bool armed = false;
  PerfFrameTimer() {
    if (perf_debug_enabled()) { t0 = perf_now_us(); armed = true; }
  }
  void commit() {
    if (!armed) return;
    armed = false;
    perf_note_frame_us(perf_now_us() - t0);
  }
  PerfFrameTimer(const PerfFrameTimer&) = delete;
  PerfFrameTimer& operator=(const PerfFrameTimer&) = delete;
};

} /* namespace sqrl */
