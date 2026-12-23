#include "square_gfx_internal.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unordered_map>
#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#include "../thirdparty/stb_truetype.h"
#include "../thirdparty/fonts_embed.h"
#include "../thirdparty/harfbuzz/src/hb.h"

namespace sqrl {

struct FontEntry {
  stbtt_fontinfo info;
  hb_font_t* hb_font = nullptr; /* HarfBuzz shaping handle over the same bytes */
  float size;
  float scale;
  float ascent, descent;   /* px, descent positive */
  int weight;
  bool italic;
  std::vector<uint8_t> data; /* owned font bytes (system fonts) */
};

/* HarfBuzz keeps the blob alive; the blob references bytes owned by the
 * FontEntry (or embedded static data), so no copy is made. Positions come
 * back in font units and are scaled by FontEntry::scale. */
static hb_font_t* make_hb_font(const unsigned char* data, size_t len) {
  if (!data || len == 0) return nullptr;
  unsigned blen = len > 0xFFFFFFFFu ? 0xFFFFFFFFu : (unsigned)len;
  hb_blob_t* blob = hb_blob_create((const char*)data, blen, HB_MEMORY_MODE_READONLY, nullptr, nullptr);
  if (!blob || blob == hb_blob_get_empty()) {
    if (blob) hb_blob_destroy(blob);
    return nullptr;
  }
  hb_face_t* face = hb_face_create(blob, 0);
  hb_blob_destroy(blob);
  if (!face || face == hb_face_get_empty()) {
    if (face) hb_face_destroy(face);
    return nullptr;
  }
  hb_font_t* font = hb_font_create(face);
  hb_face_destroy(face);
  if (!font || font == hb_font_get_empty()) {
    if (font) hb_font_destroy(font);
    return nullptr;
  }
  return font;
}
static std::deque<FontEntry*> g_fonts;
static std::mutex g_font_mtx;
static std::unordered_map<std::string, FontEntry*> g_font_cache;
static std::vector<std::string> g_system_font_files;
static bool g_system_scanned = false;

struct FontSource {
  const unsigned char* data;
  size_t len;
  std::vector<uint8_t> owned;
  int weight;
};

/* @font-face fonts fetched from the network, registered per family+weight */
struct WebFontFace {
  std::string family;
  int weight = 400;
  bool italic = false;
  std::shared_ptr<std::vector<uint8_t>> data;
};
static std::vector<WebFontFace> g_webfonts;

static std::vector<FontSource> g_inter_sources;
static bool g_inter_loaded = false;

static void load_inter_sources() {
  if (g_inter_loaded) return;
  g_inter_loaded = true;
  g_inter_sources.push_back({sqrl_font_Inter_Regular, sqrl_font_Inter_Regular_len, {}, 400});
  g_inter_sources.push_back({sqrl_font_Inter_Medium, sqrl_font_Inter_Medium_len, {}, 500});
  g_inter_sources.push_back({sqrl_font_Inter_SemiBold, sqrl_font_Inter_SemiBold_len, {}, 600});
  g_inter_sources.push_back({sqrl_font_Inter_Bold, sqrl_font_Inter_Bold_len, {}, 700});
  g_inter_sources.push_back({sqrl_font_Inter_ExtraBold, sqrl_font_Inter_ExtraBold_len, {}, 800});
}

static void scan_dir_ttf(const std::string& dir, int depth, std::vector<std::string>* out) {
  if (depth > 4) return;
  DIR* d = opendir(dir.c_str());
  if (!d) return;
  struct dirent* e;
  while ((e = readdir(d)) != nullptr) {
    std::string name = e->d_name;
    if (name == "." || name == "..") continue;
    std::string full = dir + "/" + name;
    struct stat st;
    if (stat(full.c_str(), &st) != 0) continue;
    if (S_ISDIR(st.st_mode)) scan_dir_ttf(full, depth + 1, out);
    else {
      std::string ln = lower_copy(name);
      /* .ttc matters on Windows: most CJK/Indic system fonts ship as
       * collections (msyh.ttc, simsun.ttc, msgothic.ttc, Nirmala.ttc) and
       * were invisible to the fallback scan, leaving CJK to malgun.ttf. */
      if (ln.size() > 4 && (ln.substr(ln.size() - 4) == ".ttf" || ln.substr(ln.size() - 4) == ".otf" ||
                            ln.substr(ln.size() - 4) == ".ttc"))
        out->push_back(full);
    }
  }
  closedir(d);
}
static void scan_system_fonts() {
  if (g_system_scanned) return;
  g_system_scanned = true;
#ifdef _WIN32
  scan_dir_ttf("C:\\Windows\\Fonts", 0, &g_system_font_files);
#else
  scan_dir_ttf("/usr/share/fonts", 0, &g_system_font_files);
#endif
}

static inline int utf8_next(const char* s, size_t len, size_t* i, int* cp);
static void utf8_append(std::string& s, int cp);

/* Unicode script buckets for glyph-missing fallback (Arabic, CJK, ...) */
enum ScriptCat { SC_NONE = 0, SC_ARABIC, SC_HEBREW, SC_CJK, SC_KANA, SC_HANGUL, SC_THAI,
                 SC_DEVANAGARI, SC_BENGALI, SC_CYRILLIC, SC_GREEK };
static ScriptCat script_category(int cp) {
  if ((cp >= 0x0600 && cp <= 0x06FF) || (cp >= 0x0750 && cp <= 0x077F) ||
      (cp >= 0xFB50 && cp <= 0xFDFF) || (cp >= 0xFE70 && cp <= 0xFEFF))
    return SC_ARABIC;
  if (cp >= 0x0590 && cp <= 0x05FF) return SC_HEBREW;
  if ((cp >= 0x2E80 && cp <= 0x2EFF) || (cp >= 0x3000 && cp <= 0x303F) ||
      (cp >= 0x31C0 && cp <= 0x31EF) || (cp >= 0x3200 && cp <= 0x32FF) ||
      (cp >= 0x3400 && cp <= 0x4DBF) || (cp >= 0x4E00 && cp <= 0x9FFF) ||
      (cp >= 0xF900 && cp <= 0xFAFF) || (cp >= 0xFF00 && cp <= 0xFFEF) || cp >= 0x20000)
    return SC_CJK;
  if ((cp >= 0x3040 && cp <= 0x309F) || (cp >= 0x30A0 && cp <= 0x30FF) ||
      (cp >= 0x31F0 && cp <= 0x31FF))
    return SC_KANA;
  if ((cp >= 0x1100 && cp <= 0x11FF) || (cp >= 0xAC00 && cp <= 0xD7AF) ||
      (cp >= 0x3130 && cp <= 0x318F))
    return SC_HANGUL;
  if (cp >= 0x0E00 && cp <= 0x0E7F) return SC_THAI;
  if (cp >= 0x0900 && cp <= 0x097F) return SC_DEVANAGARI;
  /* Bengali script (Wikipedia's line pairs Bengali with Assamese) */
  if (cp >= 0x0980 && cp <= 0x09FF) return SC_BENGALI;
  if (cp >= 0x0400 && cp <= 0x04FF) return SC_CYRILLIC;
  if (cp >= 0x0370 && cp <= 0x03FF) return SC_GREEK;
  return SC_NONE;
}

struct FallbackFont {
  std::string path;                   /* best candidate for the probe */
  std::vector<std::string> alt_paths; /* more covering fonts, best first */
};
static FallbackFont g_fallbacks[16];
static bool g_fallbacks_scanned = false;
static std::mutex g_fallback_mtx;

/* probe a candidate file for a probe codepoint; returns true when covered */
static bool font_file_covers(const std::string& path, int cp) {
  FILE* f = fopen(path.c_str(), "rb");
  if (!f) return false;
  fseek(f, 0, SEEK_END);
  long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  std::vector<uint8_t> buf((size_t)n);
  if (fread(buf.data(), 1, (size_t)n, f) != (size_t)n) { fclose(f); return false; }
  fclose(f);
  int off = stbtt_GetFontOffsetForIndex(buf.data(), 0);
  if (off < 0) return false;
  stbtt_fontinfo info;
  if (!stbtt_InitFont(&info, buf.data(), off)) return false;
  return stbtt_FindGlyphIndex(&info, cp) != 0;
}

/* one-time scan: pick the first system font covering each script's probe */
static void scan_fallback_fonts() {
  std::lock_guard<std::mutex> lk(g_fallback_mtx);
  if (g_fallbacks_scanned) return;
  g_fallbacks_scanned = true;
  scan_system_fonts();
  static const struct { ScriptCat cat; int probe; } probes[] = {
    {SC_ARABIC, 0x0628}, /* base letter: HarfBuzz shapes from base codepoints */ {SC_HEBREW, 0x05D0}, {SC_CJK, 0x4E2D}, {SC_KANA, 0x3042},
    {SC_HANGUL, 0xAC00}, {SC_THAI, 0x0E01}, {SC_DEVANAGARI, 0x0928},
    {SC_BENGALI, 0x0985}, {SC_CYRILLIC, 0x0416}, {SC_GREEK, 0x0391},
  };
  /* Preferred filename hints per script, best first. A font covering the
   * probe does not cover the whole script (malgun.ttf covers the CJK probe
   * U+4E2D yet misses most other ideographs), so keep up to 4 covering
   * candidates and let fallback_glyph() walk them when a glyph is missing
   * from the first choice. Bold/light variants are deprioritised: directory
   * order used to make e.g. LeelaUIb.ttf ("Thai") and arialbd.ttf win. */
  auto prefs_for = [](ScriptCat cat) {
    std::vector<std::string> v;
    switch (cat) {
      case SC_CJK: v = {"msyh", "yahei", "noto", "sourcehan", "simsun", "simhei",
                        "msjh", "mingliu", "dengxian", "fangsong", "kaiti"}; break;
      case SC_KANA: v = {"meiryo", "msgothic", "hiragino", "yugoth", "noto", "msjh", "msyh"}; break;
      case SC_HANGUL: v = {"malgun", "gulim", "noto", "nanum", "gothic"}; break;
      case SC_ARABIC: v = {"arabic", "tahoma", "noto", "arial"}; break;
      case SC_HEBREW: v = {"arial", "tahoma", "noto"}; break;
      case SC_THAI: v = {"tahoma", "leela", "noto", "arial"}; break;
      case SC_DEVANAGARI: v = {"nirmala", "mangal", "noto", "devanagari"}; break;
      case SC_BENGALI: v = {"nirmala", "vrinda", "shruti", "noto", "bengali"}; break;
      case SC_CYRILLIC: v = {"arial", "tahoma", "noto", "verdana"}; break;
      case SC_GREEK: v = {"arial", "tahoma", "noto", "georgia"}; break;
      default: break;
    }
    return v;
  };
  auto base_of = [](const std::string& path) {
    size_t s = path.find_last_of("/\\");
    return lower_copy(s == std::string::npos ? path : path.substr(s + 1));
  };
  auto is_variant = [](const std::string& lb) {
    return lb.find("bold") != std::string::npos || lb.find("bd.") != std::string::npos ||
           lb.find("b.ttf") != std::string::npos || lb.find("b.ttc") != std::string::npos ||
           lb.find("b.otf") != std::string::npos || lb.find("light") != std::string::npos ||
           lb.find("hl.ttc") != std::string::npos || lb.find("hl.ttf") != std::string::npos;
  };
  for (auto& pr : probes) {
    std::vector<std::string> cands;
    std::unordered_map<std::string, bool> tried;
    auto add_if_covers = [&](const std::string& path) {
      if (cands.size() >= 4 || tried.count(path)) return;
      tried[path] = true;
      if (font_file_covers(path, pr.probe)) cands.push_back(path);
    };
    /* ranked hints: per preference, exact stem first, then any stem,
     * with bold/light variants only as a last resort within each pass */
    for (auto& pref : prefs_for(pr.cat)) {
      for (int pass = 0; pass < 3 && cands.size() < 4; pass++) {
        for (auto& path : g_system_font_files) {
          std::string lb = base_of(path);
          size_t dot = lb.rfind('.');
          std::string stem = dot == std::string::npos ? lb : lb.substr(0, dot);
          bool match = pass == 0 ? (stem == pref && !is_variant(lb))
                                 : pass == 1 ? (lb.find(pref) != std::string::npos && !is_variant(lb))
                                             : (lb.find(pref) != std::string::npos);
          if (match) add_if_covers(path);
        }
      }
    }
    if (cands.empty()) {
      /* any font with the probe glyph, regular faces before variants */
      for (int pass = 0; pass < 2 && cands.empty(); pass++) {
        for (auto& path : g_system_font_files) {
          if (pass == 0 && is_variant(base_of(path))) continue;
          if (font_file_covers(path, pr.probe)) { cands.push_back(path); break; }
        }
      }
    }
    if (!cands.empty()) {
      FallbackFont& ff = g_fallbacks[pr.cat];
      ff.path = cands[0];
      ff.alt_paths.assign(cands.begin() + 1, cands.end());
    }
  }
  for (auto& pr : probes)
    engine_log(2, "[font] fallback %d -> %s", (int)pr.cat,
               g_fallbacks[pr.cat].path.empty() ? "(none)" : g_fallbacks[pr.cat].path.c_str());
}

/* open a fallback font file at the run's size (cached per path+size+weight) */
static std::unordered_map<std::string, FontEntry*> g_fallback_path_cache;
static FontEntry* fallback_entry_path(const std::string& path, float size_px, int weight) {
  if (path.empty()) return nullptr;
  std::string key = path + "|" + std::to_string((int)(size_px * 10 + 0.5f)) + "|" +
                    std::to_string(weight);
  {
    std::lock_guard<std::mutex> lk(g_fallback_mtx);
    auto it = g_fallback_path_cache.find(key);
    if (it != g_fallback_path_cache.end()) return it->second;
  }
  FILE* f = fopen(path.c_str(), "rb");
  if (!f) return nullptr;
  fseek(f, 0, SEEK_END);
  long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  std::vector<uint8_t> buf((size_t)n);
  if (fread(buf.data(), 1, (size_t)n, f) != (size_t)n) { fclose(f); return nullptr; }
  fclose(f);
  int off = stbtt_GetFontOffsetForIndex(buf.data(), 0);
  if (off < 0) return nullptr;
  FontEntry* fe = new FontEntry();
  if (!stbtt_InitFont(&fe->info, buf.data(), off)) { delete fe; return nullptr; }
  fe->data = std::move(buf);
  fe->size = size_px;
  fe->scale = stbtt_ScaleForMappingEmToPixels(&fe->info, size_px);
  fe->hb_font = make_hb_font(fe->data.data(), fe->data.size());
  int ascent, descent, gap;
  stbtt_GetFontVMetrics(&fe->info, &ascent, &descent, &gap);
  fe->ascent = ascent * fe->scale;
  fe->descent = -descent * fe->scale;
  fe->weight = weight;
  {
    std::lock_guard<std::mutex> lk(g_fallback_mtx);
    g_fonts.push_back(fe);
    g_fallback_path_cache[key] = fe;
  }
  return fe;
}

/* resolve a codepoint missing from the primary font to a fallback entry.
 * Walks the category's candidate fonts in ranked order: the first covers
 * the probe, but a later one may carry a glyph the first font lacks. */
static FontEntry* fallback_glyph(FontEntry* primary, int cp, uint32_t* gi_out) {
  ScriptCat cat = script_category(cp);
  if (cat == SC_NONE) cat = SC_CYRILLIC; /* generic: try the widely-covering slot */
  scan_fallback_fonts();
  FallbackFont& ff = g_fallbacks[cat]; /* path/alt_paths immutable after the scan */
  bool any_font = false;
  for (size_t ci = 0; ci <= ff.alt_paths.size(); ci++) {
    const std::string& path = ci == 0 ? ff.path : ff.alt_paths[ci - 1];
    if (path.empty()) continue;
    FontEntry* fe = fallback_entry_path(path, primary->size, primary->weight);
    if (!fe) continue;
    any_font = true;
    int gi = stbtt_FindGlyphIndex(&fe->info, cp);
    if (gi) {
      *gi_out = (uint32_t)gi;
      return fe;
    }
  }
  static int dbg_left = 12;
  if (dbg_left > 0) {
    dbg_left--;
    char buf[96];
    snprintf(buf, sizeof(buf), "[fb] cp=0x%x cat=%d %s", cp, (int)cat,
             any_font ? "font-but-missing" : "no-font");
    engine_log(2, "%s", buf);
  }
  return nullptr;
}

static void utf8_append(std::string& s, int cp) {
  if (cp < 0x80) s += (char)cp;
  else if (cp < 0x800) { s += (char)(0xC0 | (cp >> 6)); s += (char)(0x80 | (cp & 0x3F)); }
  else if (cp < 0x10000) {
    s += (char)(0xE0 | (cp >> 12));
    s += (char)(0x80 | ((cp >> 6) & 0x3F));
    s += (char)(0x80 | (cp & 0x3F));
  } else {
    s += (char)(0xF0 | (cp >> 18));
    s += (char)(0x80 | ((cp >> 12) & 0x3F));
    s += (char)(0x80 | ((cp >> 6) & 0x3F));
    s += (char)(0x80 | (cp & 0x3F));
  }
}

/* Direction buckets used for run splitting. HarfBuzz shapes each run; these
 * helpers only decide run order, mirroring the visual reorder above. */
static bool ltr_codepoint(int c) {
  return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
         (c >= 0xC0 && c <= 0x24F) || (c >= 0x370 && c <= 0x3FF) || (c >= 0x400 && c <= 0x4FF);
}
static bool rtl_codepoint(int c) {
  return (c >= 0x0590 && c <= 0x05FF) || (c >= 0x0600 && c <= 0x06FF) ||
         (c >= 0x0700 && c <= 0x074F) || (c >= 0xFB50 && c <= 0xFDFF) ||
         (c >= 0xFE70 && c <= 0xFEFF);
}

/* logical -> visual bidi reordering (simple UAX#9 approximation):
 * reverse the whole string, then restore embedded LTR segments (latin,
 * digits); neutral characters ride with the RTL side. */
std::string bidi_visual_reorder(const std::string& text) {
  bool has_rtl = false;
  size_t i = 0, n = text.size();
  int cp;
  while (utf8_next(text.c_str(), n, &i, &cp))
    if (rtl_codepoint(cp)) has_rtl = true;
  if (!has_rtl) return text;
  /* segment: LTR runs vs everything else */
  struct Seg {
    std::string s;
    bool ltr;
  };
  std::vector<Seg> segs;
  i = 0;
  bool cur_ltr = false;
  bool have_cur = false;
  std::string cur;
  while (i < n) {
    size_t st = i;
    int c2 = 0;
    utf8_next(text.c_str(), n, &i, &c2);
    bool ltr = ltr_codepoint(c2);
    if (have_cur && ltr != cur_ltr) {
      segs.push_back({cur, cur_ltr});
      cur.clear();
    }
    cur_ltr = ltr;
    have_cur = true;
    cur += text.substr(st, i - st);
  }
  if (have_cur && !cur.empty()) segs.push_back({cur, cur_ltr});
  /* paragraph base direction = first strong character (UAX#9 heuristic) */
  bool base_rtl = false;
  for (auto& sg : segs) {
    if (!sg.ltr) { base_rtl = true; break; }
    if (!sg.s.empty()) break; /* first segment was LTR */
  }
  /* visual: RTL base reverses segment order; LTR base keeps it. Either way,
   * non-LTR segments reverse internally so letters join in reading order. */
  std::string out;
  if (!base_rtl) {
    for (size_t k = 0; k < segs.size(); k++) {
      if (segs[k].ltr) {
        out += segs[k].s;
      } else {
        std::vector<int> cps;
        size_t i2 = 0, n2 = segs[k].s.size();
        int c2;
        while (utf8_next(segs[k].s.c_str(), n2, &i2, &c2)) cps.push_back(c2);
        for (size_t q = cps.size(); q-- > 0;) utf8_append(out, cps[q]);
      }
    }
    return out;
  }
  for (size_t k = segs.size(); k-- > 0;) {
    if (segs[k].ltr) {
      out += segs[k].s;
    } else {
      /* reverse by codepoint (never by bytes) */
      std::vector<int> cps;
      size_t i2 = 0, n2 = segs[k].s.size();
      int c2;
      while (utf8_next(segs[k].s.c_str(), n2, &i2, &c2)) cps.push_back(c2);
      for (size_t q = cps.size(); q-- > 0;) utf8_append(out, cps[q]);
    }
  }
  return out;
}

static FontSource* pick_inter(int weight) {
  static const int buckets[5] = {400, 500, 600, 700, 800};
  int best = 0, bestd = 1 << 30;
  for (int i = 0; i < 5; i++) {
    int d = abs(buckets[i] - weight);
    if (d < bestd) { bestd = d; best = i; }
  }
  return &g_inter_sources[best];
}

static FontSource* find_system_font(const std::string& family) {
  scan_system_fonts();
  std::string want = lower_copy(family);
  std::string stem = want;
  for (auto& c : stem) if (c == ' ') c = '_';
  FontSource* partial = nullptr;
  for (auto& path : g_system_font_files) {
    std::string base = path.substr(path.find_last_of("/\\") + 1);
    std::string lbase = lower_copy(base);
    if (lbase.find(want) != std::string::npos || lbase.find(stem) != std::string::npos) {
      FILE* f = fopen(path.c_str(), "rb");
      if (!f) continue;
      fseek(f, 0, SEEK_END);
      long n = ftell(f);
      fseek(f, 0, SEEK_SET);
      std::vector<uint8_t> buf(n);
      if (fread(buf.data(), 1, n, f) == (size_t)n) {
        fclose(f);
        static FontSource sys;
        sys.data = buf.data();
        sys.len = n;
        sys.owned = std::move(buf);
        sys.weight = 400;
        return &sys;   /* single-slot: last match; fine for fallback use */
      }
      fclose(f);
    }
  }
  (void)partial;
  return nullptr;
}

void font_register_webface(const std::string& family, int weight, bool italic,
                           std::vector<uint8_t> data) {
  /* keep only bytes stb_truetype can actually open (ttf/otf) */
  if (data.size() < 12) return;
  if (stbtt_GetFontOffsetForIndex(data.data(), 0) < 0) {
    engine_log(2, "[font] @font-face '%s': not a ttf/otf (woff2?), skipped", family.c_str());
    return;
  }
  std::lock_guard<std::mutex> lk(g_font_mtx);
  WebFontFace wf;
  std::string fam = lower_copy(family);
  for (auto& c : fam)
    if (c == '"' || c == 39) c = ' '; /* strip quotes */
  /* trim */
  size_t a = fam.find_first_not_of(" 	");
  size_t b = fam.find_last_not_of(" 	");
  fam = a == std::string::npos ? "" : fam.substr(a, b - a + 1);
  wf.family = fam;
  wf.weight = weight;
  wf.italic = italic;
  wf.data = std::make_shared<std::vector<uint8_t>>(std::move(data));
  engine_log(1, "[font] registered @font-face '%s' w%d (%zu bytes)", wf.family.c_str(), weight,
             wf.data->size());
  g_webfonts.push_back(std::move(wf));
}

void* font_resolve(const std::vector<std::string>& families, int weight, bool italic, float size_px) {
  load_inter_sources();
  scan_system_fonts();
  if (size_px < 1) size_px = 1;
  char keybuf[512];
  std::string fam0 = families.empty() ? "inter" : lower_copy(families[0]);
  snprintf(keybuf, sizeof(keybuf), "%s|%d|%d|%.2f", fam0.c_str(), weight, italic ? 1 : 0, size_px);
  std::string key = keybuf;
  std::lock_guard<std::mutex> lk(g_font_mtx);
  auto it = g_font_cache.find(key);
  if (it != g_font_cache.end()) return it->second;

  FontSource* src = nullptr;
  FontSource web_src; /* function scope: `src` must outlive the goto below */
  /* @font-face fonts win over fallbacks for their exact family */
  {
    WebFontFace* best = nullptr;
    int bestd = 1 << 30;
    for (auto& wf : g_webfonts) {
      if (wf.family != fam0) continue;
      if (italic && !wf.italic) continue;
      if (!italic && wf.italic) continue;
      int d = abs(wf.weight - weight);
      if (d < bestd) {
        bestd = d;
        best = &wf;
      }
    }
    if (best) {
      /* FontSource view over the shared bytes; font_resolve copies the bytes
       * into the FontEntry, so this function-scope source stays valid. */
      web_src.owned = *best->data;
      web_src.data = web_src.owned.data();
      web_src.len = web_src.owned.size();
      web_src.weight = best->weight;
      src = &web_src;
      goto have_src;
    }
  }
  if (fam0.find("inter") != std::string::npos || fam0 == "sans-serif" || fam0 == "system-ui" ||
      fam0 == "-apple-system" || fam0 == "arial" || fam0 == "helvetica" || fam0 == "ui-sans-serif" ||
      fam0.find("segoe") != std::string::npos || fam0.find("roboto") != std::string::npos ||
      fam0 == "" || fam0 == "*" || fam0 == "inherit")
    src = pick_inter(weight);
  else if (fam0.find("mono") != std::string::npos || fam0.find("courier") != std::string::npos)
    src = find_system_font("mono");
  else if (fam0.find("serif") != std::string::npos && fam0.find("sans") == std::string::npos)
    src = find_system_font("serif");
  else if (fam0.find("sc") != std::string::npos || fam0.find("noto") != std::string::npos)
    src = find_system_font(fam0);
  else {
    src = find_system_font(fam0);
    if (!src) src = pick_inter(weight);
  }
  if (!src) return nullptr;
have_src:

  FontEntry* fe = new FontEntry();
  /* keep system font bytes alive in fe->data; embedded fonts point at static data */
  fe->data = src->owned;
  const unsigned char* fdata = !src->owned.empty() ? fe->data.data() : src->data;
  stbtt_fontinfo* info = &fe->info;
  int offset = stbtt_GetFontOffsetForIndex(fdata, 0);
  if (offset < 0 || !stbtt_InitFont(info, fdata, offset)) {
    delete fe;
    return nullptr;
  }
  fe->size = size_px;
  /* CSS font-size is the EM size, ScaleForMappingEmToPixels maps em to px.
   * (ScaleForPixelHeight scales by ascent+descent, rendering Inter ~25% small.) */
  fe->scale = stbtt_ScaleForMappingEmToPixels(info, size_px);
  fe->hb_font = make_hb_font(fdata, !src->owned.empty() ? fe->data.size() : src->len);
  int ascent, descent, gap;
  stbtt_GetFontVMetrics(info, &ascent, &descent, &gap);
  fe->ascent = ascent * fe->scale;
  fe->descent = -descent * fe->scale;
  fe->weight = weight;
  fe->italic = italic;
  g_fonts.push_back(fe);
  g_font_cache[key] = fe;
  return fe;
}

float font_ascent(void* font) { return font ? ((FontEntry*)font)->ascent : 0; }
float font_descent(void* font) { return font ? ((FontEntry*)font)->descent : 0; }

static inline int utf8_next(const char* s, size_t len, size_t* i, int* cp) {
  if (*i >= len) return 0;
  unsigned char c = (unsigned char)s[*i];
  int codepoint;
  size_t adv;
  if (c < 0x80) { codepoint = c; adv = 1; }
  else if ((c & 0xE0) == 0xC0) { codepoint = c & 0x1F; adv = 2; }
  else if ((c & 0xF0) == 0xE0) { codepoint = c & 0x0F; adv = 3; }
  else if ((c & 0xF8) == 0xF0) { codepoint = c & 0x07; adv = 4; }
  else { codepoint = 0xFFFD; adv = 1; }
  for (size_t k = 1; k < adv && *i + k < len; k++) {
    codepoint = (codepoint << 6) | ((unsigned char)s[*i + k] & 0x3F);
  }
  *i += adv;
  *cp = codepoint;
  return 1;
}

float font_measure_text(void* font, const char* utf8, float letter_spacing, float word_spacing) {
  if (!font || !utf8) return 0;
  /* Measure through the same (cached) shaping path so line breaking and
   * painting can never disagree (kerning, ligatures and RTL runs included). */
  std::vector<GlyphPos> glyphs;
  return font_shape(font, utf8, letter_spacing, &glyphs, word_spacing);
}

/* shaped-run cache: (font, text, spacing) -> glyph list. Avoids re-shaping
 * the same strings on every repaint/hover restyle (shape once, blit many). */
struct ShapeCacheKey {
  const void* font;
  float ls, ws;
  std::string text;
  bool operator==(const ShapeCacheKey& o) const {
    return font == o.font && ls == o.ls && ws == o.ws && text == o.text;
  }
};
struct ShapeCacheKeyHash {
  size_t operator()(const ShapeCacheKey& k) const {
    size_t h = std::hash<const void*>()(k.font);
    h = h * 1000003 ^ std::hash<float>()(k.ls);
    h = h * 1000003 ^ std::hash<float>()(k.ws);
    h = h * 1000003 ^ std::hash<std::string>()(k.text);
    return h;
  }
};
static std::mutex g_shape_mtx;
static std::unordered_map<ShapeCacheKey, std::pair<float, std::vector<GlyphPos>>, ShapeCacheKeyHash>
    g_shape_cache;

static float font_shape_uncached(void* font, const char* utf8, float letter_spacing,
                                 std::vector<GlyphPos>* out, float word_spacing);

float font_shape(void* font, const char* utf8, float letter_spacing, std::vector<GlyphPos>* out,
                 float word_spacing) {
  if (!font) return 0;
  if (out && utf8 && strlen(utf8) <= 256) {
    ShapeCacheKey key{font, letter_spacing, word_spacing, std::string(utf8)};
    std::lock_guard<std::mutex> lk(g_shape_mtx);
    auto it = g_shape_cache.find(key);
    if (it != g_shape_cache.end()) {
      *out = it->second.second;
      return it->second.first;
    }
    float xw = font_shape_uncached(font, utf8, letter_spacing, out, word_spacing);
    /* clear rarely: wiping a full cache mid-scroll costs a burst of reshapes */
    if (g_shape_cache.size() > 4096) g_shape_cache.clear();
    g_shape_cache.emplace(std::move(key), std::make_pair(xw, *out));
    return xw;
  }
  return font_shape_uncached(font, utf8, letter_spacing, out, word_spacing);
}

static bool hb_covers(FontEntry* fe, uint32_t cp) {
  if (!fe) return false;
  if (fe->hb_font) {
    hb_codepoint_t gid = 0;
    return hb_font_get_nominal_glyph(fe->hb_font, cp, &gid) && gid != 0;
  }
  return stbtt_FindGlyphIndex(&fe->info, (int)cp) != 0;
}

/* Primary font when it has the glyph, otherwise the ranked script fallback. */
static FontEntry* font_for_codepoint(FontEntry* primary, uint32_t cp) {
  if (hb_covers(primary, cp)) return primary;
  uint32_t fgi = 0;
  FontEntry* ffe = fallback_glyph(primary, (int)cp, &fgi);
  return ffe ? ffe : primary;
}

/* Shape one logical-order run with HarfBuzz. Output is in visual order and
 * advances are in pixels (font units scaled by the entry's em scale). */
static void shape_hb_run(FontEntry* primary, FontEntry* use, const std::string& text,
                         bool rtl, float letter_spacing, float word_spacing,
                         std::vector<GlyphPos>* out, float* pen) {
  hb_buffer_t* buf = hb_buffer_create();
  if (!buf || buf == hb_buffer_get_empty()) {
    if (buf) hb_buffer_destroy(buf);
    return;
  }
  int len = (int)std::min<size_t>(text.size(), 0x7FFFFFFF);
  hb_buffer_add_utf8(buf, text.data(), len, 0, len);
  hb_buffer_guess_segment_properties(buf);
  hb_buffer_set_direction(buf, rtl ? HB_DIRECTION_RTL : HB_DIRECTION_LTR);
  hb_shape(use->hb_font, buf, nullptr, 0);
  unsigned count = 0;
  hb_glyph_info_t* info = hb_buffer_get_glyph_infos(buf, &count);
  hb_glyph_position_t* pos = hb_buffer_get_glyph_positions(buf, &count);
  for (unsigned k = 0; k < count; k++) {
    if (out)
      out->push_back(GlyphPos{info[k].codepoint,
                              *pen + (float)pos[k].x_offset * use->scale,
                              use == primary ? nullptr : (void*)use});
    *pen += (float)pos[k].x_advance * use->scale;
    if (word_spacing != 0 && (int)info[k].cluster < len && text[info[k].cluster] == ' ')
      *pen += word_spacing;
    *pen += letter_spacing;
  }
  hb_buffer_destroy(buf);
}

/* Emergency path for fonts HarfBuzz could not open (never expected for a
 * font stb_truetype accepted). Keeps the old per-codepoint metrics. */
static void shape_stb_run(FontEntry* primary, FontEntry* use, const std::string& text,
                          float letter_spacing, float word_spacing,
                          std::vector<GlyphPos>* out, float* pen) {
  size_t i = 0, len = text.size();
  int prev = 0, cp;
  bool first = true;
  while (utf8_next(text.c_str(), len, &i, &cp)) {
    uint32_t gi = (uint32_t)stbtt_FindGlyphIndex(&use->info, cp);
    if (!first) *pen += stbtt_GetCodepointKernAdvance(&use->info, prev, cp) * use->scale;
    if (out) out->push_back(GlyphPos{gi, *pen, use == primary ? nullptr : (void*)use});
    int aw, lsb;
    stbtt_GetGlyphHMetrics(&use->info, (int)gi, &aw, &lsb);
    *pen += aw * use->scale + letter_spacing;
    if (cp == ' ' && !first) *pen += word_spacing;
    prev = cp;
    first = false;
  }
}

static float font_shape_uncached(void* font, const char* utf8, float letter_spacing,
                                 std::vector<GlyphPos>* out, float word_spacing) {
  if (!font) return 0;
  if (out) out->clear();
  FontEntry* fe = (FontEntry*)font;
  if (!utf8) return 0;
  size_t len = strlen(utf8);
  if (len == 0) return 0;

  struct Decoded {
    int cp;
    size_t off, end;
  };
  std::vector<Decoded> cps;
  size_t i = 0;
  int cp;
  while (i < len) {
    size_t st = i;
    utf8_next(utf8, len, &i, &cp);
    cps.push_back({cp, st, i});
  }
  if (cps.empty()) return 0;

  float pen = 0;
  i = 0;
  while (i < cps.size()) {
    /* Group by the font that supplies the glyph (HarfBuzz shapes per font). */
    FontEntry* use = font_for_codepoint(fe, (uint32_t)cps[i].cp);
    size_t j = i + 1;
    while (j < cps.size() && font_for_codepoint(fe, (uint32_t)cps[j].cp) == use) j++;

    /* Text arrives in visual order (bidi_visual_reorder). Within each font
     * run, reverse RTL segments back to logical so HarfBuzz can apply the
     * Arabic joining model; HarfBuzz then returns visual-order glyphs. */
    size_t k = i;
    bool last_dir = false;
    while (k < j) {
      bool strong_rtl = rtl_codepoint(cps[k].cp);
      bool strong_ltr = ltr_codepoint(cps[k].cp);
      bool rtl = strong_rtl ? true : (strong_ltr ? false : last_dir);
      size_t m = k + 1;
      while (m < j) {
        int c = cps[m].cp;
        if (rtl_codepoint(c)) {
          if (!rtl) break;
        } else if (ltr_codepoint(c)) {
          if (rtl) break;
        } /* neutrals ride with the run */
        m++;
      }
      size_t b = cps[k].off;
      size_t e = (m < cps.size()) ? cps[m].off : len;
      std::string seg(utf8 + b, e - b);
      if (rtl) {
        std::string logical;
        logical.reserve(seg.size());
        for (size_t q = m; q-- > k;)
          logical.append(utf8 + cps[q].off, cps[q].end - cps[q].off);
        seg.swap(logical);
      }
      if (use->hb_font)
        shape_hb_run(fe, use, seg, rtl, letter_spacing, word_spacing, out, &pen);
      else
        shape_stb_run(fe, use, seg, letter_spacing, word_spacing, out, &pen);
      last_dir = rtl;
      k = m;
    }
    i = j;
  }
  return pen;
}

/* glyph bitmap cache */
struct GlyphBitmap {
  int w = 0, h = 0, xoff = 0, yoff = 0;
  std::vector<uint8_t> cov;
};
static std::mutex g_glyph_mtx;
static std::unordered_map<uint64_t, GlyphBitmap> g_glyph_cache;
static size_t g_glyph_bytes = 0;

static GlyphBitmap* glyph_bitmap(FontEntry* fe, uint32_t gi) {
  uint64_t key = ((uint64_t)(uintptr_t)fe << 1) | (fe->italic ? 1 : 0);
  key = key * 1000003 + gi;
  {
    std::lock_guard<std::mutex> lk(g_glyph_mtx);
    auto it = g_glyph_cache.find(key);
    if (it != g_glyph_cache.end()) return &it->second;
  }
  GlyphBitmap gb;
  float shear = fe->italic ? 0.25f : 0;
  unsigned char* bmp = stbtt_GetGlyphBitmap(&fe->info, 0, fe->scale, (int)gi, &gb.w, &gb.h, &gb.xoff, &gb.yoff);
  if (!bmp) {
    gb.w = gb.h = gb.xoff = gb.yoff = 0;
  } else {
    gb.cov.assign(bmp, bmp + (size_t)gb.w * gb.h);
    stbtt_FreeBitmap(bmp, nullptr);
    if (shear > 0 && gb.h > 0 && gb.w > 0) {
      int extra = (int)ceilf(shear * fe->size);
      int nw = gb.w + extra;
      std::vector<uint8_t> sh((size_t)nw * gb.h, 0);
      for (int y = 0; y < gb.h; y++) {
        int dx = (int)(shear * (fe->ascent - y));   /* top rows shift right */
        for (int x = 0; x < gb.w; x++) {
          int sx = x + dx;
          if (sx >= 0 && sx < nw) sh[(size_t)y * nw + sx] = gb.cov[(size_t)y * gb.w + x];
        }
      }
      gb.w = nw;
      gb.cov = std::move(sh);
    }
  }
  std::lock_guard<std::mutex> lk(g_glyph_mtx);
  g_glyph_bytes += gb.cov.size();
  if (g_glyph_bytes > 256ull * 1024 * 1024) {
    g_glyph_cache.clear();
    g_glyph_bytes = 0;
  }
  auto& slot = g_glyph_cache[key] = std::move(gb);
  return &slot;
}

void gfx_draw_glyphs(Surface& s, void* font, float x, float y_baseline,
                     const std::vector<GlyphPos>& glyphs, Color color, float alpha,
                     const Rect* clip) {
  if (s.hybrid_gpu_active && !s.hybrid_cpu_synced) {
    if (s.renderer) s.renderer->flush_to_cpu(&s);
    s.hybrid_gpu_active = false;
    s.hybrid_cpu_synced = true;
  }
  if (!font || glyphs.empty()) return;
  FontEntry* fe = (FontEntry*)font;
  uint32_t col = color_u32(color);
  for (auto& g : glyphs) {
    if (g.gi == 0) continue;
    GlyphBitmap* gb = glyph_bitmap(g.font ? (FontEntry*)g.font : fe, g.gi);
    if (!gb || gb->w == 0 || gb->h == 0) continue;
    float gx = x + g.x + gb->xoff;
    float gy = y_baseline + gb->yoff;
    int x0 = std::max(0, (int)floorf(gx));
    int y0 = std::max(0, (int)floorf(gy));
    int x1 = std::min(s.w, (int)ceilf(gx + gb->w));
    int y1 = std::min(s.h, (int)ceilf(gy + gb->h));
    for (int yy = y0; yy < y1; yy++) {
      uint32_t* row = s.row32(yy);
      int sy = yy - (int)floorf(gy);
      if (sy < 0 || sy >= gb->h) continue;
      for (int xx = x0; xx < x1; xx++) {
        if (clip && (xx + 0.5f < clip->x || xx + 0.5f >= clip->x + clip->w)) continue;
        int sx = xx - (int)floorf(gx);
        if (sx < 0 || sx >= gb->w) continue;
        uint8_t c = gb->cov[(size_t)sy * gb->w + sx];
        if (!c) continue;
        float a = (c / 255.0f) * alpha;
        uint32_t src = scale_alpha(col, a);
        row[xx] = blend_src_over(row[xx], src);
      }
    }
  }
}

} /* namespace sqrl */
