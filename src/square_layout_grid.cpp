/* Grid layout: track resolution (px/pct/fr/minmax/auto-fit), item, auto-placement, span handling and row sizing */
#include "square_layout_internal.h"

#include <algorithm>
#include <cctype>
#include <cmath>

namespace sqrl {

/* subgrid axis inheritance: when a grid item declares `grid-template-columns:
 * subgrid` (or rows: subgrid), its track list is a single TR_SUBGRID sentinel.
 * The actual track sizes are the parent grid's resolved track sizes for the
 * columns (or rows) spanned by the subgrid item. LayoutCtx carries an optional
 * pointer to that resolved parent track list plus the subgrid item's starting
 * track index so the child grid can copy them in.
 *
 * Since LayoutCtx is shared across the whole layout pass, we stash the parent
 * tracks on a small stack via a thread_local vector of "active subgrid
 * context" records. Each grid_layout_content call pushes/pops as it descends.
 */
struct SubgridCtx {
  const std::vector<float>* cols = nullptr;
  const std::vector<float>* rows = nullptr;
  int col_start = 0;
  int row_start = 0;
  float col_gap = 0;
  float row_gap = 0;
};
static thread_local std::vector<SubgridCtx> g_subgrid_stack;

float layout_grid_content(Box* b, Node* el, LayoutCtx& lc) {
  ComputedStyle* cs = b->cs;
  float avail_w = b->cw;
  /* Definite content height of this grid container, used to size `fr` rows and
   * to let percentage heights inside grid items resolve. */
  float cont_h = b->ch_definite;
  if (cs->height.unit != L_AUTO && cs->height.unit != L_NORMAL) {
    float basis = (b->parent && b->parent->ch_definite > 0) ? b->parent->ch_definite
                                                            : (float)lc.vh;
    cont_h = res_pct_h(cs->height, basis, cs->font_size, lc);
  }
  if (cs->max_h.unit != L_AUTO && cs->max_h.unit != L_NORMAL)
    cont_h = std::min(cont_h, res_l(cs->max_h, avail_w, cs->font_size, lc));
  if (cs->min_h.unit != L_AUTO && cs->min_h.unit != L_NORMAL)
    cont_h = std::max(cont_h, res_l(cs->min_h, avail_w, cs->font_size, lc));
  if (cont_h > 0 && b->ch_definite <= 0) b->ch_definite = cont_h;
  float row_gap = res_l(cs->gap_row, avail_w, cs->font_size, lc);
  std::vector<Track> cols = cs->grid_cols;
  /* subgrid column-axis: if the first declared track is TR_SUBGRID and we
   * have an active subgrid parent on the stack, replace `cols` with a flat
   * list of TR_PX tracks whose sizes are the parent's resolved column sizes
   * for the columns spanned by this box. We need the span count: read from
   * the box's own grid_col_span (set on the parent's item-placement loop). */
  bool col_subgrid = !cols.empty() && cols[0].type == TR_SUBGRID;
  bool row_subgrid = !cs->grid_rows.empty() && cs->grid_rows[0].type == TR_SUBGRID;
  if (col_subgrid && !g_subgrid_stack.empty()) {
    const auto& parent = g_subgrid_stack.back();
    if (parent.cols && parent.cols->size() > 0) {
      int span = std::max(1, cs->grid_col_span);
      int start = parent.col_start;
      if (start < 0) start = 0;
      cols.clear();
      for (int k = 0; k < span && start + k < (int)parent.cols->size(); k++) {
        Track t; t.type = TR_PX; t.v = (*parent.cols)[start + k];
        cols.push_back(t);
      }
    }
  }
  if (cs->grid_auto_mode && !cs->grid_auto_template.empty()) {
    /* repeat(auto-fit|auto-fill, T): repeat as many min-sized tracks as fit */
    float minw = 0;
    for (auto& t : cs->grid_auto_template)
      if (t.type == TR_MINMAX && t.mn && t.mn->type == TR_PX) minw = std::max(minw, t.mn->v);
      else if (t.type == TR_PX) minw = std::max(minw, t.v);
    float col_gap0 = res_l(cs->gap_col, avail_w, cs->font_size, lc);
    int nfit = minw > 0
                   ? (int)std::floor((avail_w + col_gap0) / (minw + col_gap0))
                   : 1;
    if (nfit < 1) nfit = 1;
    cols.assign(nfit, cs->grid_auto_template[0]);
  }
  if (cols.empty()) cols.push_back(Track(TR_FR));
  struct GridItem {
    Node* node = nullptr;
    Box* box = nullptr;
    std::vector<Node*> anon;      /* anonymous text group nodes */
    bool is_anon = false;
    int col = 0, row = 0, cs_span = 1, rs_span = 1;
    float w = 0, h = 0, xoff = 0;
  };
  std::vector<GridItem> items;
  std::vector<Node*> group;
  auto flush_group = [&]() {
    if (group.empty()) return;
    GridItem it;
    it.anon = group;
    it.is_anon = true;
    it.box = new_box(nullptr, b);
    it.box->cs = cs;
    b->kids.push_back(it.box);
    items.push_back(it);
    group.clear();
  };
  for (Node* c : el->children) {
    if (c->type == N_TEXT) {
      bool only_ws = true;
      for (char ch : c->data)
        if (!isspace((unsigned char)ch)) { only_ws = false; break; }
      if (only_ws && group.empty()) continue;
      group.push_back(c);
      continue;
    }
    if (c->type != N_ELEMENT || node_invisible(c->cs)) continue;
    if (c->cs->position == P_ABSOLUTE || c->cs->position == P_FIXED) continue;
    flush_group();
    GridItem it;
    it.node = c;
    it.box = new_box(c, b);
    b->kids.push_back(it.box);
    it.cs_span = std::max(1, c->cs->grid_col_span);
    it.rs_span = std::max(1, c->cs->grid_row_span);
    items.push_back(it);
  }
  flush_group();

  /* auto-fit: collapse tracks that hold no items (empty columns vanish) */
  if (cs->grid_auto_mode == 1 && (int)items.size() < (int)cols.size() && !items.empty()) {
    cols.resize(std::max<int>(1, (int)items.size()));
  }

  int ncols = (int)cols.size();
  auto line_to_col = [ncols](int line) -> int {
    if (line == 0) return -1;
    if (line > 0) return line - 1;
    int c = ncols + line; /* -1 = last line */
    return c < 0 ? 0 : (c >= ncols ? ncols - 1 : c);
  };
  auto line_to_row = [](int line) -> int {
    if (line == 0) return -1;
    if (line > 0) return line - 1;
    return 0; /* negative row lines need the final row count; clamp */
  };
  std::vector<std::vector<bool>> occ;
  auto ensure_rows = [&](int n) {
    while ((int)occ.size() < n) occ.emplace_back(ncols, false);
  };
  auto cell_free = [&](int r, int c, int rs, int cspan) {
    ensure_rows(r + rs);
    for (int rr = r; rr < r + rs; rr++)
      for (int cc = c; cc < c + cspan && cc < ncols; cc++)
        if (occ[rr][cc]) return false;
    return true;
  };
  auto mark_cells = [&](int r, int c, int rs, int cspan) {
    ensure_rows(r + rs);
    for (int rr = r; rr < r + rs; rr++)
      for (int cc = c; cc < c + cspan && cc < ncols; cc++) occ[rr][cc] = true;
  };
  /* pass 1: items with an explicit grid line (grid-area / grid-column / grid-row) */
  int max_row = 0;
  for (auto& it : items) {
    if (!it.node) continue;
    ComputedStyle* ics = it.node->cs;
    if (ics->grid_col_start == 0 && ics->grid_row_start == 0) continue;
    int c = line_to_col(ics->grid_col_start);
    int r = line_to_row(ics->grid_row_start);
    if (c < 0) c = 0;
    if (r < 0) r = 0;
    if (ics->grid_col_start > 0 && ics->grid_col_end > ics->grid_col_start)
      it.cs_span = std::max(1, ics->grid_col_end - ics->grid_col_start);
    if (ics->grid_row_start > 0 && ics->grid_row_end > ics->grid_row_start)
      it.rs_span = std::max(1, ics->grid_row_end - ics->grid_row_start);
    it.cs_span = std::min(it.cs_span, ncols);
    it.col = c;
    it.row = r;
    mark_cells(r, c, it.rs_span, it.cs_span);
    max_row = std::max(max_row, r + it.rs_span);
  }
  /* pass 2: auto-place the rest, skipping occupied cells */
  int cur_col = 0, cur_row = 0;
  for (auto& it : items) {
    if (it.node && (it.node->cs->grid_col_start != 0 || it.node->cs->grid_row_start != 0)) continue;
    it.cs_span = std::min(std::max(1, it.cs_span), ncols);
    while (true) {
      if (cur_col + it.cs_span > ncols) {
        cur_col = 0;
        cur_row++;
      }
      if (cell_free(cur_row, cur_col, it.rs_span, it.cs_span)) break;
      cur_col++;
    }
    it.col = cur_col;
    it.row = cur_row;
    mark_cells(cur_row, cur_col, it.rs_span, it.cs_span);
    max_row = std::max(max_row, cur_row + it.rs_span);
    cur_col += it.cs_span;
    if (cur_col >= ncols) {
      cur_col = 0;
      cur_row++;
    }
  }
  int nrows = std::max(max_row, (int)cs->grid_rows.size());
  if (nrows < 1) nrows = 1;
  /* column sizes (minmax(a,b) resolves by its max track; min clamped after) */
  std::vector<float> colw(ncols, 0);
  std::vector<float> col_min(ncols, 0);
  float fr_total = 0;
  for (int i = 0; i < ncols; i++) {
    Track t = cols[i];
    if (t.type == TR_MINMAX) {
      if (t.mn && t.mn->type == TR_PX) col_min[i] = t.mn->v;
      if (t.mx) t = *t.mx;
    }
    if (t.type == TR_PX) colw[i] = t.v;
    else if (t.type == TR_PCT) colw[i] = t.v * avail_w / 100.f;
    else if (t.type == TR_FR) fr_total += std::max(0.01f, t.v);
    else {
      float mx = 0;
      for (auto& it : items) {
        if (it.node && it.col <= i && i < it.col + it.cs_span)
          mx = std::max(mx, measure_max_content_width(it.node, lc));
      }
      colw[i] = mx;
    }
  }
  float col_gap = res_l(cs->gap_col, avail_w, cs->font_size, lc);
  float used_fixed = 0;
  for (int i = 0; i < ncols; i++) used_fixed += colw[i];
  used_fixed += col_gap * (float)std::max(0, ncols - 1);
  float rem_w = avail_w - used_fixed;
  if (fr_total > 0) {
    float frw = std::max(0.f, rem_w);
    for (int i = 0; i < ncols; i++) {
      Track t = cols[i];
      if (t.type == TR_MINMAX && t.mx) t = *t.mx;
      if (t.type == TR_FR) colw[i] = frw * t.v / fr_total;
    }
  }
  for (int i = 0; i < ncols; i++)
    if (col_min[i] > 0) colw[i] = std::max(colw[i], col_min[i]);
  /* layout items at column positions, measure row heights */
  std::vector<float> rowh(nrows, 0);
  std::vector<bool> row_def(nrows, false);
  float fr_rows = 0;
  for (int i = 0; i < nrows; i++) {
    Track t = i < (int)cs->grid_rows.size() ? cs->grid_rows[i] : Track(TR_AUTO);
    if (t.type == TR_MINMAX && t.mx) t = *t.mx;
    if (t.type == TR_PX) { rowh[i] = t.v; row_def[i] = true; }
    else if (t.type == TR_PCT) { rowh[i] = t.v * avail_w / 100.f; row_def[i] = true; }
    else if (t.type == TR_FR) fr_rows += std::max(0.01f, t.v);
  }
  if (cont_h > 0 && fr_rows > 0) {
    float used = row_gap * (float)std::max(0, nrows - 1);
    for (int i = 0; i < nrows; i++) if (row_def[i]) used += rowh[i];
    float rem = std::max(0.f, cont_h - used);
    for (int i = 0; i < nrows; i++) {
      Track t = i < (int)cs->grid_rows.size() ? cs->grid_rows[i] : Track(TR_AUTO);
      if (t.type == TR_MINMAX && t.mx) t = *t.mx;
      if (t.type == TR_FR) { rowh[i] = rem * t.v / fr_rows; row_def[i] = true; }
    }
  }
  for (auto& it : items) {
    float x0 = 0;
    for (int i = 0; i < it.col; i++) x0 += colw[i] + col_gap;
    float span_w = 0;
    for (int i = it.col; i < std::min(ncols, it.col + it.cs_span); i++) span_w += colw[i] + col_gap;
    span_w -= col_gap;
    span_w = std::max(0.f, span_w);
    if (it.node) {
      ComputedStyle* ics = it.node->cs;
      float item_w = span_w;
      if (cs->justify_items != A_STRETCH) {
        float mc = measure_max_content_width(it.node, lc);
        item_w = std::min(span_w, std::max(0.f, mc));
      }
      it.xoff = cs->justify_items == A_CENTER ? (span_w - item_w) / 2.f
               : cs->justify_items == A_END  ? (span_w - item_w)
                                            : 0.f;
      resolve_box_edges(it.box, ics, item_w, lc);
      it.box->w = item_w;
      it.box->cw = std::max(0.f, item_w - it.box->pad_l - it.box->pad_r - it.box->bor_l - it.box->bor_r);
      it.box->x = 0;
      it.box->y = 0;
      /* push subgrid context: a subgrid item will look at the top of the
       * stack to copy this grid's resolved column sizes for its spanned
       * columns. col_start is the item's starting column; the child's
       * grid_col_span is its parent-declared span (already on its cs). */
      SubgridCtx sg;
      sg.cols = &colw;
      sg.rows = &rowh;
      sg.col_start = it.col;
      sg.row_start = it.row;
      sg.col_gap = col_gap;
      sg.row_gap = row_gap;
      g_subgrid_stack.push_back(sg);
      float ch = layout_element(it.box, it.node, lc);
      g_subgrid_stack.pop_back();
      it.h = ch + it.box->pad_t + it.box->pad_b + it.box->bor_t + it.box->bor_b;
      it.w = item_w;
    } else if (it.is_anon) {
      std::vector<InlineItem> seq;
      flatten_nodes(it.anon, cs, &seq, lc, false);
      it.box->w = span_w;
      it.box->cw = span_w;
      float h = layout_inline_seq(it.box, seq, lc, 0, 0);
      it.h = h;
      it.w = span_w;
    }
    (void)x0;
    for (int rr = it.row; rr < std::min(nrows, it.row + it.rs_span); rr++) {
      if (row_def[rr]) continue; /* fixed / fr rows keep their resolved size */
      rowh[rr] = std::max(rowh[rr], it.h / (float)it.rs_span);
    }
  }
  /* place */
  float y = 0;
  float content_h = 0;
  for (int r = 0; r < nrows; r++) {
    for (auto& it : items) {
      if (it.row != r) continue;
      float x0 = 0;
      for (int i = 0; i < it.col; i++) x0 += colw[i] + col_gap;
      float span_w = 0;
      for (int i = it.col; i < std::min(ncols, it.col + it.cs_span); i++) span_w += colw[i] + col_gap;
      span_w -= col_gap;
      float fx = b->x + b->pad_l + b->bor_l + x0 + it.xoff;
      float fy = b->y + b->pad_t + b->bor_t + y;
      offset_box_recursive(it.box, fx - it.box->x, fy - it.box->y);
      it.box->w = it.w;
      it.box->h = it.h;
      if (it.node && it.node->cs->height.unit == L_AUTO) it.box->h = rowh[r];
      /* vertical alignment inside the cell (place-items / align-items) */
      if (it.h < rowh[r] && (cs->align == A_CENTER || cs->align == A_END)) {
        float dy2 = cs->align == A_CENTER ? (rowh[r] - it.h) / 2.f : (rowh[r] - it.h);
        for (auto* k : it.box->kids) offset_box_recursive(k, 0, dy2);
        for (auto& f : it.box->frags) {
          f.rect.y += dy2;
          if (f.kind == InlineFrag::F_TEXT) f.run.y += dy2;
        }
        it.box->last_line_baseline += dy2;
      }
    }
    y += rowh[r] + row_gap;
  }
  content_h = std::max(0.f, y - row_gap);
  b->last_line_baseline = b->y + b->pad_t + b->bor_t + content_h;
  return content_h;
}

} /* namespace sqrl */
