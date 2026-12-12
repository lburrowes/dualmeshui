// SPDX-License-Identifier: MIT
// DualMesh – the user interface drawn with LVGL (phase 4). AppUi keeps all the logic (input,
// tabs, typing, sending, scroll, screen off); here the screens are drawn with LVGL.
// Subscreens describe themselves as a PanelView (ui/panel.h).
#include <cstdio>
#include <cmath>
#include <cstring>
#include <ctime>

#include <lvgl.h>

#include "esp_heap_caps.h"

#include "geo_text.h"
#include "i18n.h"
#include "ui/app_ui.h"
#include "ui/contact_colors.h"
#include "ui/lv/lv_port.h"
#include "util/wall_clock.h"

namespace dm {

// From app_ui.cpp (shared with the logic).
uint32_t chatMsgTs(const Msg& m, uint32_t now_ts);
int chatDayKey(uint32_t ts);
void chatDayText(uint32_t ts, uint32_t now_ts, char* out, size_t n);
const char* contactTypeName(uint8_t t);
void contactAge(char* out, size_t n, uint32_t secs);

namespace {

constexpr int kW = 320, kH = 240;
// The header (touch-first layout 11 Dec 2026): back button, the screen's title, time. It replaces the
// 22 px tab bar; the name kTabH is kept for the code that places things below it.
constexpr int kTabH = AppUi::kHeaderH;
constexpr int kBackW = 52;         // the back button's touch field (the whole height of the header)
constexpr int kScrollStepPx = 20;  // one trackball "line" in the chat
constexpr int kMaxMsgs = 60;       // messages built as objects (the rest: older)
constexpr int kCRows = 4, kCRowH = 44;  // visible contact rows (tall: one tap opens; reused on scroll)
constexpr int kKRows = 4, kKRowH = 34;  // visible channel rows
constexpr int kSRows = 6, kSRowH = 18;  // visible rows in Settings (14 px font; 6 below the taller header)
constexpr int kPTitleH = 0;              // the subscreen's title is in the header now
constexpr int kQuickH = 32;              // the chat's quick replies
// The main screens (12 Dec 2026): thin status bar on top, bottom bar; the content between them.
constexpr int kStatH = AppUi::kStatH, kNavH = AppUi::kNavH, kMainH = 240 - kStatH - kNavH;
constexpr int kNavW = 320 / AppUi::kNavItems;
constexpr int kChRowH = 44;              // Chats rows
constexpr uint32_t kColNavOn = 0x1B2330; // the bottom bar's current item

// Touch-first colors (24 bit): the networks have one color each everywhere (tags, Home).
constexpr uint32_t kColMc = 0x6AA8FF;    // MeshCore: blue
constexpr uint32_t kColMt = 0xF2A93B;    // Meshtastic: amber
constexpr uint32_t kColHdr = 0x161B22;   // header background
constexpr uint32_t kColTile = 0x171B22;  // Home tiles, pills
constexpr uint32_t kColLine = 0x2A3140;  // borders and separators
constexpr uint32_t kColMuted = 0x9AA4B2; // secondary text

lv_color_t c565(uint16_t v) {
  return lv_color_make(uint8_t(((v >> 11) & 0x1F) * 255 / 31), uint8_t(((v >> 5) & 0x3F) * 255 / 63),
                       uint8_t((v & 0x1F) * 255 / 31));
}

// Set the text only if it has changed (otherwise LVGL redraws the object).
// The UI texts are translated here when drawn (English = the key, see lib/dualmesh/src/i18n.h).
// User content (message text, sender names) is set directly with lv_label_set_text and not translated.
void setText(lv_obj_t* l, const char* t) {
  char buf[400];
  t = i18n::tr(t, buf, sizeof(buf));
  const char* cur = lv_label_get_text(l);
  if (!cur || std::strcmp(cur, t) != 0) lv_label_set_text(l, t);
}

// User content (typed text, names) as it is: never translated (Danish turned a typed "E" into "Ø", east).
void setRaw(lv_obj_t* l, const char* t) {
  const char* cur = lv_label_get_text(l);
  if (!cur || std::strcmp(cur, t) != 0) lv_label_set_text(l, t);
}

void noStyle(lv_obj_t* o) {
  lv_obj_set_style_radius(o, 0, 0);
  lv_obj_set_style_border_width(o, 0, 0);
  lv_obj_set_style_pad_all(o, 0, 0);
  lv_obj_set_style_pad_gap(o, 0, 0);  // the theme's gap between children (made the lists too tall)
  lv_obj_set_style_shadow_width(o, 0, 0);
  lv_obj_clear_flag(o, LV_OBJ_FLAG_SCROLLABLE);
}

// A small rounded label: network tags (MC/MT) and unread counts.
void pillStyle(lv_obj_t* l, uint32_t fg, uint32_t bg) {
  lv_obj_set_style_text_font(l, &dm_font_12, 0);
  lv_obj_set_style_text_color(l, lv_color_hex(fg), 0);
  lv_obj_set_style_bg_color(l, lv_color_hex(bg), 0);
  lv_obj_set_style_bg_opa(l, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(l, 4, 0);
  lv_obj_set_style_pad_hor(l, 4, 0);
  lv_obj_set_style_pad_ver(l, 1, 0);
}

// The network's tag: "MC" blue / "MT" amber on a dark tint of the same color ("" = hidden).
void setTag(lv_obj_t* l, const char* net) {
  const bool mc = net && net[0] == 'M' && net[1] == 'C';
  const bool mt = net && net[0] == 'M' && net[1] == 'T';
  if (!mc && !mt) {
    lv_obj_add_flag(l, LV_OBJ_FLAG_HIDDEN);
    return;
  }
  lv_obj_clear_flag(l, LV_OBJ_FLAG_HIDDEN);
  pillStyle(l, mc ? kColMc : kColMt, mc ? 0x1B2A40 : 0x3A2A12);
  setRaw(l, mc ? "MC" : "MT");
}

// The first character of a name (UTF-8), upper case for a-z: the avatar's letter.
void initial(const char* name, char* out) {
  size_t n = 0;
  while (*name == ' ' || *name == '#' || *name == '@') ++name;
  if (*name) {
    n = 1;
    while (n < 4 && (uint8_t(name[n]) & 0xC0) == 0x80) ++n;
  }
  std::memcpy(out, name, n);
  out[n] = 0;
  if (n == 1 && out[0] >= 'a' && out[0] <= 'z') out[0] = char(out[0] - 32);
  if (!n) std::strcpy(out, "?");
}

uint32_t fnv(uint32_t h, const void* p, size_t n) {
  const uint8_t* b = static_cast<const uint8_t*>(p);
  for (size_t i = 0; i < n; ++i) h = (h ^ b[i]) * 16777619u;
  return h;
}

}  // namespace

struct AppUi::LvChat {
  lv_obj_t* scr = nullptr;
  // The header: back button, title and time/unread (was the tab bar).
  lv_obj_t* tabs = nullptr;
  lv_obj_t* hback = nullptr;
  lv_obj_t* htitle = nullptr;
  lv_obj_t* hinfo = nullptr;
  // The chat's quick replies and the Send button.
  lv_obj_t* qrow = nullptr;
  lv_obj_t* qbtn[AppUi::kQuick] = {};
  lv_obj_t* sendbtn = nullptr;
  // The thin status bar of the main screens (12 Dec 2026): title | MC MT GPS battery time.
  lv_obj_t* stat = nullptr;
  lv_obj_t* st_title = nullptr;
  lv_obj_t* st_mc = nullptr;
  lv_obj_t* st_mt = nullptr;
  lv_obj_t* st_gps = nullptr;
  lv_obj_t* st_bat = nullptr;
  lv_obj_t* st_time = nullptr;
  // The bottom bar: Chats, Contacts, Home, Map, Settings (icon over name, an unread badge).
  lv_obj_t* nav = nullptr;
  lv_obj_t* ncell[AppUi::kNavItems] = {};
  lv_obj_t* nicon[AppUi::kNavItems] = {};
  lv_obj_t* nlab[AppUi::kNavItems] = {};
  lv_obj_t* nbadge[AppUi::kNavItems] = {};
  // The Chats list: 4 visible rows of 44 px (reused on scroll); the row after the last chat =
  // "Manage channels".
  static constexpr int kChRows = 4;
  lv_obj_t* chx = nullptr;
  lv_obj_t* chrow[kChRows] = {};
  lv_obj_t* chav[kChRows] = {};
  lv_obj_t* chname[kChRows] = {};
  lv_obj_t* chtag[kChRows] = {};
  lv_obj_t* chtime[kChRows] = {};
  lv_obj_t* chprev[kChRows] = {};
  lv_obj_t* chbadge[kChRows] = {};
  int chtop = 0;
  // Home's dashboard: 0 MeshCore, 1 Meshtastic, 2 newest message, 3 GPS, 4 SOS.
  lv_obj_t* hm = nullptr;
  lv_obj_t* hcard[AppUi::kHomeTiles] = {};
  lv_obj_t* hl1[AppUi::kHomeTiles] = {};   // the card's title
  lv_obj_t* hl2[AppUi::kHomeTiles] = {};   // its line
  lv_obj_t* hpill[AppUi::kHomeTiles] = {}; // ON/OFF (network cards), the time (newest)
  lv_obj_t* title = nullptr;
  lv_obj_t* list = nullptr;
  lv_obj_t* varbar = nullptr;
  lv_obj_t* var[KeyMap::kMaxVariants] = {};
  int nvar = 0;
  lv_obj_t* input = nullptr;
  lv_obj_t* inrow = nullptr;   // ikon + indtastning
  lv_obj_t* emobtn = nullptr;  // 😀 foran indtastningen
  lv_obj_t* emo = nullptr;     // the emoji picker above the input
  lv_obj_t* emocell[AppUi::kEmoCols * AppUi::kEmoRows] = {};
  int emo_top = 0;             // first shown row
  char mnames[kMaxMsgs + 1][33] = {};  // senders in the channel (tap = @ mention)
  lv_obj_t* gear[kMaxMsgs + 1] = {};   // the gear in another's bubble (same index as mnames)
  // The gear menu (floats over the chat).
  lv_obj_t* menu = nullptr;
  lv_obj_t* mtitle = nullptr;
  lv_obj_t* minfo = nullptr;
  lv_obj_t* mitem[AppUi::kMenuMax] = {};
  uint32_t sig = 0;
  int scroll_shown = -1;
  // The Contact tab: fixed rows filled with the visible contacts.
  lv_obj_t* clist = nullptr;
  lv_obj_t* crow[kCRows] = {};
  lv_obj_t* cbadge[kCRows] = {};  // unread (amber pill on the right)
  lv_obj_t* cav[kCRows] = {};     // the avatar: a circle with the first letter, in the contact's color
  lv_obj_t* ctag[kCRows] = {};    // MC / MT
  lv_obj_t* cname[kCRows] = {};
  lv_obj_t* cinfo[kCRows] = {};
  lv_obj_t* cempty = nullptr;
  int ctop = 0;
  // The Channel tab (the filter is in the title line).
  lv_obj_t* klist = nullptr;
  lv_obj_t* krow[kKRows] = {};
  lv_obj_t* knet[kKRows] = {};
  lv_obj_t* kname[kKRows] = {};
  lv_obj_t* kunread[kKRows] = {};
  lv_obj_t* kinfo[kKRows] = {};
  lv_obj_t* kdetail = nullptr;
  // Settings (the menu).
  lv_obj_t* sp = nullptr;
  lv_obj_t* srow[kSRows] = {};
  lv_obj_t* slab[kSRows] = {};
  lv_obj_t* sval[kSRows] = {};
  lv_obj_t* shelp = nullptr;
  lv_obj_t* shint = nullptr;
  lv_obj_t* sbtn[2] = {};
  // Settings, touch first (11 Dec 2026): a scrollable page that is rebuilt when its content changes,
  // tap targets recorded while building, and the Save bar at the bottom.
  lv_obj_t* sx = nullptr;
  lv_obj_t* sbar = nullptr;
  lv_obj_t* sbar_lab = nullptr;
  lv_obj_t* sbar_btn[2] = {};  // Cancel, Save
  struct Hit {
    lv_obj_t* o;
    uint8_t act;
    int16_t def;
    int8_t arg;
  };
  static constexpr int kHits = 120;
  Hit hit[kHits] = {};
  int nhit = 0;
  uint32_t ssig = 0;
  uint32_t spage = 0;            // the page the scroll position belongs to
  lv_obj_t* ssel_obj = nullptr;  // the trackball's row (scrolled into view)
  lv_obj_t* scur_obj = nullptr;  // the picker's current choice (shown when the picker opens)
  bool sfresh = false;           // a new page: scroll to the current choice
  int ssel_seen = -99;
  // Subscreen with a data model (PanelView): title bar, status, list, note and help/input.
  lv_obj_t* pp = nullptr;
  lv_obj_t* ptb = nullptr;      // the title bar
  lv_obj_t* pside[3] = {};      // next to a large QR code: side, note and hint
  lv_obj_t* ptitle = nullptr;
  lv_obj_t* ptime = nullptr;
  lv_obj_t* pstat = nullptr;
  lv_obj_t* pstat2 = nullptr;
  lv_obj_t* plist = nullptr;
  lv_obj_t* prow[AppUi::kPanelRows] = {};
  lv_obj_t* plab[AppUi::kPanelRows] = {};
  lv_obj_t* pval[AppUi::kPanelRows] = {};
  lv_obj_t* pnote = nullptr;
  lv_obj_t* pbottom = nullptr;
  // The map (phase 7): up to 3 x 2 tiles, markers and two text lines.
  static constexpr int kMapImgs = 6, kMapMarks = 40;
  static constexpr int kTrkSeg = 6, kTrkPts = 160;  // tracks: segments of at most 160 points per track
  lv_obj_t* tline[2][kTrkSeg] = {};
  lv_point_t tpts[2][kTrkSeg][kTrkPts] = {};
  static constexpr int kCacheMarks = 30;  // geocaches in the view (the target always included)
  lv_obj_t* cdot[kCacheMarks] = {};
  lv_obj_t* clab[kCacheMarks] = {};
  lv_obj_t* cnav = nullptr;  // line from own position to the target
  lv_point_t cnav_pts[2] = {};
  lv_obj_t* harrow = nullptr;  // arrow in the direction of travel on own position
  lv_point_t harrow_pts[4] = {};
  lv_obj_t* mp = nullptr;
  lv_obj_t* mimg[kMapImgs] = {};
  lv_img_dsc_t mdsc[kMapImgs] = {};
  lv_obj_t* mdot[kMapMarks] = {};
  lv_obj_t* mlab[kMapMarks] = {};
  lv_obj_t* mapinfo = nullptr;  // zoom and coordinates
  lv_obj_t* mattr = nullptr;   // "Kortdata © OpenStreetMap"
  lv_obj_t* mbtn[4] = {};      // touch buttons: zoom in, zoom out, center on GPS, menu
  static constexpr int kLocs = 16;  // bubbles with a location (tap = show/save)
  lv_obj_t* advbtn = nullptr;  // "Send advert" under a MeshCore DM without a receipt
  lv_obj_t* locobj[kLocs] = {};
  double loclat[kLocs] = {}, loclon[kLocs] = {};
  int nlocs = 0;
  lv_obj_t* mcross[4] = {};    // crosshair in the middle of the map when it does not follow GPS (4 lines)
  lv_obj_t* mempty = nullptr;  // no maps on SD
  lv_obj_t* pqr = nullptr;      // QR code (Panel::qrText): small to the right of the list, large on the left
  int pqr_size = 0;
  char pqr_text[320] = "";      // the bug report's issue link is up to 287 characters
};

void AppUi::lvBuildChat() {
  LvChat* c = new LvChat;
  lvc_ = c;
  c->scr = lv_obj_create(nullptr);
  noStyle(c->scr);
  lv_obj_set_style_bg_color(c->scr, lv_color_black(), 0);
  lv_obj_set_flex_flow(c->scr, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_style_pad_row(c->scr, 0, 0);

  // The header (touch-first layout 11 Dec 2026): a back button over the whole height on the left, the
  // screen's title and on the right the time and unread elsewhere. It replaces the tab bar.
  c->tabs = lv_obj_create(c->scr);
  noStyle(c->tabs);
  lv_obj_set_size(c->tabs, kW, kTabH);
  lv_obj_set_style_bg_color(c->tabs, lv_color_hex(kColHdr), 0);
  lv_obj_set_style_bg_opa(c->tabs, LV_OPA_COVER, 0);
  lv_obj_set_style_border_side(c->tabs, LV_BORDER_SIDE_BOTTOM, 0);
  lv_obj_set_style_border_color(c->tabs, lv_color_hex(kColLine), 0);
  lv_obj_set_style_border_width(c->tabs, 1, 0);
  lv_obj_set_style_pad_left(c->tabs, 5, 0);
  lv_obj_set_style_pad_right(c->tabs, 8, 0);
  lv_obj_set_style_pad_column(c->tabs, 4, 0);
  lv_obj_set_flex_flow(c->tabs, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(c->tabs, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  // The back button: drawn as a 42 x 28 button; its touch field is the whole kBackW + 8 px (lvTap).
  c->hback = lv_label_create(c->tabs);
  lv_obj_set_size(c->hback, kBackW - 10, kTabH - 9);
  lv_obj_set_style_text_font(c->hback, &dm_font_14, 0);
  lv_obj_set_style_text_color(c->hback, lv_color_white(), 0);
  lv_obj_set_style_text_align(c->hback, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_set_style_pad_top(c->hback, 6, 0);
  lv_obj_set_style_bg_color(c->hback, lv_color_hex(kColTile), 0);
  lv_obj_set_style_bg_opa(c->hback, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(c->hback, 8, 0);
  lv_obj_set_style_border_color(c->hback, lv_color_hex(0x3A4354), 0);
  lv_obj_set_style_border_width(c->hback, 1, 0);
  lv_label_set_text(c->hback, LV_SYMBOL_LEFT);
  c->htitle = lv_label_create(c->tabs);
  lv_obj_set_flex_grow(c->htitle, 1);
  lv_obj_set_style_text_font(c->htitle, &dm_font_20, 0);
  lv_obj_set_style_text_color(c->htitle, lv_color_white(), 0);
  lv_obj_set_style_pad_left(c->htitle, 6, 0);
  lv_obj_set_style_radius(c->htitle, 6, 0);
  lv_label_set_long_mode(c->htitle, LV_LABEL_LONG_DOT);
  c->hinfo = lv_label_create(c->tabs);
  lv_obj_set_style_text_font(c->hinfo, &dm_font_14, 0);
  lv_obj_set_style_text_color(c->hinfo, lv_color_hex(kColMuted), 0);

  // The thin status bar (main screens): the screen's name (or a short note) | MC MT GPS battery time.
  c->stat = lv_obj_create(c->scr);
  noStyle(c->stat);
  lv_obj_set_size(c->stat, kW, kStatH);
  lv_obj_set_style_bg_color(c->stat, lv_color_hex(0x0E1116), 0);
  lv_obj_set_style_bg_opa(c->stat, LV_OPA_COVER, 0);
  lv_obj_set_style_border_side(c->stat, LV_BORDER_SIDE_BOTTOM, 0);
  lv_obj_set_style_border_color(c->stat, lv_color_hex(0x222834), 0);
  lv_obj_set_style_border_width(c->stat, 1, 0);
  lv_obj_set_style_pad_left(c->stat, 9, 0);
  lv_obj_set_style_pad_right(c->stat, 7, 0);
  lv_obj_set_style_pad_column(c->stat, 7, 0);
  lv_obj_set_flex_flow(c->stat, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(c->stat, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  c->st_title = lv_label_create(c->stat);
  lv_obj_set_flex_grow(c->st_title, 1);
  lv_obj_set_style_text_font(c->st_title, &dm_font_14, 0);
  lv_obj_set_style_text_color(c->st_title, lv_color_white(), 0);
  lv_label_set_long_mode(c->st_title, LV_LABEL_LONG_DOT);
  for (lv_obj_t** l : {&c->st_mc, &c->st_mt, &c->st_gps, &c->st_bat, &c->st_time}) {
    *l = lv_label_create(c->stat);
    lv_obj_set_style_text_font(*l, &dm_font_12, 0);
    lv_obj_set_style_text_color(*l, lv_color_white(), 0);
  }
  lv_obj_set_style_text_font(c->st_gps, &dm_font_14, 0);  // the symbols (montserrat fallback)
  lv_obj_set_style_text_font(c->st_bat, &dm_font_14, 0);
  lv_obj_set_style_text_font(c->st_time, &dm_font_14, 0);
  lv_label_set_text(c->st_mc, "MC");
  lv_label_set_text(c->st_mt, "MT");
  lv_label_set_text(c->st_gps, LV_SYMBOL_GPS);
  lv_obj_add_flag(c->stat, LV_OBJ_FLAG_HIDDEN);

  // The conversation's name (or a short message such as "sent").
  c->title = lv_label_create(c->scr);
  lv_obj_set_width(c->title, kW);
  lv_obj_set_style_bg_color(c->title, c565(0x2945), 0);
  lv_obj_set_style_bg_opa(c->title, LV_OPA_COVER, 0);
  lv_obj_set_style_pad_hor(c->title, 8, 0);
  lv_obj_set_style_pad_ver(c->title, 4, 0);
  lv_obj_set_style_text_font(c->title, &dm_font_14, 0);
  lv_label_set_long_mode(c->title, LV_LABEL_LONG_DOT);

  // Beskederne.
  c->list = lv_obj_create(c->scr);
  noStyle(c->list);
  lv_obj_add_flag(c->list, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_width(c->list, kW);
  lv_obj_set_flex_grow(c->list, 1);
  lv_obj_set_style_bg_color(c->list, lv_color_black(), 0);
  lv_obj_set_style_pad_hor(c->list, 5, 0);
  lv_obj_set_style_pad_ver(c->list, 4, 0);
  lv_obj_set_style_pad_row(c->list, 5, 0);
  lv_obj_set_flex_flow(c->list, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_scroll_dir(c->list, LV_DIR_VER);
  lv_obj_set_scrollbar_mode(c->list, LV_SCROLLBAR_MODE_AUTO);

  // Contacts (hidden when Chat is shown).
  c->clist = lv_obj_create(c->scr);
  noStyle(c->clist);
  lv_obj_set_width(c->clist, kW);
  lv_obj_set_flex_grow(c->clist, 1);
  lv_obj_set_style_bg_color(c->clist, lv_color_black(), 0);
  lv_obj_set_style_pad_ver(c->clist, 3, 0);
  lv_obj_set_flex_flow(c->clist, LV_FLEX_FLOW_COLUMN);
  // Tall rows (44 px, one tap opens the DM): avatar | name + MC/MT tag over hops/age | unread.
  for (int r = 0; r < kCRows; ++r) {
    lv_obj_t* row = lv_obj_create(c->clist);
    noStyle(row);
    lv_obj_set_size(row, kW, kCRowH);
    lv_obj_set_style_pad_hor(row, 8, 0);
    lv_obj_set_style_pad_column(row, 8, 0);
    lv_obj_set_style_bg_color(row, c565(color::Select), 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_side(row, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_color(row, lv_color_hex(kColLine), 0);
    lv_obj_set_style_border_width(row, 1, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    c->cav[r] = lv_label_create(row);
    lv_obj_set_size(c->cav[r], 32, 32);
    lv_obj_set_style_radius(c->cav[r], LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(c->cav[r], LV_OPA_COVER, 0);
    lv_obj_set_style_text_font(c->cav[r], &dm_font_16, 0);
    lv_obj_set_style_text_color(c->cav[r], lv_color_black(), 0);
    lv_obj_set_style_text_align(c->cav[r], LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_pad_top(c->cav[r], 7, 0);
    lv_obj_t* col = lv_obj_create(row);
    noStyle(col);
    lv_obj_set_style_bg_opa(col, LV_OPA_TRANSP, 0);
    lv_obj_set_height(col, LV_SIZE_CONTENT);
    lv_obj_set_flex_grow(col, 1);
    lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
    lv_obj_t* top = lv_obj_create(col);
    noStyle(top);
    lv_obj_set_style_bg_opa(top, LV_OPA_TRANSP, 0);
    lv_obj_set_size(top, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_pad_column(top, 6, 0);
    lv_obj_set_flex_flow(top, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(top, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    c->cname[r] = lv_label_create(top);
    lv_obj_set_style_text_font(c->cname[r], &dm_font_16, 0);
    lv_obj_set_style_max_width(c->cname[r], 190, 0);
    lv_label_set_long_mode(c->cname[r], LV_LABEL_LONG_DOT);
    c->ctag[r] = lv_label_create(top);
    c->cinfo[r] = lv_label_create(col);
    lv_obj_set_width(c->cinfo[r], LV_PCT(100));
    lv_obj_set_style_text_font(c->cinfo[r], &dm_font_12, 0);
    lv_label_set_long_mode(c->cinfo[r], LV_LABEL_LONG_DOT);
    c->cbadge[r] = lv_label_create(row);
    pillStyle(c->cbadge[r], 0x000000, kColMt);
    lv_obj_set_style_radius(c->cbadge[r], 9, 0);
    lv_obj_set_style_pad_hor(c->cbadge[r], 6, 0);
    c->crow[r] = row;
  }
  c->cempty = lv_label_create(c->clist);
  lv_obj_set_width(c->cempty, LV_PCT(100));
  lv_obj_set_style_text_color(c->cempty, c565(color::Gray), 0);
  lv_obj_set_style_text_align(c->cempty, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_set_style_pad_top(c->cempty, 30, 0);
  setText(c->cempty, "No contacts yet.\nWaiting for adverts from other nodes.");
  lv_obj_add_flag(c->clist, LV_OBJ_FLAG_HIDDEN);

  // Channels (hidden when Chat/Contact is shown).
  c->klist = lv_obj_create(c->scr);
  noStyle(c->klist);
  lv_obj_set_width(c->klist, kW);
  lv_obj_set_flex_grow(c->klist, 1);
  lv_obj_set_style_bg_color(c->klist, lv_color_black(), 0);
  lv_obj_set_style_pad_top(c->klist, 2, 0);
  lv_obj_set_flex_flow(c->klist, LV_FLEX_FLOW_COLUMN);
  // Tall rows (34 px, one tap opens the channel): MC/MT tag | name | unread | packets and age.
  for (int r = 0; r < kKRows; ++r) {
    lv_obj_t* row = lv_obj_create(c->klist);
    noStyle(row);
    lv_obj_set_size(row, kW, kKRowH);
    lv_obj_set_style_pad_hor(row, 8, 0);
    lv_obj_set_style_pad_column(row, 8, 0);
    lv_obj_set_style_bg_color(row, c565(color::Select), 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_side(row, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_color(row, lv_color_hex(kColLine), 0);
    lv_obj_set_style_border_width(row, 1, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    c->knet[r] = lv_label_create(row);
    c->kname[r] = lv_label_create(row);
    lv_obj_set_flex_grow(c->kname[r], 1);
    lv_obj_set_style_text_font(c->kname[r], &dm_font_16, 0);
    lv_label_set_long_mode(c->kname[r], LV_LABEL_LONG_DOT);
    c->kunread[r] = lv_label_create(row);
    pillStyle(c->kunread[r], 0x000000, kColMt);
    lv_obj_set_style_radius(c->kunread[r], 9, 0);
    lv_obj_set_style_pad_hor(c->kunread[r], 6, 0);
    c->kinfo[r] = lv_label_create(row);
    lv_obj_set_style_text_font(c->kinfo[r], &dm_font_12, 0);
    lv_obj_set_style_text_align(c->kinfo[r], LV_TEXT_ALIGN_RIGHT, 0);
    c->krow[r] = row;
  }
  c->kdetail = lv_label_create(c->scr);
  lv_obj_set_width(c->kdetail, kW);
  lv_obj_set_style_pad_hor(c->kdetail, 6, 0);
  lv_obj_set_style_pad_ver(c->kdetail, 1, 0);
  lv_obj_set_style_text_font(c->kdetail, &dm_font_12, 0);
  lv_label_set_long_mode(c->kdetail, LV_LABEL_LONG_DOT);
  lv_obj_add_flag(c->klist, LV_OBJ_FLAG_HIDDEN);
  lv_obj_add_flag(c->kdetail, LV_OBJ_FLAG_HIDDEN);

  // Settings: rows, explanation, help line and the buttons Save / Cancel.
  c->sp = lv_obj_create(c->scr);
  noStyle(c->sp);
  lv_obj_set_width(c->sp, kW);
  lv_obj_set_flex_grow(c->sp, 1);
  lv_obj_set_style_bg_color(c->sp, lv_color_black(), 0);
  lv_obj_set_flex_flow(c->sp, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_style_pad_top(c->sp, 2, 0);
  // The rows in a container with a fixed height, so the explanation and buttons always stay in the same
  // place (empty rows are only 6 px; without the container the bottom jumped up and down).
  lv_obj_t* rows = lv_obj_create(c->sp);
  noStyle(rows);
  lv_obj_set_size(rows, kW, kSRows * kSRowH);
  lv_obj_set_style_bg_opa(rows, LV_OPA_TRANSP, 0);
  lv_obj_set_flex_flow(rows, LV_FLEX_FLOW_COLUMN);
  for (int r = 0; r < kSRows; ++r) {
    lv_obj_t* row = lv_obj_create(rows);
    noStyle(row);
    lv_obj_set_size(row, kW, kSRowH);
    lv_obj_set_style_pad_hor(row, 5, 0);
    lv_obj_set_style_pad_column(row, 6, 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    c->slab[r] = lv_label_create(row);
    lv_obj_set_style_text_font(c->slab[r], &dm_font_14, 0);
    lv_obj_set_flex_grow(c->slab[r], 1);
    lv_label_set_long_mode(c->slab[r], LV_LABEL_LONG_DOT);
    c->sval[r] = lv_label_create(row);
    lv_obj_set_style_text_font(c->sval[r], &dm_font_14, 0);
    lv_obj_set_style_max_width(c->sval[r], 170, 0);
    lv_label_set_long_mode(c->sval[r], LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(c->sval[r], LV_TEXT_ALIGN_RIGHT, 0);
    c->srow[r] = row;
  }
  c->shelp = lv_label_create(c->sp);
  lv_obj_set_size(c->shelp, kW, 50);  // 3 lines + room for the help line
  lv_obj_set_style_pad_hor(c->shelp, 6, 0);
  lv_obj_set_style_pad_top(c->shelp, 3, 0);
  lv_obj_set_style_text_font(c->shelp, &dm_font_12, 0);
  lv_label_set_long_mode(c->shelp, LV_LABEL_LONG_WRAP);
  c->shint = lv_label_create(c->sp);
  lv_obj_set_width(c->shint, kW);
  lv_obj_set_style_pad_hor(c->shint, 6, 0);
  lv_obj_set_style_text_font(c->shint, &dm_font_12, 0);
  lv_label_set_long_mode(c->shint, LV_LABEL_LONG_DOT);
  lv_obj_t* bt = lv_obj_create(c->sp);
  noStyle(bt);
  lv_obj_set_size(bt, kW, 24);
  lv_obj_set_style_bg_opa(bt, LV_OPA_TRANSP, 0);
  lv_obj_set_flex_flow(bt, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(bt, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  for (int b = 0; b < 2; ++b) {
    lv_obj_t* l = lv_label_create(bt);
    lv_obj_set_width(l, 120);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(l, &dm_font_14, 0);
    lv_obj_set_style_radius(l, 6, 0);
    lv_obj_set_style_border_width(l, 1, 0);
    lv_obj_set_style_pad_ver(l, 1, 0);  // the button (about 20 px) must fit in the row
    lv_obj_set_style_bg_color(l, c565(color::Select), 0);
    setText(l, b == 0 ? "Save" : "Cancel");
    c->sbtn[b] = l;
  }
  lv_obj_add_flag(c->sp, LV_OBJ_FLAG_HIDDEN);

  // Settings, touch first: the page (filled by lvDrawSettings) and the Save bar floating at the bottom.
  c->sx = lv_obj_create(c->scr);
  noStyle(c->sx);
  lv_obj_add_flag(c->sx, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_width(c->sx, kW);
  lv_obj_set_flex_grow(c->sx, 1);
  lv_obj_set_style_bg_color(c->sx, lv_color_black(), 0);
  lv_obj_set_style_pad_hor(c->sx, 6, 0);
  lv_obj_set_style_pad_ver(c->sx, 6, 0);
  lv_obj_set_style_pad_row(c->sx, 6, 0);
  lv_obj_set_flex_flow(c->sx, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_scroll_dir(c->sx, LV_DIR_VER);
  lv_obj_set_scrollbar_mode(c->sx, LV_SCROLLBAR_MODE_AUTO);
  lv_obj_add_flag(c->sx, LV_OBJ_FLAG_HIDDEN);
  c->sbar = lv_obj_create(c->scr);
  noStyle(c->sbar);
  lv_obj_add_flag(c->sbar, LV_OBJ_FLAG_FLOATING);
  lv_obj_set_size(c->sbar, kW, 42);
  lv_obj_align(c->sbar, LV_ALIGN_BOTTOM_MID, 0, 0);
  lv_obj_set_style_bg_color(c->sbar, lv_color_hex(kColHdr), 0);
  lv_obj_set_style_bg_opa(c->sbar, LV_OPA_COVER, 0);
  lv_obj_set_style_border_side(c->sbar, LV_BORDER_SIDE_TOP, 0);
  lv_obj_set_style_border_color(c->sbar, lv_color_hex(kColMt), 0);
  lv_obj_set_style_border_width(c->sbar, 2, 0);
  lv_obj_set_style_pad_hor(c->sbar, 6, 0);
  lv_obj_set_style_pad_column(c->sbar, 6, 0);
  lv_obj_set_flex_flow(c->sbar, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(c->sbar, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  c->sbar_lab = lv_label_create(c->sbar);
  lv_obj_set_flex_grow(c->sbar_lab, 1);
  lv_obj_set_style_text_font(c->sbar_lab, &dm_font_14, 0);
  lv_label_set_long_mode(c->sbar_lab, LV_LABEL_LONG_DOT);
  for (int b = 0; b < 2; ++b) {
    lv_obj_t* l = lv_label_create(c->sbar);
    lv_obj_set_size(l, 76, 32);
    lv_obj_set_style_text_font(l, &dm_font_14, 0);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_pad_top(l, 7, 0);
    lv_obj_set_style_radius(l, 8, 0);
    lv_obj_set_style_bg_opa(l, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(l, lv_color_hex(0x00FFFF), 0);
    setText(l, b == 0 ? "Cancel" : "Save");
    c->sbar_btn[b] = l;
  }
  lv_obj_set_style_bg_color(c->sbar_btn[0], lv_color_hex(kColTile), 0);
  lv_obj_set_style_text_color(c->sbar_btn[0], lv_color_white(), 0);
  lv_obj_set_style_bg_color(c->sbar_btn[1], lv_color_hex(kColMt), 0);
  lv_obj_set_style_text_color(c->sbar_btn[1], lv_color_black(), 0);
  lv_obj_add_flag(c->sbar, LV_OBJ_FLAG_HIDDEN);

  // Subscreen with a data model, in the same style as Settings.
  c->pp = lv_obj_create(c->scr);
  noStyle(c->pp);
  lv_obj_set_width(c->pp, kW);
  lv_obj_set_flex_grow(c->pp, 1);
  lv_obj_set_style_bg_color(c->pp, lv_color_black(), 0);
  lv_obj_set_flex_flow(c->pp, LV_FLEX_FLOW_COLUMN);
  {
    lv_obj_t* tb = lv_obj_create(c->pp);  // title on the left, time on the right
    c->ptb = tb;
    noStyle(tb);
    lv_obj_set_size(tb, kW, kPTitleH);
    lv_obj_set_style_bg_color(tb, c565(0x2945), 0);
    lv_obj_set_style_pad_hor(tb, 6, 0);
    lv_obj_set_flex_flow(tb, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(tb, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    c->ptitle = lv_label_create(tb);
    lv_obj_set_style_text_font(c->ptitle, &dm_font_14, 0);
    lv_obj_set_style_text_color(c->ptitle, lv_color_white(), 0);
    lv_obj_set_flex_grow(c->ptitle, 1);
    c->ptime = lv_label_create(tb);
    lv_obj_set_style_text_font(c->ptime, &dm_font_12, 0);
    lv_obj_set_style_text_color(c->ptime, c565(color::Gray), 0);
  }
  c->pstat = lv_label_create(c->pp);
  lv_obj_set_size(c->pstat, kW, 17);
  lv_obj_set_style_pad_hor(c->pstat, 6, 0);
  lv_obj_set_style_pad_top(c->pstat, 1, 0);
  lv_obj_set_style_text_font(c->pstat, &dm_font_14, 0);
  lv_label_set_long_mode(c->pstat, LV_LABEL_LONG_DOT);
  c->pstat2 = lv_label_create(c->pp);
  lv_obj_set_size(c->pstat2, kW, 16);
  lv_obj_set_style_pad_hor(c->pstat2, 6, 0);
  lv_obj_set_style_text_font(c->pstat2, &dm_font_12, 0);
  lv_obj_set_style_text_color(c->pstat2, c565(color::Gray), 0);
  lv_label_set_long_mode(c->pstat2, LV_LABEL_LONG_DOT);
  c->plist = lv_obj_create(c->pp);  // fixed height, so the note and help stay in the same place
  noStyle(c->plist);
  lv_obj_set_size(c->plist, kW, AppUi::kPanelRows * kSRowH);
  lv_obj_set_style_bg_opa(c->plist, LV_OPA_TRANSP, 0);
  lv_obj_set_flex_flow(c->plist, LV_FLEX_FLOW_COLUMN);
  for (int r = 0; r < AppUi::kPanelRows; ++r) {
    lv_obj_t* row = lv_obj_create(c->plist);
    noStyle(row);
    lv_obj_set_size(row, kW, kSRowH);
    lv_obj_set_style_pad_hor(row, 5, 0);
    lv_obj_set_style_pad_column(row, 6, 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    c->plab[r] = lv_label_create(row);
    lv_obj_set_style_text_font(c->plab[r], &dm_font_14, 0);
    lv_obj_set_flex_grow(c->plab[r], 1);
    lv_label_set_long_mode(c->plab[r], LV_LABEL_LONG_DOT);
    c->pval[r] = lv_label_create(row);
    lv_obj_set_style_text_font(c->pval[r], &dm_font_12, 0);
    lv_obj_set_style_max_width(c->pval[r], 150, 0);
    lv_label_set_long_mode(c->pval[r], LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(c->pval[r], LV_TEXT_ALIGN_RIGHT, 0);
    c->prow[r] = row;
  }
  c->pnote = lv_label_create(c->pp);
  lv_obj_set_width(c->pnote, kW);
  lv_obj_set_style_pad_hor(c->pnote, 6, 0);
  lv_obj_set_style_pad_top(c->pnote, 2, 0);
  lv_obj_set_style_text_font(c->pnote, &dm_font_12, 0);
  lv_label_set_long_mode(c->pnote, LV_LABEL_LONG_DOT);
  c->pbottom = lv_label_create(c->pp);  // help or input (yellow)
  lv_obj_set_width(c->pbottom, kW);
  lv_obj_set_style_pad_hor(c->pbottom, 6, 0);
  lv_obj_set_style_pad_ver(c->pbottom, 3, 0);
  lv_obj_set_style_text_font(c->pbottom, &dm_font_12, 0);
  lv_label_set_long_mode(c->pbottom, LV_LABEL_LONG_DOT);
  lv_obj_set_style_bg_color(c->pbottom, c565(color::Yellow), 0);
  // Text to the right of a large QR code (floats; placed in lvDrawPanel).
  for (lv_obj_t*& l : c->pside) {
    l = lv_label_create(c->pp);
    lv_obj_add_flag(l, LV_OBJ_FLAG_IGNORE_LAYOUT);
    lv_obj_set_style_text_font(l, &dm_font_12, 0);
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    lv_obj_add_flag(l, LV_OBJ_FLAG_HIDDEN);
  }
  lv_obj_add_flag(c->pp, LV_OBJ_FLAG_HIDDEN);

  // The map: a canvas below the tab bar; tiles and markers are placed freely (no flex).
  c->mp = lv_obj_create(c->scr);
  noStyle(c->mp);
  lv_obj_set_width(c->mp, kW);
  lv_obj_set_flex_grow(c->mp, 1);
  lv_obj_set_style_bg_color(c->mp, c565(0xC618), 0);  // gray where there is no tile
  lv_obj_set_style_bg_opa(c->mp, LV_OPA_COVER, 0);
  for (int i = 0; i < LvChat::kMapImgs; ++i) {
    lv_img_dsc_t& ds = c->mdsc[i];
    ds.header.cf = LV_IMG_CF_TRUE_COLOR;
    ds.header.always_zero = 0;
    ds.header.w = MapView::kTile;
    ds.header.h = MapView::kTile;
    ds.data_size = MapView::kTile * MapView::kTile * 2;
    ds.data = nullptr;
    lv_obj_t* im = lv_img_create(c->mp);
    lv_obj_add_flag(im, LV_OBJ_FLAG_IGNORE_LAYOUT);
    lv_obj_add_flag(im, LV_OBJ_FLAG_HIDDEN);
    c->mimg[i] = im;
  }
  // Tracks: lines above the tiles and below the points (0 = the recording, red; 1 = shown track, violet).
  for (int k = 0; k < 2; ++k)
    for (int s = 0; s < LvChat::kTrkSeg; ++s) {
      lv_obj_t* l = lv_line_create(c->mp);
      lv_obj_add_flag(l, LV_OBJ_FLAG_IGNORE_LAYOUT);
      lv_obj_set_pos(l, 0, 0);
      lv_obj_set_style_line_width(l, 3, 0);
      lv_obj_set_style_line_rounded(l, true, 0);
      lv_obj_set_style_line_color(l, lv_color_hex(k == 0 ? 0xE00000 : 0x8020C0), 0);
      lv_obj_add_flag(l, LV_OBJ_FLAG_HIDDEN);
      c->tline[k][s] = l;
    }
  // Geocaches: navigation line and squares in the type's color (with the code at high zoom).
  c->cnav = lv_line_create(c->mp);
  lv_obj_add_flag(c->cnav, LV_OBJ_FLAG_IGNORE_LAYOUT);
  lv_obj_set_pos(c->cnav, 0, 0);
  lv_obj_set_style_line_width(c->cnav, 2, 0);
  lv_obj_set_style_line_color(c->cnav, lv_color_hex(0xFFB000), 0);
  lv_obj_set_style_line_dash_width(c->cnav, 6, 0);
  lv_obj_set_style_line_dash_gap(c->cnav, 4, 0);
  lv_obj_add_flag(c->cnav, LV_OBJ_FLAG_HIDDEN);
  c->harrow = lv_line_create(c->mp);
  lv_obj_add_flag(c->harrow, LV_OBJ_FLAG_IGNORE_LAYOUT);
  lv_obj_set_pos(c->harrow, 0, 0);
  lv_obj_set_style_line_width(c->harrow, 3, 0);
  lv_obj_set_style_line_rounded(c->harrow, true, 0);
  lv_obj_set_style_line_color(c->harrow, lv_color_hex(0x0060FF), 0);
  lv_obj_add_flag(c->harrow, LV_OBJ_FLAG_HIDDEN);
  for (int i = 0; i < LvChat::kCacheMarks; ++i) {
    lv_obj_t* d = lv_obj_create(c->mp);
    noStyle(d);
    lv_obj_add_flag(d, LV_OBJ_FLAG_IGNORE_LAYOUT);
    lv_obj_set_size(d, 11, 11);
    lv_obj_set_style_radius(d, 2, 0);
    lv_obj_set_style_border_width(d, 2, 0);
    lv_obj_set_style_border_color(d, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(d, LV_OPA_COVER, 0);
    lv_obj_add_flag(d, LV_OBJ_FLAG_HIDDEN);
    c->cdot[i] = d;
    lv_obj_t* l = lv_label_create(c->mp);
    lv_obj_add_flag(l, LV_OBJ_FLAG_IGNORE_LAYOUT);
    lv_obj_set_style_text_font(l, &dm_font_12, 0);
    lv_obj_set_style_text_color(l, lv_color_black(), 0);
    lv_obj_set_style_bg_color(l, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(l, LV_OPA_70, 0);
    lv_obj_set_style_pad_hor(l, 2, 0);
    lv_obj_add_flag(l, LV_OBJ_FLAG_HIDDEN);
    c->clab[i] = l;
  }
  for (int i = 0; i < LvChat::kMapMarks; ++i) {
    lv_obj_t* d = lv_obj_create(c->mp);
    noStyle(d);
    lv_obj_add_flag(d, LV_OBJ_FLAG_IGNORE_LAYOUT);
    lv_obj_set_size(d, 10, 10);
    lv_obj_set_style_radius(d, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(d, 2, 0);
    lv_obj_set_style_border_color(d, lv_color_white(), 0);
    lv_obj_add_flag(d, LV_OBJ_FLAG_HIDDEN);
    c->mdot[i] = d;
    lv_obj_t* l = lv_label_create(c->mp);
    lv_obj_add_flag(l, LV_OBJ_FLAG_IGNORE_LAYOUT);
    lv_obj_set_style_text_font(l, &dm_font_12, 0);
    lv_obj_set_style_bg_color(l, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(l, LV_OPA_60, 0);
    lv_obj_set_style_pad_hor(l, 2, 0);
    lv_obj_set_style_radius(l, 3, 0);
    lv_obj_add_flag(l, LV_OBJ_FLAG_HIDDEN);
    c->mlab[i] = l;
  }
  auto bar = [&](lv_align_t al) {
    lv_obj_t* l = lv_label_create(c->mp);
    lv_obj_add_flag(l, LV_OBJ_FLAG_IGNORE_LAYOUT);
    lv_obj_set_style_text_font(l, &dm_font_12, 0);
    lv_obj_set_style_text_color(l, lv_color_white(), 0);
    lv_obj_set_style_bg_color(l, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(l, LV_OPA_60, 0);
    lv_obj_set_style_pad_hor(l, 4, 0);
    lv_obj_set_style_pad_ver(l, 1, 0);
    lv_obj_align(l, al, 0, 0);
    return l;
  };
  c->mapinfo = bar(LV_ALIGN_TOP_LEFT);
  c->mattr = bar(LV_ALIGN_BOTTOM_LEFT);  // left: the buttons' column is on the right
  setText(c->mattr, "© OpenStreetMap contributors");  // ODbL-kildeangivelse
  {
    static const char* const kBtn[4] = {"+", "-", LV_SYMBOL_GPS, LV_SYMBOL_LIST};
    for (int i = 0; i < 4; ++i) {
      lv_obj_t* b = lv_label_create(c->mp);
      lv_obj_add_flag(b, LV_OBJ_FLAG_IGNORE_LAYOUT);
      // 40 px buttons, 44 px apart (four fit the 178 px between the status bar and the bottom bar).
      lv_obj_set_size(b, 40, 40);
      lv_obj_set_style_text_font(b, &dm_font_20, 0);
      lv_obj_set_style_text_color(b, lv_color_white(), 0);
      lv_obj_set_style_text_align(b, LV_TEXT_ALIGN_CENTER, 0);
      lv_obj_set_style_pad_top(b, 9, 0);
      lv_obj_set_style_bg_color(b, lv_color_hex(kColTile), 0);
      lv_obj_set_style_bg_opa(b, LV_OPA_80, 0);
      lv_obj_set_style_border_color(b, lv_color_hex(kColLine), 0);
      lv_obj_set_style_border_width(b, 1, 0);
      lv_obj_set_style_radius(b, 10, 0);
      lv_obj_align(b, LV_ALIGN_TOP_RIGHT, -6, 4 + i * 44);
      lv_label_set_text(b, kBtn[i]);
      c->mbtn[i] = b;
    }
    // Crosshair (wish 22 Nov 2026: thin, so you can aim precisely): four lines of 1 px with
    // a gap of 5 px around the center; the center = the coordinates in the info line.
    {
      constexpr int kLen = 12, kGap = 2;
      const int cx = kW / 2, cy = kMainH / 2;  // the map is always a main screen
      const int xs[4] = {cx - kGap - kLen, cx + kGap + 1, cx, cx};
      const int ys[4] = {cy, cy, cy - kGap - kLen, cy + kGap + 1};
      for (int i = 0; i < 4; ++i) {
        lv_obj_t* r = lv_obj_create(c->mp);
        noStyle(r);
        lv_obj_add_flag(r, LV_OBJ_FLAG_IGNORE_LAYOUT);
        lv_obj_set_size(r, i < 2 ? kLen : 1, i < 2 ? 1 : kLen);
        lv_obj_set_style_bg_color(r, lv_color_hex(0xD00000), 0);
        lv_obj_set_style_bg_opa(r, LV_OPA_COVER, 0);
        lv_obj_set_pos(r, xs[i], ys[i]);
        lv_obj_add_flag(r, LV_OBJ_FLAG_HIDDEN);
        c->mcross[i] = r;
      }
    }
  }
  c->mempty = lv_label_create(c->mp);
  lv_obj_add_flag(c->mempty, LV_OBJ_FLAG_IGNORE_LAYOUT);
  lv_obj_set_width(c->mempty, kW - 30);
  lv_obj_align(c->mempty, LV_ALIGN_CENTER, 0, 0);
  lv_obj_set_style_text_font(c->mempty, &dm_font_14, 0);
  lv_obj_set_style_text_color(c->mempty, lv_color_black(), 0);
  lv_label_set_long_mode(c->mempty, LV_LABEL_LONG_WRAP);
  setText(c->mempty,
                    "No maps on the SD card.\n\nPut a .pmtiles file in /dualmesh/maps/ (e.g. with Settings > System > SD as USB drive). Map packs are made with tools/maps/make_map.py.");
  lv_obj_add_flag(c->mp, LV_OBJ_FLAG_HIDDEN);

  // Special characters: a bar with the variants; the selected character is enlarged.
  c->varbar = lv_obj_create(c->scr);
  noStyle(c->varbar);
  lv_obj_set_size(c->varbar, kW, 34);
  lv_obj_set_style_bg_color(c->varbar, c565(color::Cyan), 0);
  lv_obj_set_flex_flow(c->varbar, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(c->varbar, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_END);
  lv_obj_set_style_pad_hor(c->varbar, 6, 0);
  lv_obj_set_style_pad_column(c->varbar, 2, 0);
  for (int i = 0; i < KeyMap::kMaxVariants; ++i) {
    lv_obj_t* v = lv_label_create(c->varbar);
    lv_obj_set_style_text_color(v, lv_color_black(), 0);
    lv_obj_set_style_text_align(v, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(v, 18);
    c->var[i] = v;
  }
  lv_obj_add_flag(c->varbar, LV_OBJ_FLAG_HIDDEN);

  // The emoji picker: 4 rows of 10, right above the input (the text can still be seen).
  c->emo = lv_obj_create(c->scr);
  noStyle(c->emo);
  lv_obj_set_size(c->emo, kW, AppUi::kEmoRows * 24 + 6);
  lv_obj_set_style_bg_color(c->emo, c565(0x2124), 0);
  lv_obj_set_style_bg_opa(c->emo, LV_OPA_COVER, 0);
  lv_obj_set_style_border_side(c->emo, LV_BORDER_SIDE_TOP, 0);
  lv_obj_set_style_border_width(c->emo, 1, 0);
  lv_obj_set_style_border_color(c->emo, c565(color::Gray), 0);
  lv_obj_set_style_pad_all(c->emo, 3, 0);
  lv_obj_set_flex_flow(c->emo, LV_FLEX_FLOW_ROW_WRAP);
  for (int i = 0; i < AppUi::kEmoCols * AppUi::kEmoRows; ++i) {
    lv_obj_t* l = lv_label_create(c->emo);
    lv_obj_set_size(l, 31, 24);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_pad_top(l, 4, 0);
    lv_obj_set_style_radius(l, 5, 0);
    lv_obj_set_style_bg_color(l, c565(color::Select), 0);
    lv_label_set_text(l, "");
    c->emocell[i] = l;
  }
  lv_obj_add_flag(c->emo, LV_OBJ_FLAG_HIDDEN);

  // Chats (12 Dec 2026): channels and DMs with the last message, newest first.
  c->chx = lv_obj_create(c->scr);
  noStyle(c->chx);
  lv_obj_set_width(c->chx, kW);
  lv_obj_set_flex_grow(c->chx, 1);
  lv_obj_set_style_bg_color(c->chx, lv_color_black(), 0);
  lv_obj_set_flex_flow(c->chx, LV_FLEX_FLOW_COLUMN);
  for (int r = 0; r < LvChat::kChRows; ++r) {
    lv_obj_t* row = lv_obj_create(c->chx);
    noStyle(row);
    lv_obj_set_size(row, kW, kChRowH);
    lv_obj_set_style_pad_hor(row, 8, 0);
    lv_obj_set_style_pad_column(row, 7, 0);
    lv_obj_set_style_bg_color(row, c565(color::Select), 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_side(row, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_color(row, lv_color_hex(0x222834), 0);
    lv_obj_set_style_border_width(row, 1, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_t* av = lv_label_create(row);
    lv_obj_set_size(av, 30, 30);
    lv_obj_set_style_bg_opa(av, LV_OPA_COVER, 0);
    lv_obj_set_style_text_font(av, &dm_font_14, 0);
    lv_obj_set_style_text_align(av, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_pad_top(av, 7, 0);
    lv_obj_t* col = lv_obj_create(row);
    noStyle(col);
    lv_obj_set_style_bg_opa(col, LV_OPA_TRANSP, 0);
    lv_obj_set_height(col, LV_SIZE_CONTENT);
    lv_obj_set_flex_grow(col, 1);
    lv_obj_set_style_pad_row(col, 1, 0);
    lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
    for (int line = 0; line < 2; ++line) {
      lv_obj_t* ln = lv_obj_create(col);
      noStyle(ln);
      lv_obj_set_style_bg_opa(ln, LV_OPA_TRANSP, 0);
      lv_obj_set_size(ln, LV_PCT(100), LV_SIZE_CONTENT);
      lv_obj_set_style_pad_column(ln, 5, 0);
      lv_obj_set_flex_flow(ln, LV_FLEX_FLOW_ROW);
      lv_obj_set_flex_align(ln, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
      if (line == 0) {
        c->chname[r] = lv_label_create(ln);
        lv_obj_set_style_text_font(c->chname[r], &dm_font_16, 0);
        lv_obj_set_style_text_color(c->chname[r], lv_color_white(), 0);
        lv_obj_set_style_max_width(c->chname[r], 175, 0);
        lv_label_set_long_mode(c->chname[r], LV_LABEL_LONG_DOT);
        c->chtag[r] = lv_label_create(ln);
        lv_obj_t* sp = lv_obj_create(ln);  // pushes the time to the right
        noStyle(sp);
        lv_obj_set_style_bg_opa(sp, LV_OPA_TRANSP, 0);
        lv_obj_set_size(sp, 1, 1);
        lv_obj_set_flex_grow(sp, 1);
        c->chtime[r] = lv_label_create(ln);
        lv_obj_set_style_text_font(c->chtime[r], &dm_font_12, 0);
        lv_obj_set_style_text_color(c->chtime[r], lv_color_hex(kColMuted), 0);
      } else {
        c->chprev[r] = lv_label_create(ln);
        lv_obj_set_flex_grow(c->chprev[r], 1);
        lv_obj_set_style_text_font(c->chprev[r], &dm_font_12, 0);
        lv_label_set_long_mode(c->chprev[r], LV_LABEL_LONG_DOT);
        lv_obj_set_height(c->chprev[r], 15);
        c->chbadge[r] = lv_label_create(ln);
        pillStyle(c->chbadge[r], 0x000000, kColMt);
        lv_obj_set_style_radius(c->chbadge[r], 8, 0);
        lv_obj_set_style_pad_hor(c->chbadge[r], 5, 0);
        lv_obj_set_style_text_font(c->chbadge[r], &dm_font_12, 0);
      }
    }
    c->chav[r] = av;
    c->chrow[r] = row;
  }
  lv_obj_add_flag(c->chx, LV_OBJ_FLAG_HIDDEN);

  // Home's dashboard (12 Dec 2026): the two networks, the newest message, GPS and SOS.
  c->hm = lv_obj_create(c->scr);
  noStyle(c->hm);
  lv_obj_set_width(c->hm, kW);
  lv_obj_set_flex_grow(c->hm, 1);
  lv_obj_set_style_bg_color(c->hm, lv_color_black(), 0);
  {
    // x, y, w, h of each card inside the 178 px between the bars.
    static const int16_t kCard[AppUi::kHomeTiles][4] = {
        {6, 5, 151, 52}, {163, 5, 151, 52}, {6, 62, 308, 48}, {6, 115, 213, 58}, {224, 115, 90, 58}};
    for (int i = 0; i < kHomeTiles; ++i) {
      lv_obj_t* t = lv_obj_create(c->hm);
      noStyle(t);
      lv_obj_add_flag(t, LV_OBJ_FLAG_IGNORE_LAYOUT);
      lv_obj_set_pos(t, kCard[i][0], kCard[i][1]);
      lv_obj_set_size(t, kCard[i][2], kCard[i][3]);
      lv_obj_set_style_radius(t, 9, 0);
      lv_obj_set_style_bg_color(t, lv_color_hex(i == 4 ? 0x2A1416 : kColTile), 0);
      lv_obj_set_style_bg_opa(t, LV_OPA_COVER, 0);
      lv_obj_set_style_border_width(t, 1, 0);
      lv_obj_set_style_border_color(t, lv_color_hex(i == 4 ? 0x7A2E34 : kColLine), 0);
      lv_obj_set_style_pad_hor(t, 8, 0);
      lv_obj_set_style_pad_ver(t, 5, 0);
      lv_obj_t* l1 = lv_label_create(t);
      lv_obj_set_style_text_font(l1, i == 4 ? &dm_font_20 : i == 2 ? &dm_font_12 : &dm_font_16, 0);
      lv_obj_set_size(l1, i == 4 ? kCard[i][2] - 16 : kCard[i][2] - 60, i == 4 ? 24 : i == 2 ? 15 : 20);
      lv_label_set_long_mode(l1, LV_LABEL_LONG_DOT);
      lv_obj_t* l2 = lv_label_create(t);
      lv_obj_set_size(l2, kCard[i][2] - 16, i == 2 ? 18 : 15);  // one line (LONG_DOT needs a height)
      lv_obj_set_style_text_font(l2, i == 2 ? &dm_font_14 : &dm_font_12, 0);
      lv_obj_set_style_text_color(l2, lv_color_hex(kColMuted), 0);
      lv_label_set_long_mode(l2, LV_LABEL_LONG_DOT);
      lv_obj_align(l2, LV_ALIGN_BOTTOM_LEFT, 0, 0);
      if (i == 4) {  // SOS: centered
        lv_obj_set_style_text_align(l1, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_align(l2, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_color(l1, lv_color_hex(0xFFB4B4), 0);
      }
      lv_obj_t* pl = lv_label_create(t);
      lv_obj_align(pl, LV_ALIGN_TOP_RIGHT, 0, 0);
      lv_obj_set_style_text_font(pl, &dm_font_12, 0);
      if (i < 2) {
        pillStyle(pl, 0x0E1116, 0x3DD68C);
        lv_obj_set_style_radius(pl, 4, 0);
        lv_obj_set_style_pad_hor(pl, 4, 0);
      } else {
        lv_obj_set_style_text_color(pl, lv_color_hex(kColMuted), 0);
      }
      if (i >= 3) lv_obj_add_flag(pl, LV_OBJ_FLAG_HIDDEN);
      c->hcard[i] = t;
      c->hl1[i] = l1;
      c->hl2[i] = l2;
      c->hpill[i] = pl;
    }
  }
  lv_obj_add_flag(c->hm, LV_OBJ_FLAG_HIDDEN);

  // Quick replies (only in Chat with an empty field): tap = send at once.
  c->qrow = lv_obj_create(c->scr);
  noStyle(c->qrow);
  lv_obj_set_size(c->qrow, kW, kQuickH);
  lv_obj_set_style_bg_color(c->qrow, lv_color_black(), 0);
  lv_obj_set_style_pad_hor(c->qrow, 6, 0);
  lv_obj_set_style_pad_column(c->qrow, 6, 0);
  lv_obj_set_flex_flow(c->qrow, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(c->qrow, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  // Up to 6 replies are wider than the screen: the row scrolls sideways with the finger (quick_scroll_).
  lv_obj_add_flag(c->qrow, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_scroll_dir(c->qrow, LV_DIR_HOR);
  lv_obj_set_scrollbar_mode(c->qrow, LV_SCROLLBAR_MODE_OFF);
  for (int i = 0; i < AppUi::kQuick; ++i) {
    lv_obj_t* l = lv_label_create(c->qrow);
    pillStyle(l, 0xE8ECF2, kColTile);
    lv_obj_set_style_text_font(l, &dm_font_14, 0);
    lv_obj_set_style_radius(l, 13, 0);
    lv_obj_set_style_pad_hor(l, 12, 0);
    lv_obj_set_style_pad_ver(l, 5, 0);
    lv_obj_set_style_border_color(l, lv_color_hex(kColLine), 0);
    lv_obj_set_style_border_width(l, 1, 0);
    c->qbtn[i] = l;
  }
  lv_obj_add_flag(c->qrow, LV_OBJ_FLAG_HIDDEN);

  // Input (or a gray help line), with the emoji icon in front and the Send button after.
  c->inrow = lv_obj_create(c->scr);
  noStyle(c->inrow);
  lv_obj_set_size(c->inrow, kW, LV_SIZE_CONTENT);
  lv_obj_set_style_bg_color(c->inrow, c565(0x18C3), 0);
  lv_obj_set_style_bg_opa(c->inrow, LV_OPA_COVER, 0);
  lv_obj_set_flex_flow(c->inrow, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(c->inrow, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_pad_ver(c->inrow, 3, 0);
  lv_obj_set_style_pad_right(c->inrow, 4, 0);
  lv_obj_set_style_min_height(c->inrow, 36, 0);
  c->emobtn = lv_label_create(c->inrow);
  lv_obj_set_size(c->emobtn, 32, 30);
  lv_obj_set_style_text_align(c->emobtn, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_set_style_pad_top(c->emobtn, 7, 0);
  lv_obj_set_style_radius(c->emobtn, 5, 0);
  lv_obj_set_style_bg_color(c->emobtn, c565(color::Select), 0);
  lv_obj_set_style_pad_left(c->inrow, 3, 0);
  lv_label_set_text(c->emobtn, "\xF0\x9F\x98\x80");  // 😀
  c->input = lv_label_create(c->inrow);
  lv_obj_set_flex_grow(c->input, 1);
  lv_obj_set_style_pad_hor(c->input, 6, 0);
  lv_obj_set_style_pad_ver(c->input, 5, 0);
  lv_label_set_long_mode(c->input, LV_LABEL_LONG_WRAP);
  c->sendbtn = lv_label_create(c->inrow);
  lv_obj_set_size(c->sendbtn, 58, 30);
  lv_obj_set_style_text_font(c->sendbtn, &dm_font_14, 0);
  lv_obj_set_style_text_align(c->sendbtn, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_set_style_pad_top(c->sendbtn, 6, 0);
  lv_obj_set_style_radius(c->sendbtn, 8, 0);
  lv_obj_set_style_bg_opa(c->sendbtn, LV_OPA_COVER, 0);
  setText(c->sendbtn, "Send");
  lv_obj_add_flag(c->sendbtn, LV_OBJ_FLAG_HIDDEN);

  // The bottom bar (main screens): five equal cells, icon over name; the current one is lit.
  c->nav = lv_obj_create(c->scr);
  noStyle(c->nav);
  lv_obj_set_size(c->nav, kW, kNavH);
  lv_obj_set_style_bg_color(c->nav, lv_color_hex(kColHdr), 0);
  lv_obj_set_style_bg_opa(c->nav, LV_OPA_COVER, 0);
  lv_obj_set_style_border_side(c->nav, LV_BORDER_SIDE_TOP, 0);
  lv_obj_set_style_border_color(c->nav, lv_color_hex(kColLine), 0);
  lv_obj_set_style_border_width(c->nav, 1, 0);
  {
    static const char* const kIcon[kNavItems] = {LV_SYMBOL_ENVELOPE, LV_SYMBOL_CALL, LV_SYMBOL_HOME,
                                                 LV_SYMBOL_GPS, LV_SYMBOL_SETTINGS};
    for (int i = 0; i < kNavItems; ++i) {
      lv_obj_t* cell = lv_obj_create(c->nav);
      noStyle(cell);
      lv_obj_add_flag(cell, LV_OBJ_FLAG_IGNORE_LAYOUT);
      lv_obj_set_pos(cell, i * kNavW, 0);
      lv_obj_set_size(cell, kNavW, kNavH);
      lv_obj_set_style_bg_color(cell, lv_color_hex(kColNavOn), 0);
      lv_obj_set_style_bg_opa(cell, LV_OPA_TRANSP, 0);
      lv_obj_set_style_border_side(cell, LV_BORDER_SIDE_TOP, 0);
      lv_obj_set_style_border_color(cell, lv_color_hex(kColMc), 0);
      lv_obj_set_style_border_width(cell, 0, 0);
      lv_obj_t* ic = lv_label_create(cell);
      lv_obj_set_style_text_font(ic, &dm_font_16, 0);
      lv_label_set_text(ic, kIcon[i]);
      lv_obj_align(ic, LV_ALIGN_TOP_MID, 0, 4);
      lv_obj_t* lb = lv_label_create(cell);
      lv_obj_set_style_text_font(lb, &dm_font_12, 0);
      lv_obj_align(lb, LV_ALIGN_BOTTOM_MID, 0, -2);
      lv_obj_t* bd = lv_label_create(cell);
      pillStyle(bd, 0x000000, kColMt);
      lv_obj_set_style_text_font(bd, &dm_font_12, 0);
      lv_obj_set_style_radius(bd, 7, 0);
      lv_obj_set_style_pad_hor(bd, 4, 0);
      lv_obj_align(bd, LV_ALIGN_TOP_MID, 17, 1);
      lv_obj_add_flag(bd, LV_OBJ_FLAG_HIDDEN);
      c->ncell[i] = cell;
      c->nicon[i] = ic;
      c->nlab[i] = lb;
      c->nbadge[i] = bd;
    }
  }
  lv_obj_add_flag(c->nav, LV_OBJ_FLAG_HIDDEN);

  // The gear menu: a box in the middle of the screen over the chat (floats outside the layout).
  c->menu = lv_obj_create(c->scr);
  noStyle(c->menu);
  lv_obj_add_flag(c->menu, LV_OBJ_FLAG_FLOATING);
  lv_obj_set_size(c->menu, 280, LV_SIZE_CONTENT);
  lv_obj_set_style_max_height(c->menu, 240 - kTabH - 10, 0);  // mange punkter: menuen ruller
  lv_obj_align(c->menu, LV_ALIGN_TOP_MID, 0, kTabH + 6);
  lv_obj_set_style_bg_color(c->menu, c565(0x2124), 0);
  lv_obj_set_style_bg_opa(c->menu, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(c->menu, 8, 0);
  lv_obj_set_style_border_width(c->menu, 1, 0);
  lv_obj_set_style_border_color(c->menu, c565(color::Gray), 0);
  lv_obj_set_style_pad_all(c->menu, 4, 0);
  lv_obj_set_style_pad_row(c->menu, 1, 0);
  lv_obj_set_flex_flow(c->menu, LV_FLEX_FLOW_COLUMN);
  c->mtitle = lv_label_create(c->menu);
  lv_obj_set_width(c->mtitle, LV_PCT(100));
  lv_obj_set_style_text_font(c->mtitle, &dm_font_14, 0);
  lv_obj_set_style_text_color(c->mtitle, c565(color::Yellow), 0);
  lv_obj_set_style_pad_hor(c->mtitle, 4, 0);
  lv_label_set_long_mode(c->mtitle, LV_LABEL_LONG_DOT);
  c->minfo = lv_label_create(c->menu);
  lv_obj_set_width(c->minfo, LV_PCT(100));
  lv_obj_set_style_text_font(c->minfo, &dm_font_12, 0);
  lv_obj_set_style_text_color(c->minfo, lv_color_white(), 0);
  lv_obj_set_style_pad_hor(c->minfo, 4, 0);
  lv_label_set_long_mode(c->minfo, LV_LABEL_LONG_WRAP);
  for (int i = 0; i < AppUi::kMenuMax; ++i) {
    lv_obj_t* l = lv_label_create(c->menu);
    lv_obj_set_width(l, LV_PCT(100));
    lv_obj_set_style_text_font(l, &dm_font_14, 0);
    lv_obj_set_style_pad_hor(l, 6, 0);
    lv_obj_set_style_pad_ver(l, 2, 0);
    lv_obj_set_style_radius(l, 5, 0);
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    c->mitem[i] = l;
  }
  lv_obj_add_flag(c->menu, LV_OBJ_FLAG_HIDDEN);
}

void AppUi::lvDrawMenu() {
  LvChat* c = lvc_;
  if (!c || !c->menu) return;
  const bool on = menu_open_ && (scr_ == ScrChat || scr_ == ScrMap) && !lv_panel_;
  if (!on) {
    lv_obj_add_flag(c->menu, LV_OBJ_FLAG_HIDDEN);
    return;
  }
  lv_obj_clear_flag(c->menu, LV_OBJ_FLAG_HIDDEN);
  lv_obj_move_foreground(c->menu);
  setText(c->mtitle, menu_title_);
  if (menu_info_[0]) {
    setText(c->minfo, menu_info_);
    lv_obj_clear_flag(c->minfo, LV_OBJ_FLAG_HIDDEN);
  } else {
    lv_obj_add_flag(c->minfo, LV_OBJ_FLAG_HIDDEN);
  }
  for (int i = 0; i < kMenuMax; ++i) {
    lv_obj_t* l = c->mitem[i];
    if (i >= menu_n_) {
      lv_obj_add_flag(l, LV_OBJ_FLAG_HIDDEN);
      continue;
    }
    lv_obj_clear_flag(l, LV_OBJ_FLAG_HIDDEN);
    setText(l, menu_items_[i].label);
    const bool sel = i == menu_sel_;  // the selection bar is light blue (as everywhere)
    lv_obj_set_style_bg_color(l, c565(color::Select), 0);
    lv_obj_set_style_bg_opa(l, sel ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    lv_obj_set_style_text_color(l, sel ? lv_color_black() : lv_color_white(), 0);
  }
  if (menu_sel_ >= 0 && menu_sel_ < menu_n_) lv_obj_scroll_to_view(c->mitem[menu_sel_], LV_ANIM_OFF);
}

// Tap while the menu is open: on an item = select and run, outside the menu = close.
bool AppUi::lvMenuTap(int x, int y) {
  LvChat* c = lvc_;
  lv_area_t a;
  lv_obj_get_coords(c->menu, &a);
  if (x < a.x1 || x > a.x2 || y < a.y1 || y > a.y2) {
    menuClose();
    return true;
  }
  for (int i = 0; i < menu_n_; ++i) {
    lv_obj_get_coords(c->mitem[i], &a);
    if (y >= a.y1 && y <= a.y2) {
      menu_sel_ = i;
      menuRun();
      break;
    }
  }
  dirty_ = true;
  return true;
}

// ---- Emoji picker ---------------------------------------------------------------
extern "C" int dm_emoji_count(void);
extern "C" uint32_t dm_emoji_at(int i);

namespace {
// Order in the picker: smileys and hands first, then the rest.
const uint32_t kOrder[][2] = {{0x1F600, 0x1F650}, {0x1F910, 0x1F930}, {0x1F970, 0x1F980},
                              {0x1F440, 0x1F500}, {0x1F90C, 0x1F910}, {0x1F930, 0x1F970},
                              {0x1F980, 0x1FA00}, {0x2600, 0x27C0},   {0x1F300, 0x1F440},
                              {0x1F500, 0x1F600}, {0x1F680, 0x1F700}, {0x1FA00, 0x1FB00}};
int16_t* g_order = nullptr;
int g_order_n = 0;

void buildOrder() {
  if (g_order) return;
  const int n = dm_emoji_count();
  g_order = static_cast<int16_t*>(lv_mem_alloc(sizeof(int16_t) * n));
  if (!g_order) return;
  for (const auto& r : kOrder)
    for (int i = 0; i < n; ++i) {
      const uint32_t cp = dm_emoji_at(i);
      if (cp >= r[0] && cp < r[1]) g_order[g_order_n++] = int16_t(i);
    }
}

int utf8(uint32_t cp, char* o) {
  if (cp < 0x80) { o[0] = char(cp); return 1; }
  if (cp < 0x800) { o[0] = char(0xC0 | (cp >> 6)); o[1] = char(0x80 | (cp & 0x3F)); return 2; }
  if (cp < 0x10000) {
    o[0] = char(0xE0 | (cp >> 12)); o[1] = char(0x80 | ((cp >> 6) & 0x3F));
    o[2] = char(0x80 | (cp & 0x3F)); return 3;
  }
  o[0] = char(0xF0 | (cp >> 18)); o[1] = char(0x80 | ((cp >> 12) & 0x3F));
  o[2] = char(0x80 | ((cp >> 6) & 0x3F)); o[3] = char(0x80 | (cp & 0x3F)); return 4;
}
}  // namespace

int AppUi::emojiCount() const {
  buildOrder();
  return g_order_n;
}

void AppUi::emojiToggle() {
  if (!typing_) {  // as when you start typing
    if (scr_ == ScrContacts && contactRows() > 0) openContact(sel_);
    else if (scr_ != ScrChat) switchTo(ScrChat);
    startTyping(false);
  }
  emo_open_ = !emo_open_;
  ov_n_ = 0;
  dirty_ = true;
}

void AppUi::emojiInsert(int i) {
  if (i < 0 || i >= emojiCount()) return;
  char u[5];
  const int n = utf8(dm_emoji_at(g_order[i]), u);
  if (in_len_ + n >= sizeof(in_) - 1) return;
  std::memcpy(in_ + in_len_, u, n);
  in_len_ = uint16_t(in_len_ + n);
  in_[in_len_] = 0;
  dirty_ = true;
}

void AppUi::mentionInsert(const char* name) {
  if (!name || !*name) return;
  if (!typing_) startTyping(false);
  char t[48];
  const int n = snprintf(t, sizeof(t), "@[%s] ", name);
  if (n <= 0 || in_len_ + n >= int(sizeof(in_)) - 1) return;
  std::memcpy(in_ + in_len_, t, n);
  in_len_ = uint16_t(in_len_ + n);
  in_[in_len_] = 0;
  dirty_ = true;
}

// Rebuild the message list (only when the conversation or the messages have changed).
void AppUi::lvRebuildMsgs() {
  LvChat* c = lvc_;
  lv_obj_clean(c->list);
  std::memset(c->gear, 0, sizeof(c->gear));  // the old gears are deleted with the list
  c->advbtn = nullptr;
  const uint32_t now_ts = node_ ? node_->nowTs() : 0;
  const int count = int(store_ ? store_->viewSize() : 0);
  const uint32_t cutoff = store_ ? store_->cutoffFor(store_->openId(), now_ts) : 0;
  int oldest = count > kMaxMsgs ? count - kMaxMsgs : 0;
  if (cutoff)
    while (oldest < count) {
      const uint32_t t = chatMsgTs(store_->viewAt(size_t(oldest)), now_ts);
      if (!t || t >= cutoff) break;
      ++oldest;
    }
  if (oldest >= count) {
    lv_obj_t* l = lv_label_create(c->list);
    lv_obj_set_width(l, LV_PCT(100));
    lv_obj_set_style_text_color(l, c565(color::Gray), 0);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_pad_top(l, 40, 0);
    setText(l, "No messages in this conversation yet");
    return;
  }
  int last_day = -1;
  int nnames = 0;
  c->nlocs = 0;
  // DM view (bubbles, no name per message) for both networks: MeshCore "mcd_", Meshtastic "mtd_".
  const bool dm = std::strncmp(store_->openId(), "mcd_", 4) == 0 || std::strncmp(store_->openId(), "mtd_", 4) == 0;
  for (int mi = oldest; mi < count; ++mi) {
    const Msg& m = store_->viewAt(size_t(mi));
    const uint32_t ts = chatMsgTs(m, now_ts);
    const int day = chatDayKey(ts);
    if (day != last_day) {  // date line above the day's first message
      last_day = day;
      char dt[48];
      chatDayText(ts, now_ts, dt, sizeof(dt));
      lv_obj_t* l = lv_label_create(c->list);
      lv_obj_set_width(l, LV_PCT(100));
      lv_obj_set_style_text_font(l, &dm_font_12, 0);
      lv_obj_set_style_text_color(l, c565(color::LightBlue), 0);
      lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
      setText(l, dt);
    }
    char when[8];
    wallclock::formatHm(ts, when, sizeof(when));
    char sender[40] = "";
    const char* body = m.text;
    uint16_t scol = color::White;
    char stb[24];
    const char* st = i18n::tr(m.status == Msg::Delivered ? "  delivered"
                              : m.status == Msg::Failed  ? "  FAILED"
                              : m.status == Msg::Relayed ? "  sent to mesh"
                              : m.status == Msg::Queued  ? "  sent"
                                                         : "",
                              stb, sizeof(stb));
    switch (m.kind) {
      case Msg::ChannelIn: {
        const char* colon = std::strstr(m.text, ": ");
        if (colon && colon - m.text < int(sizeof(sender) - 1)) {
          bool dup = false;
          snprintf(sender, sizeof(sender), "%.*s", int(colon - m.text), m.text);
          scol = ccolor::rgb(ccolor::forName(sender, &dup, nullptr));
          if (dup) {
            char t[40];
            snprintf(t, sizeof(t), "!%s", sender);
            snprintf(sender, sizeof(sender), "%s", t);
          }
          body = colon + 2;
        }
        break;
      }
      case Msg::DirectIn: {
        snprintf(sender, sizeof(sender), "%s", m.peer);
        uint8_t k[6] = {};
        const char* id = m.conv;
        bool ok = std::strncmp(id, "mcd_", 4) == 0 && std::strlen(id) >= 16;
        for (int b = 0; ok && b < 6; ++b) {
          char hx[3] = {id[4 + 2 * b], id[5 + 2 * b], 0};
          char* e;
          k[b] = uint8_t(std::strtoul(hx, &e, 16));
          ok = !*e;
        }
        if (!ok && std::strncmp(id, "mtd_", 4) == 0 && std::strlen(id) >= 12) {
          // Meshtastic: the color from the node number (4 bytes), so it is fixed for the node.
          const uint32_t num = uint32_t(std::strtoul(id + 4, nullptr, 16));
          for (int b = 0; b < 4; ++b) k[b] = uint8_t(num >> (24 - 8 * b));
          k[4] = 0x4D;  // 'M' - separates from MeshCore keys
          k[5] = 0x54;  // 'T'
          ok = true;
        }
        scol = ok ? ccolor::rgb(ccolor::forKey(k)) : color::Yellow;
        break;
      }
      case Msg::ChannelOut:
      case Msg::DirectOut: {
        // MeshCore puts the sender name in front of the channel text ("Name: text"): strip our own name.
        const char* me = node_ ? node_->nodeName() : "";
        const size_t ml = std::strlen(me);
        if (ml && std::strncmp(body, me, ml) == 0 && body[ml] == ':' && body[ml + 1] == ' ')
          body += ml + 2;
        snprintf(sender, sizeof(sender), "Me");
        scol = color::Green;  // own messages are green
        break;
      }
    }
    // Bubbles for both DMs and channels (the user's wishes 16 and 17 Nov 2026): others' on
    // the left, mine on the right; round corners, slightly lighter background, border in the sender's
    // contact color (mine: green). In a channel the sender's name is at the top of others' bubbles (in a
    // DM the name is only in the title line). Time and status small below the text.
    const bool mine = m.kind == Msg::DirectOut || m.kind == Msg::ChannelOut;
    lv_obj_t* row = lv_obj_create(c->list);
    noStyle(row);
    lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, mine ? LV_FLEX_ALIGN_END : LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START);
    if (!dm && m.kind == Msg::ChannelIn && sender[0] && nnames < kMaxMsgs) {
      ++nnames;  // tap on the bubble = @ mention of the sender (without '!' for duplicates)
      snprintf(c->mnames[nnames], sizeof(c->mnames[0]), "%s", sender[0] == '!' ? sender + 1 : sender);
      lv_obj_set_user_data(row, reinterpret_cast<void*>(intptr_t(nnames)));
    }
    lv_obj_t* b = lv_obj_create(row);
    noStyle(b);
    lv_obj_set_size(b, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_max_width(b, 250, 0);
    lv_obj_set_style_radius(b, 9, 0);
    lv_obj_set_style_border_width(b, 1, 0);
    lv_obj_set_style_border_color(b, c565(scol), 0);
    lv_obj_set_style_bg_color(b, c565(0x2124), 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_hor(b, 7, 0);
    lv_obj_set_style_pad_ver(b, 4, 0);
    lv_obj_set_style_pad_row(b, 1, 0);
    lv_obj_set_flex_flow(b, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(b, LV_FLEX_ALIGN_START, mine ? LV_FLEX_ALIGN_END : LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START);
    {  // a location in the text: tap on the bubble = show/save on the map
      double la, lo;
      if (c->nlocs < LvChat::kLocs && geo::parseLoc(body, la, lo)) {
        c->locobj[c->nlocs] = b;
        c->loclat[c->nlocs] = la;
        c->loclon[c->nlocs] = lo;
        ++c->nlocs;
      }
    }
    if (!dm && !mine && sender[0]) {  // the sender in a channel
      lv_obj_t* nl = lv_label_create(b);
      lv_obj_set_style_text_font(nl, &dm_font_12, 0);
      lv_obj_set_style_text_color(nl, c565(scol), 0);
      lv_label_set_long_mode(nl, LV_LABEL_LONG_DOT);
      lv_obj_set_style_max_width(nl, 236, 0);
      lv_label_set_text(nl, sender);
    }
    // The text as spans in one font size (14 px): MeshCore's mentions "@[name]" are shown as
    // "@name", in green (our color) if it is us, so messages to us are easy to find,
    // otherwise in light blue (not Cyan, which is reserved for the bars). (LVGL's recolor codes were
    // tried 17 Nov 2026 and swallowed the character after a mention.)
    struct Part {
      const char* p;
      size_t n;
      uint16_t col;
      bool at;
    };
    Part parts[12];
    int np = 0;
    char plain[240];  // the same text without "[ ]", to measure the width
    size_t pk = 0;
    {
      const char* me = node_ ? node_->nodeName() : "";
      auto addPart = [&](const char* t, size_t n, uint16_t col, bool at) {
        if (!n || np >= int(sizeof(parts) / sizeof(parts[0]))) return;
        parts[np++] = {t, n, col, at};
        if (at && pk + 1 < sizeof(plain)) plain[pk++] = '@';
        for (size_t i = 0; i < n && pk + 1 < sizeof(plain); ++i) plain[pk++] = t[i];
      };
      for (const char* p = body; *p;) {
        const char* at = std::strstr(p, "@[");
        const char* end = at ? std::strchr(at + 2, ']') : nullptr;
        if (!at || !end || np >= 10) {
          addPart(p, std::strlen(p), color::White, false);
          break;
        }
        addPart(p, size_t(at - p), color::White, false);
        const size_t nl = size_t(end - at - 2);
        const bool us = me[0] && std::strlen(me) == nl && std::strncmp(at + 2, me, nl) == 0;
        addPart(at + 2, nl, us ? color::Green : color::LightBlue, true);
        p = end + 1;
      }
      plain[pk] = 0;
    }
    lv_point_t sz;  // widest line after wrapping at most 236 px
    lv_txt_get_size(&sz, plain, &dm_font_14, 0, 0, 236, LV_TEXT_FLAG_NONE);
    lv_obj_t* tl = lv_spangroup_create(b);
    lv_obj_set_style_text_font(tl, &dm_font_14, 0);
    lv_spangroup_set_mode(tl, LV_SPAN_MODE_BREAK);
    lv_obj_set_width(tl, sz.x + 2);
    lv_obj_set_height(tl, LV_SIZE_CONTENT);
    for (int i = 0; i < np; ++i) {
      char seg[224];
      snprintf(seg, sizeof(seg), "%s%.*s", parts[i].at ? "@" : "", int(parts[i].n), parts[i].p);
      lv_span_t* sp = lv_spangroup_new_span(tl);
      lv_span_set_text(sp, seg);
      lv_style_set_text_color(&sp->style, c565(parts[i].col));
    }
    lv_spangroup_refr_mode(tl);
    lv_obj_t* meta = lv_label_create(b);
    lv_obj_set_style_text_font(meta, &dm_font_12, 0);
    lv_obj_set_style_text_color(meta, c565(m.status == Msg::Failed ? color::Red : color::Gray), 0);
    char mt[24];
    snprintf(mt, sizeof(mt), "%s%s", when, st);
    lv_label_set_text(meta, mt);
    // The gear to the right of another's bubble in a channel: the sender's functions (tap).
    const intptr_t uid = reinterpret_cast<intptr_t>(lv_obj_get_user_data(row));
    if (uid > 0) {
      lv_obj_t* g = lv_label_create(row);
      lv_obj_set_style_text_font(g, &lv_font_montserrat_14, 0);
      lv_obj_set_style_text_color(g, c565(color::Gray), 0);
      lv_obj_set_style_pad_left(g, 6, 0);
      lv_obj_set_style_pad_top(g, 4, 0);
      lv_label_set_text(g, LV_SYMBOL_SETTINGS);
      c->gear[uid] = g;
    }
  }  // A MeshCore DM whose newest one got no receipt: the usual reason is that the other node does not
  // have us as a contact (or has an old key), so it cannot decrypt the DM and stays silent (wish
  // 12 Dec 2026). A hint and a one-tap flood advert.
  if (std::strncmp(store_->openId(), "mcd_", 4) == 0) {
    int last_out = -1;
    for (int mi = count - 1; mi >= oldest && last_out < 0; --mi)
      if (store_->viewAt(size_t(mi)).kind == Msg::DirectOut) last_out = mi;
    if (last_out >= 0 && store_->viewAt(size_t(last_out)).status == Msg::Failed) {
      const char* who = store_->openTitle();
      if (std::strncmp(who, "DM ", 3) == 0) who += 3;
      lv_obj_t* box = lv_obj_create(c->list);
      noStyle(box);
      lv_obj_set_size(box, LV_PCT(100), LV_SIZE_CONTENT);
      lv_obj_set_style_bg_color(box, lv_color_hex(0x2A1F10), 0);
      lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
      lv_obj_set_style_border_color(box, lv_color_hex(0x5A4520), 0);
      lv_obj_set_style_border_width(box, 1, 0);
      lv_obj_set_style_radius(box, 8, 0);
      lv_obj_set_style_pad_all(box, 6, 0);
      lv_obj_set_style_pad_row(box, 5, 0);
      lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
      lv_obj_t* t = lv_label_create(box);
      lv_obj_set_width(t, LV_PCT(100));
      lv_obj_set_style_text_font(t, &dm_font_12, 0);
      lv_obj_set_style_text_color(t, lv_color_hex(0xF2D29B), 0);
      lv_label_set_long_mode(t, LV_LABEL_LONG_WRAP);
      char f[160], hint[200];
      snprintf(hint, sizeof(hint),
               i18n::tr("No receipt. Does %s have you as a contact? Their node can only read your DM "
                        "with your current key. Send an advert, then try again.", f, sizeof(f)),
               who);
      lv_label_set_text(t, hint);
      lv_obj_t* b = lv_label_create(box);
      lv_obj_set_style_text_font(b, &dm_font_14, 0);
      lv_obj_set_style_text_color(b, lv_color_black(), 0);
      lv_obj_set_style_bg_color(b, lv_color_hex(kColMt), 0);
      lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
      lv_obj_set_style_radius(b, 8, 0);
      lv_obj_set_style_pad_hor(b, 14, 0);
      lv_obj_set_style_pad_ver(b, 6, 0);
      setText(b, "Send advert");
      c->advbtn = b;
    }
  }
}

void AppUi::lvDrawChat(bool force) {
  if (!lvc_) lvBuildChat();
  LvChat* c = lvc_;
  if (lv_scr_act() != c->scr) lv_scr_load(c->scr);

  auto show = [](lv_obj_t* o, bool on) {
    if (on) lv_obj_clear_flag(o, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
  };
  const bool sos = sos_active_ && sos_active_();
  const bool contacts = scr_ == ScrContacts;
  const bool chans = scr_ == ScrChannels && chan_;
  if (contacts && millis() - last_contacts_ms_ > 5000) refreshContacts();
  static ChannelsUi::View kv;
  if (chans) chan_->view(kv, chan_->inputActive() ? kKRows - 1 : kKRows);  // typing: the input row takes one
  const bool pnl = lv_panel_;  // subscreen/Status/SOS replaces the lists and the input
  const bool sets = !pnl && scr_ == ScrSettings && menu_;
  const bool mapv = !pnl && scr_ == ScrMap;
  const bool home = !pnl && scr_ == ScrHome;
  const bool chatsv = !pnl && scr_ == ScrChats;
  const bool chat = !pnl && !contacts && !chans && !sets && !mapv && !home && !chatsv;
  const bool top = topLevel();  // a main screen: status bar + bottom bar instead of the header
  // Settings: the page's data model (in PSRAM: it holds every setting of a group).
  static SettingsUi::TView* tv = nullptr;
  if (sets && !tv) tv = static_cast<SettingsUi::TView*>(heap_caps_malloc(sizeof(SettingsUi::TView), MALLOC_CAP_SPIRAM));
  if (sets && tv) menu_->tview(*tv);

  // The header. A subscreen with a large QR code (the bug report) needs the whole height: no header.
  const Panel* pp = (sos_confirm_ || upd_notice_) ? nullptr : scr_ == ScrStatus ? &status_panel_ : panel_;
  const bool bigqr = pnl && pp && pp->qrText() && pp->qrSize() > 104;
  show(c->tabs, !bigqr && !top);
  show(c->stat, top);
  show(c->nav, top);
  lv_obj_set_style_bg_color(c->tabs, sos ? c565(color::Red) : lv_color_hex(kColHdr), 0);
  {
    char tn[64], t[96];
    const char* name;
    if (pnl) {
      name = i18n::tr(pview_.title[0] ? pview_.title : (pp ? pp->title() : ""), tn, sizeof(tn));
      snprintf(t, sizeof(t), "%s%s%s", name, pview_.scroll_up ? "  " LV_SYMBOL_UP : "",
               pview_.scroll_down ? "  " LV_SYMBOL_DOWN : "");
    } else if (chat) {  // the conversation; the gear = the channel's / DM partner's menu (tap the title)
      const char* ct = store_ && store_->openTitle()[0] ? store_->openTitle() : nullptr;
      if (!ct) ct = i18n::tr("No conversation selected", tn, sizeof(tn));
      if (std::strncmp(ct, "DM ", 3) == 0) ct += 3;  // DM: only the name of the one you are writing with
      snprintf(t, sizeof(t), "%s%s", gearAllowed() ? LV_SYMBOL_SETTINGS "  " : "", ct);
    } else if (sets && tv) {  // Settings: the page's title (the group, or the setting in the picker)
      snprintf(t, sizeof(t), "%s", i18n::tr(tv->title, tn, sizeof(tn)));
    } else {
      name = i18n::tr(chans ? "Channels" : contacts ? "Contacts" : mapv ? "Map" : "Settings", tn, sizeof(tn));
      if (contacts && contactRows() > 0) snprintf(t, sizeof(t), "%s  %d", name, contactRows());
      else snprintf(t, sizeof(t), "%s", name);
    }
    if (tab_focus_ && !pnl && !chat) {  // the trackball's tab layer: left/right changes the screen
      char f[110];
      snprintf(f, sizeof(f), LV_SYMBOL_LEFT " %s " LV_SYMBOL_RIGHT, t);
      setRaw(c->htitle, f);
    } else {
      setRaw(c->htitle, t);
    }
    const bool focus = tab_focus_ && !pnl && !chat;
    lv_obj_set_style_bg_color(c->htitle, c565(color::Select), 0);
    lv_obj_set_style_bg_opa(c->htitle, focus ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    lv_obj_set_style_text_color(c->htitle, focus ? lv_color_black() : lv_color_white(), 0);
    // Right: unread elsewhere (amber) and the time.
    char hm[8] = "", info[32];
    if (wallclock::valid()) wallclock::formatHm(wallclock::now(), hm, sizeof(hm));
    const uint32_t un = store_ ? store_->totalUnread() : 0;
    if (un) snprintf(info, sizeof(info), LV_SYMBOL_ENVELOPE " %lu  %s", (unsigned long)(un > 99 ? 99 : un), hm);
    else snprintf(info, sizeof(info), "%s", hm);
    setRaw(c->hinfo, info);
    lv_obj_set_style_text_color(c->hinfo, un ? lv_color_hex(kColMt) : sos ? lv_color_white() : lv_color_hex(kColMuted), 0);
  }

  // The title line: the channel filter, or a short message such as "sent" (in all lists and the chat).
  lv_obj_set_style_bg_color(c->title, c565(chans && kv.filter_sel && !tab_focus_ ? (kv.filter_edit ? color::Yellow : color::Select) : 0x2945), 0);
  if (chans) {
    setText(c->title, kv.filter);
    lv_obj_set_style_text_color(c->title, kv.filter_sel && !tab_focus_ ? lv_color_black() : lv_color_white(), 0);
  } else if (note_[0]) {
    setText(c->title, note_);
    lv_obj_set_style_text_color(c->title, c565(color::Yellow), 0);
  }

  // The content: channels, contacts or messages.
  show(c->list, chat);
  show(c->chx, chatsv);
  show(c->hm, home);
  show(c->clist, !pnl && contacts);
  show(c->klist, !pnl && chans);
  show(c->kdetail, !pnl && chans);
  show(c->sp, false);  // the old list (kept for its trackball code paths; the touch page replaces it)
  show(c->sx, sets && tv);
  if (!(sets && tv)) show(c->sbar, false);
  lv_obj_align(c->sbar, LV_ALIGN_BOTTOM_MID, 0, top ? -kNavH : 0);  // above the bottom bar
  show(c->pp, pnl);
  show(c->mp, mapv);
  show(c->title, !sets && !pnl && !mapv && !top && (chans || note_[0]));  // main screens: in the status bar
  // The input row: not in Contacts (a tap opens the chat) or in Channels unless a name/key is typed
  // (its keyboard help would take two rows from the list).
  show(c->inrow, !sets && !pnl && !mapv && !home && !chatsv && (!contacts || typing_) && (!chans || kv.input));
  // Quick replies: the chat with an empty field (and no emoji picker or special characters open).
  const bool quick = chat && !typing_ && !in_len_ && !emo_open_ && !overlayOn() && tgt_ != TgtNone;
  show(c->qrow, quick);
  if (quick) {
    for (int i = 0; i < kQuick; ++i) {
      char q[64];
      const bool ok = quickText(i, q, sizeof(q));
      show(c->qbtn[i], ok);
      if (!ok) continue;
      if (i == kQuick - 1) setRaw(c->qbtn[i], LV_SYMBOL_GPS);  // the own position (the text is sent)
      else setRaw(c->qbtn[i], q);
    }
    lv_obj_update_layout(c->qrow);
    const int maxs = int(lv_obj_get_scroll_right(c->qrow)) + int(lv_obj_get_scroll_x(c->qrow));
    if (quick_scroll_ > maxs) quick_scroll_ = maxs;
    if (quick_scroll_ < 0) quick_scroll_ = 0;
    lv_obj_scroll_to_x(c->qrow, quick_scroll_, LV_ANIM_OFF);
  }
  show(c->sendbtn, chat);
  lv_obj_set_style_bg_color(c->sendbtn, in_len_ ? lv_color_hex(kColMt) : lv_color_hex(kColTile), 0);
  lv_obj_set_style_text_color(c->sendbtn, in_len_ ? lv_color_black() : lv_color_hex(kColMuted), 0);
  if (top) lvDrawNav();
  if (pnl) lvDrawPanel();
  else if (home) lvDrawHome();
  else if (chatsv) lvDrawChats();
  else if (mapv) lvDrawMap();
  else if (contacts) lvDrawContacts();
  else if (chans) lvDrawChannels(kv);
  else if (sets && tv) lvDrawSettings(*tv);
  else lvDrawMsgs(force);
  lvDrawBottom();
  lvDrawMenu();  // the gear menu floats over the chat (hidden outside Chat)
  if (chans) {  // at the bottom: input (name/key) or help
    char in[96];
    if (kv.input) snprintf(in, sizeof(in), "> %s_", kv.input_text);
    else snprintf(in, sizeof(in), "%s", kv.input_text);
    if (kv.input) setRaw(c->input, in);  // the typed name/key
    else setText(c->input, in);
    lv_obj_set_style_text_color(c->input, kv.input ? lv_color_white() : c565(color::Gray), 0);
  }
  if (force) lv_obj_invalidate(c->scr);
}

void AppUi::lvDrawMsgs(bool force) {
  LvChat* c = lvc_;
  // Messages: rebuild only on change (conversation, count, status, date).
  const uint32_t now_ts = node_ ? node_->nowTs() : 0;
  uint32_t sig = 2166136261u;
  if (store_) {
    sig = fnv(sig, store_->openId(), std::strlen(store_->openId()));
    const size_t n = store_->viewSize();
    sig = fnv(sig, &n, sizeof(n));
    const uint32_t cut = store_->cutoffFor(store_->openId(), now_ts) / 3600;
    sig = fnv(sig, &cut, sizeof(cut));
    const int today = chatDayKey(now_ts);
    sig = fnv(sig, &today, sizeof(today));
    for (size_t i = n > kMaxMsgs ? n - kMaxMsgs : 0; i < n; ++i) {
      const Msg& m = store_->viewAt(i);
      const uint32_t t = chatMsgTs(m, now_ts) / 60;  // the minute (ts=0 is computed from the uptime)
      sig = fnv(sig, &t, sizeof(t));
      sig = fnv(sig, &m.status, sizeof(m.status));
      sig = fnv(sig, m.text, std::strlen(m.text));
    }
    const uint32_t gen = ccolor::generation();
    sig = fnv(sig, &gen, sizeof(gen));
  }
  const bool rebuilt = force || sig != c->sig;
  if (rebuilt) {
    c->sig = sig;
    lvRebuildMsgs();
  }
  if (rebuilt || c->scroll_shown != chat_scroll_) {
    lv_obj_update_layout(c->list);
    const lv_coord_t max = lv_obj_get_scroll_y(c->list) + lv_obj_get_scroll_bottom(c->list);
    lv_coord_t y = max - chat_scroll_ * kScrollStepPx;
    if (y < 0) {
      y = 0;
      chat_scroll_ = (max + kScrollStepPx - 1) / kScrollStepPx;  // not further up than the top
    }
    lv_obj_scroll_to_y(c->list, y, LV_ANIM_OFF);
    c->scroll_shown = chat_scroll_;
  }
}

// The contact list: the visible rows are filled with the contacts from `ctop` (the selection is kept visible).
void AppUi::lvDrawContacts() {
  LvChat* c = lvc_;
  const int rows = contactRows();
  if (sel_ < c->ctop) c->ctop = sel_;
  if (sel_ >= c->ctop + kCRows) c->ctop = sel_ - kCRows + 1;
  if (c->ctop > rows - kCRows) c->ctop = rows > kCRows ? rows - kCRows : 0;
  if (c->ctop < 0) c->ctop = 0;
  const uint32_t now = node_ ? node_->getRTCClock()->getCurrentTime() : 0;
  if (rows == 0) lv_obj_clear_flag(c->cempty, LV_OBJ_FLAG_HIDDEN);
  else lv_obj_add_flag(c->cempty, LV_OBJ_FLAG_HIDDEN);
  for (int r = 0; r < kCRows; ++r) {
    const int i = c->ctop + r;
    if (i >= rows) {
      lv_obj_add_flag(c->crow[r], LV_OBJ_FLAG_HIDDEN);
      continue;
    }
    lv_obj_clear_flag(c->crow[r], LV_OBJ_FLAG_HIDDEN);
    // The selection bar only while the trackball is used (a touch user never sees a "stuck" bar).
    const bool sel = i == sel_ && !tab_focus_ && tb_nav_;
    char a[8], info[48], conv[20], un[8] = "", name[40];
    const char* net;
    uint16_t ncol = color::Gray;
    if (i < n_contacts_) {  // MeshCore-kontakt
      const ContactInfo& ct = contacts_[i];
      net = "MC";
      contactAge(a, sizeof(a), now > ct.lastmod ? now - ct.lastmod : 0);
      if (ct.out_path_len == OUT_PATH_UNKNOWN)
        snprintf(info, sizeof(info), "%s  flood  %s", contactTypeName(ct.type), a);
      else
        snprintf(info, sizeof(info), "%s  %u hop  %s", contactTypeName(ct.type),
                 unsigned(ct.out_path_len & 63), a);
      McNode::dmConvId(ct.id.pub_key, conv, sizeof(conv));
      snprintf(name, sizeof(name), "%s", ct.name);
      if (ct.type == ADV_TYPE_CHAT) ncol = ccolor::rgb(ccolor::forKey(ct.id.pub_key));
    } else {  // Meshtastic-node
      const MtNodeEntry& e = mt_->at(i - n_contacts_);
      net = "MT";
      const uint32_t secs = e.last_ts && now > e.last_ts ? now - e.last_ts
                            : e.last_ms                  ? (millis() - e.last_ms) / 1000
                                                         : 0;
      contactAge(a, sizeof(a), secs);
      snprintf(info, sizeof(info), "%s  %u hop  %s", e.short_name[0] ? e.short_name : "-", e.hops, a);
      MtNode::dmConvId(e.num, conv, sizeof(conv));
      mt_->nameOf(e.num, name, sizeof(name));
      uint8_t k6[6];  // color from the node number (as MeshCore from the key)
      for (int b = 0; b < 6; ++b) k6[b] = uint8_t(e.num >> (8 * (b % 4))) ^ uint8_t(b * 37);
      ncol = ccolor::rgb(ccolor::autoFor(k6));
    }
    const uint32_t u = store_ ? store_->unread(conv) : 0;
    if (u) snprintf(un, sizeof(un), "%lu", (unsigned long)(u > 99 ? 99 : u));
    char ini[5];
    initial(name, ini);
    setRaw(c->cav[r], ini);
    lv_obj_set_style_bg_color(c->cav[r], c565(ncol), 0);
    setTag(c->ctag[r], net);
    setRaw(c->cbadge[r], un);
    if (u) lv_obj_clear_flag(c->cbadge[r], LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(c->cbadge[r], LV_OBJ_FLAG_HIDDEN);
    setRaw(c->cname[r], name);  // user content: never translated
    setText(c->cinfo[r], info);
    lv_obj_set_style_bg_opa(c->crow[r], sel ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    lv_obj_set_style_text_color(c->cname[r], sel ? lv_color_black() : lv_color_white(), 0);
    lv_obj_set_style_text_color(c->cinfo[r], sel ? lv_color_black() : lv_color_hex(kColMuted), 0);
  }
}

// The channel list from ChannelsUi's data model.
void AppUi::lvDrawChannels(const ChannelsUi::View& v) {
  LvChat* c = lvc_;
  for (int r = 0; r < kKRows; ++r) {
    if (r >= v.nrows) {
      lv_obj_add_flag(c->krow[r], LV_OBJ_FLAG_HIDDEN);
      continue;
    }
    lv_obj_clear_flag(c->krow[r], LV_OBJ_FLAG_HIDDEN);
    const ChannelsUi::ViewRow& w = v.rows[r];
    char info[20] = "";
    if (w.pkts[0]) snprintf(info, sizeof(info), "%s  %s", w.pkts, w.age);
    setTag(c->knet[r], w.add ? "" : w.net);
    setText(c->kname[r], w.name);
    setRaw(c->kunread[r], w.unread);
    if (w.unread[0]) lv_obj_clear_flag(c->kunread[r], LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(c->kunread[r], LV_OBJ_FLAG_HIDDEN);
    setText(c->kinfo[r], info);
    // The selection bar only while the trackball is used; the delete question (yellow) always shows.
    const bool sel = (w.sel && !tab_focus_ && tb_nav_) || w.confirm;
    const uint16_t bg = w.confirm ? color::Yellow : color::Select;
    lv_obj_set_style_bg_color(c->krow[r], c565(bg), 0);
    lv_obj_set_style_bg_opa(c->krow[r], sel ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_left(c->krow[r], w.add ? 16 : 8, 0);
    lv_obj_set_style_text_color(c->kname[r], sel ? lv_color_black() : c565(w.fg), 0);
    lv_obj_set_style_text_color(c->kinfo[r], sel ? lv_color_black() : lv_color_hex(kColMuted), 0);
  }
  setText(c->kdetail, v.detail);
  lv_obj_set_style_text_color(c->kdetail, c565(v.detail_fg), 0);
}

// ------------------------------------------------------------------ Settings, touch first (11 Dec 2026)
// The page is rebuilt when its content changes (a signature over the view, as the chat does) and
// only scrolled otherwise. While building, every tap target is recorded in c->hit (rows first, their
// controls after, so a tap is matched against the controls before the row).
namespace {
enum : uint8_t { kHitTile = 1, kHitItem, kHitStep, kHitSeg, kHitPick };

lv_obj_t* box(lv_obj_t* parent) {
  lv_obj_t* o = lv_obj_create(parent);
  noStyle(o);
  lv_obj_set_style_bg_opa(o, LV_OPA_TRANSP, 0);
  return o;
}

lv_obj_t* text(lv_obj_t* parent, const lv_font_t* f, uint32_t col) {
  lv_obj_t* l = lv_label_create(parent);
  lv_obj_set_style_text_font(l, f, 0);
  lv_obj_set_style_text_color(l, lv_color_hex(col), 0);
  return l;
}

// A small rounded button (the stepper's - / +, the picker's arrow).
lv_obj_t* smallBtn(lv_obj_t* parent, const char* t, int w) {
  lv_obj_t* l = lv_label_create(parent);
  lv_obj_set_size(l, w, 30);
  lv_obj_set_style_text_font(l, &dm_font_20, 0);
  lv_obj_set_style_text_color(l, lv_color_white(), 0);
  lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_set_style_pad_top(l, 2, 0);
  lv_obj_set_style_radius(l, 8, 0);
  lv_obj_set_style_bg_color(l, lv_color_hex(kColTile), 0);
  lv_obj_set_style_bg_opa(l, LV_OPA_COVER, 0);
  lv_obj_set_style_border_color(l, lv_color_hex(0x3A4354), 0);
  lv_obj_set_style_border_width(l, 1, 0);
  lv_label_set_text(l, t);
  return l;
}

uint32_t rgb565to24(uint16_t v) {
  return (uint32_t(((v >> 11) & 0x1F) * 255 / 31) << 16) | (uint32_t(((v >> 5) & 0x3F) * 255 / 63) << 8) |
         uint32_t((v & 0x1F) * 255 / 31);
}
}  // namespace

void AppUi::lvDrawSettings(const SettingsUi::TView& v) {
  LvChat* c = lvc_;
  using TK = SettingsUi::TKind;
  const bool tb = tb_nav_;  // the trackball's selection is only shown while it is used
  // The signature: everything that is drawn.
  uint32_t sig = fnv(2166136261u, &v.mode, sizeof(v.mode));
  sig = fnv(sig, v.title, std::strlen(v.title));
  sig = fnv(sig, &tb, sizeof(tb));
  for (int t = 0; t < v.ntiles; ++t) {
    const SettingsUi::TTile& w = v.tiles[t];
    sig = fnv(sig, w.sub, std::strlen(w.sub));
    sig = fnv(sig, w.sub2, std::strlen(w.sub2));
    const uint8_t f[3] = {uint8_t(w.on), uint8_t(w.changed), uint8_t(w.sel && tb)};
    sig = fnv(sig, f, sizeof(f));
  }
  for (int k = 0; k < v.nitems; ++k) {
    const SettingsUi::TItem& w = v.items[k];
    sig = fnv(sig, w.value, std::strlen(w.value));
    const uint8_t f[7] = {w.on, w.locked, w.changed, uint8_t(w.sel && tb), w.editing, w.armed, uint8_t(w.cur)};
    sig = fnv(sig, f, sizeof(f));
  }
  const int pk[3] = {v.npick, v.pick_cur, tb ? v.pick_sel : -1};
  sig = fnv(sig, pk, sizeof(pk));
  sig = fnv(sig, v.filter, std::strlen(v.filter));
  // A new page starts at the top.
  const uint32_t page = fnv(fnv(2166136261u, &v.mode, sizeof(v.mode)), v.title, std::strlen(v.title));
  if (page != c->spage) {
    c->spage = page;
    set_scroll_ = 0;
    c->ssel_seen = -99;
    c->sfresh = true;
  }

  if (sig != c->ssig) {
    c->ssig = sig;
    lv_obj_clean(c->sx);
    c->nhit = 0;
    c->ssel_obj = c->scur_obj = nullptr;
    auto hit = [&](lv_obj_t* o, uint8_t act, int def, int arg) {
      if (c->nhit < LvChat::kHits) c->hit[c->nhit++] = {o, act, int16_t(def), int8_t(arg)};
    };
    auto frame = [&](lv_obj_t* o, bool sel, uint32_t border) {
      lv_obj_set_style_radius(o, 10, 0);
      lv_obj_set_style_bg_color(o, lv_color_hex(kColTile), 0);
      lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
      lv_obj_set_style_border_width(o, sel ? 3 : 2, 0);
      lv_obj_set_style_border_color(o, lv_color_hex(sel ? 0x00FFFF : border), 0);
    };

    if (v.mode == SettingsUi::TMode::Home) {
      // The two networks as cards, then the other groups as tiles (3 per row).
      lv_obj_t* cards = box(c->sx);
      lv_obj_set_size(cards, LV_PCT(100), LV_SIZE_CONTENT);
      lv_obj_set_style_pad_column(cards, 6, 0);
      lv_obj_set_flex_flow(cards, LV_FLEX_FLOW_ROW);
      lv_obj_t* grid = box(c->sx);
      lv_obj_set_size(grid, LV_PCT(100), LV_SIZE_CONTENT);
      lv_obj_set_style_pad_column(grid, 6, 0);
      lv_obj_set_style_pad_row(grid, 6, 0);
      lv_obj_set_flex_flow(grid, LV_FLEX_FLOW_ROW_WRAP);
      for (int t = 0; t < v.ntiles; ++t) {
        const SettingsUi::TTile& w = v.tiles[t];
        const bool mc = std::strcmp(w.name, "MeshCore") == 0;
        lv_obj_t* o = box(w.card ? cards : grid);
        frame(o, w.sel && tb, kColLine);
        lv_obj_set_style_pad_all(o, 6, 0);
        if (w.sel && tb) c->ssel_obj = o;
        if (w.card) {
          lv_obj_set_flex_grow(o, 1);
          lv_obj_set_height(o, 66);
          lv_obj_t* n = text(o, &dm_font_16, mc ? kColMc : kColMt);
          lv_obj_set_pos(n, 0, 0);
          setText(n, w.name);
          lv_obj_t* pill = text(o, &dm_font_12, 0x0E1116);
          pillStyle(pill, 0x0E1116, w.on ? 0x3DD68C : 0x5A6270);
          lv_obj_align(pill, LV_ALIGN_TOP_RIGHT, 0, 1);
          setText(pill, w.on ? "ON" : "OFF");
          for (int r = 0; r < 2; ++r) {
            lv_obj_t* l = text(o, &dm_font_12, kColMuted);
            lv_obj_set_size(l, 136, 16);
            lv_obj_set_pos(l, 0, 22 + r * 16);
            lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
            setText(l, r ? w.sub2 : w.sub);  // "%s · %s": the captured words (send on ...) are translated
          }
        } else {
          lv_obj_set_size(o, (kW - 12 - 12) / 3, 54);
          lv_obj_t* dot = box(o);
          lv_obj_set_size(dot, 8, 8);
          lv_obj_set_pos(dot, 0, 5);
          lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
          lv_obj_set_style_bg_color(dot, c565(w.color), 0);
          lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
          lv_obj_t* n = text(o, &dm_font_14, 0xFFFFFF);  // one line each (fixed height: LONG_DOT cuts)
          lv_obj_set_pos(n, 12, 0);
          lv_obj_set_size(n, 72, 18);
          lv_label_set_long_mode(n, LV_LABEL_LONG_DOT);
          setText(n, w.name);
          lv_obj_t* l = text(o, &dm_font_12, kColMuted);
          lv_obj_set_pos(l, 0, 22);
          lv_obj_set_size(l, 84, 16);
          lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
          setText(l, w.sub);
        }
        if (w.changed) {  // unsaved changes in the group: an amber dot in the corner
          lv_obj_t* d = box(o);
          lv_obj_set_size(d, 8, 8);
          lv_obj_align(d, LV_ALIGN_BOTTOM_RIGHT, 0, 0);
          lv_obj_set_style_radius(d, LV_RADIUS_CIRCLE, 0);
          lv_obj_set_style_bg_color(d, lv_color_hex(kColMt), 0);
          lv_obj_set_style_bg_opa(d, LV_OPA_COVER, 0);
        }
        hit(o, kHitTile, -1, t);
      }
    } else if (v.mode == SettingsUi::TMode::Group) {
      for (int k = 0; k < v.nitems; ++k) {
        const SettingsUi::TItem& w = v.items[k];
        lv_obj_t* row = box(c->sx);
        lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
        lv_obj_set_style_min_height(row, 40, 0);
        lv_obj_set_style_pad_hor(row, 6, 0);
        lv_obj_set_style_pad_ver(row, 4, 0);
        lv_obj_set_style_pad_row(row, 4, 0);
        lv_obj_set_style_radius(row, 8, 0);
        lv_obj_set_style_border_side(row, w.sel && tb ? LV_BORDER_SIDE_FULL : LV_BORDER_SIDE_BOTTOM, 0);
        lv_obj_set_style_border_width(row, w.sel && tb ? 2 : 1, 0);
        lv_obj_set_style_border_color(row, lv_color_hex(w.sel && tb ? 0x00FFFF : kColLine), 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
        if (w.locked) lv_obj_set_style_opa(row, LV_OPA_40, 0);
        if (w.sel && tb) c->ssel_obj = row;
        hit(row, kHitItem, w.def, 0);
        lv_obj_t* line = box(row);
        lv_obj_set_size(line, LV_PCT(100), LV_SIZE_CONTENT);
        lv_obj_set_style_pad_column(line, 6, 0);
        lv_obj_set_flex_flow(line, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(line, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        // The label (amber = changed, not saved) and "restart" for radio settings.
        lv_obj_t* lab = text(line, &dm_font_16, w.changed ? kColMt : 0xFFFFFF);
        lv_obj_set_flex_grow(lab, 1);
        lv_obj_set_height(lab, 20);  // one line: a long label is cut with "..." instead of wrapping
        lv_label_set_long_mode(lab, LV_LABEL_LONG_DOT);
        setText(lab, w.label);
        if (w.restart) {  // needs a restart (radio): a small amber symbol, so the label keeps its room
          lv_obj_t* r = text(line, &dm_font_14, kColMt);
          lv_label_set_text(r, LV_SYMBOL_REFRESH);
        }
        switch (w.kind) {
          case TK::Bool: {  // a switch
            lv_obj_t* tr = box(line);
            lv_obj_set_size(tr, 48, 28);
            lv_obj_set_style_radius(tr, 14, 0);
            lv_obj_set_style_bg_color(tr, lv_color_hex(w.on ? 0x3DD68C : 0x3A4354), 0);
            lv_obj_set_style_bg_opa(tr, LV_OPA_COVER, 0);
            lv_obj_t* kn = box(tr);
            lv_obj_set_size(kn, 22, 22);
            lv_obj_set_pos(kn, w.on ? 23 : 3, 3);
            lv_obj_set_style_radius(kn, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_color(kn, lv_color_hex(0x0E1116), 0);
            lv_obj_set_style_bg_opa(kn, LV_OPA_COVER, 0);
            hit(tr, kHitItem, w.def, 0);
            break;
          }
          case TK::Int: {  // - value +
            lv_obj_t* m = smallBtn(line, "-", 34);
            lv_obj_t* val = text(line, &dm_font_14, w.editing ? 0xFFE000 : 0xFFFFFF);
            lv_obj_set_width(val, 62);
            lv_obj_set_style_text_align(val, LV_TEXT_ALIGN_CENTER, 0);
            lv_label_set_long_mode(val, LV_LABEL_LONG_DOT);
            setText(val, w.value);
            lv_obj_t* p = smallBtn(line, "+", 34);
            hit(m, kHitStep, w.def, -1);
            hit(p, kHitStep, w.def, 1);
            break;
          }
          case TK::Pick: {  // the value and an arrow: the picker
            lv_obj_t* val = text(line, &dm_font_14, 0xC7CEDA);
            lv_obj_set_style_max_width(val, 130, 0);
            lv_label_set_long_mode(val, LV_LABEL_LONG_DOT);
            setRaw(val, w.value);
            lv_obj_t* a = text(line, &dm_font_14, kColMuted);
            lv_label_set_text(a, LV_SYMBOL_RIGHT);
            break;
          }
          case TK::Action: {
            lv_obj_t* val = text(line, &dm_font_12, w.armed ? 0xFF6B6B : kColMuted);
            lv_obj_set_style_max_width(val, 120, 0);
            lv_label_set_long_mode(val, LV_LABEL_LONG_DOT);
            setText(val, w.value);
            lv_obj_t* a = text(line, &dm_font_14, kColMuted);
            lv_label_set_text(a, LV_SYMBOL_RIGHT);
            break;
          }
          case TK::Text: break;  // the field is on its own line below
          case TK::Seg: break;   // the buttons are on their own line below
        }
        if (w.kind == TK::Text) {  // a text field (tap = type; tap again or Enter = done)
          lv_obj_t* f = text(row, &dm_font_14, w.raw ? 0xFFFFFF : kColMuted);
          lv_obj_set_width(f, LV_PCT(100));
          lv_obj_set_style_bg_color(f, lv_color_hex(kColTile), 0);
          lv_obj_set_style_bg_opa(f, LV_OPA_COVER, 0);
          lv_obj_set_style_border_width(f, w.editing ? 2 : 1, 0);
          lv_obj_set_style_border_color(f, lv_color_hex(w.editing ? 0xFFE000 : 0x3A4354), 0);
          lv_obj_set_style_radius(f, 6, 0);
          lv_obj_set_style_pad_hor(f, 6, 0);
          lv_obj_set_style_pad_ver(f, 5, 0);
          lv_label_set_long_mode(f, LV_LABEL_LONG_DOT);
          char t[80];
          snprintf(t, sizeof(t), "%s%s", w.value, w.editing ? "_" : "");
          if (w.raw || w.editing) setRaw(f, t);
          else setText(f, t);
        } else if (w.kind == TK::Seg) {  // 2-3 choices as buttons
          lv_obj_t* sg = box(row);
          lv_obj_set_size(sg, LV_PCT(100), LV_SIZE_CONTENT);
          lv_obj_set_style_bg_color(sg, lv_color_hex(kColTile), 0);
          lv_obj_set_style_bg_opa(sg, LV_OPA_COVER, 0);
          lv_obj_set_style_radius(sg, 8, 0);
          lv_obj_set_style_pad_all(sg, 3, 0);
          lv_obj_set_style_pad_column(sg, 3, 0);
          lv_obj_set_flex_flow(sg, LV_FLEX_FLOW_ROW);
          for (int j = 0; j < w.nseg; ++j) {
            lv_obj_t* b = text(sg, &dm_font_14, j == w.cur ? 0x0E1116 : 0xC7CEDA);
            lv_obj_set_flex_grow(b, 1);
            lv_obj_set_height(b, 28);
            lv_obj_set_style_pad_top(b, 6, 0);
            lv_obj_set_style_text_align(b, LV_TEXT_ALIGN_CENTER, 0);
            lv_obj_set_style_radius(b, 6, 0);
            lv_obj_set_style_bg_color(b, lv_color_hex(0xE8ECF2), 0);
            lv_obj_set_style_bg_opa(b, j == w.cur ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
            lv_label_set_long_mode(b, LV_LABEL_LONG_DOT);
            setText(b, w.seg[j]);
            hit(b, kHitSeg, w.def, j);
          }
        }
      }
    } else {  // the picker: filter line, then the options with a radio mark
      lv_obj_t* fl = text(c->sx, &dm_font_14, v.filter[0] ? 0xFFFFFF : kColMuted);
      lv_obj_set_width(fl, LV_PCT(100));
      lv_obj_set_style_pad_hor(fl, 4, 0);
      if (v.filter[0]) {
        char t[48];
        snprintf(t, sizeof(t), LV_SYMBOL_EDIT " %s_", v.filter);
        setRaw(fl, t);
      } else {
        setText(fl, "Type to filter, tap to choose");
      }
      for (int k = 0; k < v.npick; ++k) {
        const bool cur = k == v.pick_cur, sel = tb && k == v.pick_sel;
        lv_obj_t* row = box(c->sx);
        lv_obj_set_size(row, LV_PCT(100), 34);
        lv_obj_set_style_pad_hor(row, 8, 0);
        lv_obj_set_style_pad_column(row, 10, 0);
        lv_obj_set_style_radius(row, 8, 0);
        lv_obj_set_style_border_side(row, sel ? LV_BORDER_SIDE_FULL : LV_BORDER_SIDE_BOTTOM, 0);
        lv_obj_set_style_border_width(row, sel ? 2 : 1, 0);
        lv_obj_set_style_border_color(row, lv_color_hex(sel ? 0x00FFFF : kColLine), 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_t* r = box(row);
        lv_obj_set_size(r, 18, 18);
        lv_obj_set_style_radius(r, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_border_width(r, cur ? 5 : 2, 0);
        lv_obj_set_style_border_color(r, lv_color_hex(cur ? rgb565to24(v.color) : 0x5A6270), 0);
        lv_obj_t* l = text(row, &dm_font_16, cur ? 0xFFFFFF : 0xC7CEDA);
        lv_obj_set_flex_grow(l, 1);
        lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
        setRaw(l, menu_->pickOpt(k));
        if (sel) c->ssel_obj = row;
        if (cur) c->scur_obj = row;
        hit(row, kHitPick, -1, k);
      }
      if (!v.npick) {
        lv_obj_t* l = text(c->sx, &dm_font_14, kColMuted);
        setText(l, "No match");
      }
    }
  }

  // The Save bar: changes not saved (Cancel / Save), or a short message from the menu.
  const bool bar = v.changed || v.note[0];
  if (bar) {
    lv_obj_clear_flag(c->sbar, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(c->sbar);
    if (v.note[0]) setText(c->sbar_lab, v.note);
    else setText(c->sbar_lab, "Unsaved changes");
    lv_obj_set_style_text_color(c->sbar_lab, v.note[0] ? c565(v.note_fg) : lv_color_hex(kColMt), 0);
    for (int b = 0; b < 2; ++b) {
      if (v.changed) lv_obj_clear_flag(c->sbar_btn[b], LV_OBJ_FLAG_HIDDEN);
      else lv_obj_add_flag(c->sbar_btn[b], LV_OBJ_FLAG_HIDDEN);
      const bool sel = tb && (b == 0 ? v.cancel_sel : v.save_sel);
      lv_obj_set_style_border_width(c->sbar_btn[b], sel ? 2 : 0, 0);
    }
  } else {
    lv_obj_add_flag(c->sbar, LV_OBJ_FLAG_HIDDEN);
  }
  lv_obj_set_style_pad_bottom(c->sx, bar ? 48 : 6, 0);

  // Scrolling: the finger (set_scroll_), or the trackball's row brought into view.
  lv_obj_update_layout(c->sx);
  const int sel_key = v.mode == SettingsUi::TMode::Picker ? v.pick_sel : v.mode == SettingsUi::TMode::Home ? 1000 : 2000;
  if (tb && c->ssel_obj) {
    int key = sel_key;
    for (int k = 0; k < v.nitems; ++k)
      if (v.items[k].sel) key += v.items[k].def;
    for (int t = 0; t < v.ntiles; ++t)
      if (v.tiles[t].sel) key += t;
    if (key != c->ssel_seen) {
      c->ssel_seen = key;
      lv_obj_scroll_to_view(c->ssel_obj, LV_ANIM_OFF);
      set_scroll_ = lv_obj_get_scroll_y(c->sx);
    }
  }
  if (c->sfresh) {  // the picker opens at its current choice
    c->sfresh = false;
    if (c->scur_obj) {
      lv_obj_scroll_to_view(c->scur_obj, LV_ANIM_OFF);
      set_scroll_ = lv_obj_get_scroll_y(c->sx);
    }
  }
  const int max = lv_obj_get_scroll_y(c->sx) + lv_obj_get_scroll_bottom(c->sx);
  if (set_scroll_ > max) set_scroll_ = max;
  if (set_scroll_ < 0) set_scroll_ = 0;
  if (lv_obj_get_scroll_y(c->sx) != set_scroll_) lv_obj_scroll_to_y(c->sx, set_scroll_, LV_ANIM_OFF);
}

// Subscreen with a data model: the rows in Settings style (label on the left, value on the right,
// selected = light blue bar, yellow when it waits for a second click). A large QR code (qrSize > 104,
// e.g. Bug report) fills the left side, and only PanelView::side is shown on the right.
void AppUi::lvDrawPanel() {
  LvChat* c = lvc_;
  const PanelView& v = pview_;
  // Which panel is drawn: the SOS confirmation has none, Status is AppUi's own.
  const Panel* p = (sos_confirm_ || upd_notice_) ? nullptr : scr_ == ScrStatus ? &status_panel_ : panel_;
  const char* q = p ? p->qrText() : nullptr;
  const int qs = q ? p->qrSize() : 0;
  const bool big = q && qs > 104;
  auto show = [](lv_obj_t* o, bool on) {
    if (on) lv_obj_clear_flag(o, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
  };
  show(c->ptb, false);  // the title and time are drawn in the header (lvDrawChat)
  for (lv_obj_t* o : {c->pstat, c->pstat2, c->plist, c->pnote, c->pbottom}) show(o, !big);
  for (lv_obj_t* l : c->pside) show(l, big);

  char t[64];
  snprintf(t, sizeof(t), "%s%s%s", v.title[0] ? v.title : (p ? p->title() : ""),
           v.scroll_up ? "  " LV_SYMBOL_UP : "", v.scroll_down ? "  " LV_SYMBOL_DOWN : "");
  setText(c->ptitle, t);
  setText(c->ptime, v.status3);
  setText(c->pstat, v.status);
  lv_obj_set_style_text_color(c->pstat, c565(v.status_fg), 0);
  setText(c->pstat2, v.status2);
  // QR code: small (e.g. "About") to the right of the list, large at the top left.
  if (c->pqr && (!q || qs != c->pqr_size)) {
    lv_obj_del(c->pqr);
    c->pqr = nullptr;
  }
  if (q && !c->pqr) {
    c->pqr = lv_qrcode_create(c->pp, qs, lv_color_black(), lv_color_white());
    c->pqr_size = qs;
    c->pqr_text[0] = '\0';
    lv_obj_add_flag(c->pqr, LV_OBJ_FLAG_IGNORE_LAYOUT);
    lv_obj_set_style_border_color(c->pqr, lv_color_white(), 0);
    lv_obj_set_style_border_width(c->pqr, big ? 4 : 3, 0);
    if (big) lv_obj_align(c->pqr, LV_ALIGN_TOP_LEFT, 0, 1);
    else lv_obj_align(c->pqr, LV_ALIGN_TOP_RIGHT, -5, kPTitleH + 17 + 16 + 2);  // ud for listen
  }
  if (q && std::strcmp(q, c->pqr_text) != 0) {
    snprintf(c->pqr_text, sizeof(c->pqr_text), "%s", q);
    lv_qrcode_update(c->pqr, q, uint32_t(std::strlen(q)));
  }
  if (big) {  // the text to the right of the code, with space: explanation, warning, help at the bottom
    const int x = qs + 8 + 12;
    const char* txt[3] = {v.side, v.note, v.hint};
    const uint16_t col[3] = {color::White, v.note_fg, color::Gray};
    for (int i = 0; i < 3; ++i) {
      lv_obj_t* l = c->pside[i];
      lv_obj_set_width(l, kW - x - 2);
      setText(l, txt[i]);
      lv_obj_set_style_text_color(l, c565(col[i]), 0);
      if (i == 0) {
        lv_obj_set_pos(l, x, 4);
        lv_obj_update_layout(l);  // the height after wrapping, before the warning is placed below
      } else if (i == 1) lv_obj_align_to(l, c->pside[0], LV_ALIGN_OUT_BOTTOM_LEFT, 0, 12);
      else lv_obj_align(l, LV_ALIGN_BOTTOM_LEFT, x, -4);
    }
    return;
  }
  const int roww = q ? kW - qs - 14 : kW;
  for (int r = 0; r < kPanelRows; ++r) {
    lv_obj_t* row = c->prow[r];
    lv_obj_set_width(row, roww);
    if (r >= v.nrows) {
      lv_obj_add_flag(row, LV_OBJ_FLAG_HIDDEN);
      continue;
    }
    lv_obj_clear_flag(row, LV_OBJ_FLAG_HIDDEN);
    const PanelRow& w = v.rows[r];
    uint16_t bg = 0, fl = w.fg, fv = w.vfg;
    bool fill = false;
    if (w.kind == PanelRow::Header) {
      fill = true;
      bg = w.sel ? color::Select : w.fg;
      fl = color::Black;
    } else if (w.sel) {
      fill = true;
      bg = w.confirm ? color::Yellow : color::Select;
      fl = fv = color::Black;
    }
    setText(c->plab[r], w.label);
    setText(c->pval[r], w.value);
    // The value (right-aligned) gets the room next to the label, not a fixed width: before,
    // e.g. GPS status' "9 used, 12 seen, HDOP 1.2" was shortened even though the label was short.
    {
      lv_point_t ls;
      lv_txt_get_size(&ls, lv_label_get_text(c->plab[r]), &dm_font_14, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
      int maxv = roww - 10 /* pad */ - 6 /* mellemrum */ - ls.x;
      if (maxv < 80) maxv = 80;  // then the label is shortened, not the value
      lv_obj_set_style_max_width(c->pval[r], maxv, 0);
    }
    lv_obj_set_style_bg_color(row, c565(bg), 0);
    lv_obj_set_style_bg_opa(row, fill ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    lv_obj_set_style_radius(row, w.kind == PanelRow::Header ? 4 : 0, 0);
    lv_obj_set_height(row, w.kind == PanelRow::Blank ? 6 : kSRowH);
    lv_obj_set_style_text_color(c->plab[r], c565(fl), 0);
    lv_obj_set_style_text_color(c->pval[r], c565(fv), 0);
  }
  setText(c->pnote, v.note);
  lv_obj_set_style_text_color(c->pnote, c565(v.note_fg), 0);
  if (v.input) {
    snprintf(t, sizeof(t), "> %s", v.input_text);
    setText(c->pbottom, t);
    lv_obj_set_style_bg_opa(c->pbottom, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(c->pbottom, lv_color_black(), 0);
  } else {
    setText(c->pbottom, v.hint);
    lv_obj_set_style_bg_opa(c->pbottom, LV_OPA_TRANSP, 0);
    lv_obj_set_style_text_color(c->pbottom, c565(color::Gray), 0);
  }
}

int AppUi::lvPanelRowAt(int y) const {
  const LvChat* c = lvc_;
  if (!c) return -1;
  for (int r = 0; r < pview_.nrows && r < kPanelRows; ++r) {
    if (lv_obj_has_flag(c->prow[r], LV_OBJ_FLAG_HIDDEN)) continue;
    lv_area_t a;
    lv_obj_get_coords(c->prow[r], &a);
    if (y >= a.y1 && y <= a.y2) return pview_.rows[r].kind == PanelRow::Item ? r : -1;
  }
  return -1;
}

int AppUi::lvPanelTop() const {
  return lvc_ && lv_obj_has_flag(lvc_->tabs, LV_OBJ_FLAG_HIDDEN) ? 0 : kTabH;  // no header over a large QR
}

// The map: the tiles around the center (up to 3 x 2), then markers and the text lines.
void AppUi::lvDrawMap() {
  LvChat* c = lvc_;
  const int W = kW, H = kMainH;
  const bool have = map_ && map_->hasMaps();
  if (have) lv_obj_add_flag(c->mempty, LV_OBJ_FLAG_HIDDEN);
  else lv_obj_clear_flag(c->mempty, LV_OBJ_FLAG_HIDDEN);
  int used = 0;
  if (have) {
    const int z = map_->zoom();
    const double ox = map_->cx() - W / 2.0, oy = map_->cy() - H / 2.0;  // the screen's top left
    const int tx0 = int(std::floor(ox / MapView::kTile)), ty0 = int(std::floor(oy / MapView::kTile));
    for (int ty = ty0; ty * MapView::kTile < oy + H && used < LvChat::kMapImgs; ++ty) {
      for (int tx = tx0; tx * MapView::kTile < ox + W && used < LvChat::kMapImgs; ++tx) {
        int st = 0;
        const uint16_t* px = map_->tile(z, tx, ty, st);
        lv_obj_t* im = c->mimg[used];
        lv_img_dsc_t& ds = c->mdsc[used];
        ++used;
        if (!px) {
          lv_obj_add_flag(im, LV_OBJ_FLAG_HIDDEN);
          continue;
        }
        if (ds.data != reinterpret_cast<const uint8_t*>(px)) {
          lv_img_cache_invalidate_src(&ds);  // same descriptor, new content
          ds.data = reinterpret_cast<const uint8_t*>(px);
          lv_img_set_src(im, &ds);
          lv_obj_invalidate(im);
        }
        lv_obj_set_pos(im, int(std::lround(tx * double(MapView::kTile) - ox)),
                       int(std::lround(ty * double(MapView::kTile) - oy)));
        lv_obj_clear_flag(im, LV_OBJ_FLAG_HIDDEN);
      }
    }
  }
  for (int i = used; i < LvChat::kMapImgs; ++i) lv_obj_add_flag(c->mimg[i], LV_OBJ_FLAG_HIDDEN);

  // Tracks: the points (Mercator 0..1) are converted to the screen; only segments in/near the view, and
  // points less than 2 px from the previous one are skipped (so a long track costs little).
  for (int k = 0; k < 2; ++k) {
    int seg = 0;
    const Track* tr = nullptr;
    if (have && track_) tr = k == 0 ? &track_->live() : &track_->shown();
    if (tr && tr->count() > 1) {
      const double ws = double(MapView::kTile) * double(1u << map_->zoom());
      const double ox = map_->cx() - W / 2.0, oy = map_->cy() - H / 2.0;
      int n = 0;
      int lx = 0, ly = 0;
      auto finish = [&]() {
        if (n >= 2 && seg < LvChat::kTrkSeg) {
          lv_line_set_points(c->tline[k][seg], c->tpts[k][seg], uint16_t(n));
          lv_obj_clear_flag(c->tline[k][seg], LV_OBJ_FLAG_HIDDEN);
          ++seg;
        }
        n = 0;
      };
      const TrackPt* p = tr->points();
      for (int i = 0; i < tr->count() && seg < LvChat::kTrkSeg; ++i) {
        const double x = p[i].mx * ws - ox, y = p[i].my * ws - oy;
        if (x < -W || x > 2 * W || y < -H || y > 2 * H) {  // far outside: break the segment
          finish();
          continue;
        }
        const int ix = int(x), iy = int(y);
        if (n && std::abs(ix - lx) < 2 && std::abs(iy - ly) < 2 && i + 1 < tr->count()) continue;
        c->tpts[k][seg][n++] = {lv_coord_t(ix), lv_coord_t(iy)};
        lx = ix, ly = iy;
        if (n == LvChat::kTrkPts) {  // full segment: the next one starts at the same point
          finish();
          if (seg < LvChat::kTrkSeg) c->tpts[k][seg][n++] = {lv_coord_t(ix), lv_coord_t(iy)};
        }
      }
      finish();
    }
    for (int s = seg; s < LvChat::kTrkSeg; ++s) lv_obj_add_flag(c->tline[k][s], LV_OBJ_FLAG_HIDDEN);
  }

  // Geocaches (from zoom 10): the target first, then those in the view.
  {
    int shown_c = 0;
    const int tgt = caches_ ? caches_->target() : -1;
    if (have && caches_ && map_->zoom() >= 10) {
      const double ws = double(MapView::kTile) * double(1u << map_->zoom());
      const double ox = map_->cx() - W / 2.0, oy = map_->cy() - H / 2.0;
      auto place = [&](int i) {
        const Geocache& g = caches_->at(i);
        if (g.found == 3) return;  // removed from the list
        const double x = g.mx * ws - ox, y = g.my * ws - oy;
        if (x < -6 || x > W + 6 || y < -6 || y > H + 6 || shown_c >= LvChat::kCacheMarks) return;
        lv_obj_t* d = c->cdot[shown_c];
        lv_obj_t* l = c->clab[shown_c];
        ++shown_c;
        const uint16_t col = g.found == 1 ? color::Gray : Caches::typeColor(g.type);
        lv_obj_set_style_bg_color(d, c565(col), 0);
        lv_obj_set_style_border_color(d, i == tgt ? lv_color_hex(0xFFB000) : lv_color_black(), 0);
        lv_obj_set_pos(d, int(x) - 5, int(y) - 5);
        lv_obj_clear_flag(d, LV_OBJ_FLAG_HIDDEN);
        if (map_->zoom() >= 14 || i == tgt) {
          lv_label_set_text(l, g.code);
          lv_obj_set_pos(l, int(x) + 7, int(y) - 7);
          lv_obj_clear_flag(l, LV_OBJ_FLAG_HIDDEN);
        } else {
          lv_obj_add_flag(l, LV_OBJ_FLAG_HIDDEN);
        }
      };
      if (tgt >= 0) place(tgt);
      for (int i = 0; i < caches_->count() && shown_c < LvChat::kCacheMarks; ++i)
        if (i != tgt) place(i);
    }
    for (int i = shown_c; i < LvChat::kCacheMarks; ++i) {
      lv_obj_add_flag(c->cdot[i], LV_OBJ_FLAG_HIDDEN);
      lv_obj_add_flag(c->clab[i], LV_OBJ_FLAG_HIDDEN);
    }
    // The navigation line from own position to the target.
    MapMarker self[1];
    bool nav = false;
    if (have && tgt >= 0 && markers_ && markers_(self, 1) > 0 && self[0].kind == 0) {
      const Geocache& g = caches_->at(tgt);
      const double ox = map_->cx() - W / 2.0, oy = map_->cy() - H / 2.0;
      const double ws = double(MapView::kTile) * double(1u << map_->zoom());
      auto clamp = [](double v) { return lv_coord_t(v < -30000 ? -30000 : v > 30000 ? 30000 : v); };
      c->cnav_pts[0] = {clamp(map_->worldX(self[0].lon) - ox), clamp(map_->worldY(self[0].lat) - oy)};
      c->cnav_pts[1] = {clamp(g.mx * ws - ox), clamp(g.my * ws - oy)};
      lv_line_set_points(c->cnav, c->cnav_pts, 2);
      nav = true;
    }
    if (nav) lv_obj_clear_flag(c->cnav, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(c->cnav, LV_OBJ_FLAG_HIDDEN);
  }

  // Markers: own position (blue) and nodes in the contact color, with name.
  static MapMarker mk[LvChat::kMapMarks];
  const int nm = (have && markers_) ? markers_(mk, LvChat::kMapMarks) : 0;
  int shown = 0;
  for (int i = 0; i < nm; ++i) {
    const double x = map_->worldX(mk[i].lon) - (map_->cx() - W / 2.0);
    const double y = map_->worldY(mk[i].lat) - (map_->cy() - H / 2.0);
    if (x < -20 || x > W + 20 || y < -20 || y > H + 20) continue;
    lv_obj_t* d = c->mdot[shown];
    lv_obj_t* l = c->mlab[shown];
    ++shown;
    const bool self = mk[i].kind == 0;
    const int sz = self ? 14 : 10;
    lv_obj_set_size(d, sz, sz);
    lv_obj_set_style_radius(d, mk[i].kind == 3 ? 2 : LV_RADIUS_CIRCLE, 0);  // delt lokation: firkant
    lv_obj_set_pos(d, int(x) - sz / 2, int(y) - sz / 2);
    lv_obj_set_style_bg_color(d, self ? c565(0x041F) : c565(mk[i].color), 0);
    lv_obj_set_style_bg_opa(d, LV_OPA_COVER, 0);
    lv_obj_clear_flag(d, LV_OBJ_FLAG_HIDDEN);
    if (!self && mk[i].label[0]) {
      setText(l, mk[i].label);
      lv_obj_set_style_text_color(l, c565(mk[i].color), 0);
      lv_obj_set_pos(l, int(x) + 7, int(y) - 8);
      lv_obj_clear_flag(l, LV_OBJ_FLAG_HIDDEN);
    } else {
      lv_obj_add_flag(l, LV_OBJ_FLAG_HIDDEN);
    }
  }
  for (int i = shown; i < LvChat::kMapMarks; ++i) {
    lv_obj_add_flag(c->mdot[i], LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(c->mlab[i], LV_OBJ_FLAG_HIDDEN);
  }
  // Direction of travel: an arrow (tip 18 px from the dot) on own position when the GPS gives a heading.
  {
    bool arrow = false;
    if (nm > 0 && mk[0].kind == 0 && mk[0].heading >= 0) {
      const double x = map_->worldX(mk[0].lon) - (map_->cx() - W / 2.0);
      const double y = map_->worldY(mk[0].lat) - (map_->cy() - H / 2.0);
      const double a = mk[0].heading * 3.14159265358979 / 180.0;
      auto pt = [&](double r, double da) {
        return lv_point_t{lv_coord_t(x + r * std::sin(a + da)), lv_coord_t(y - r * std::cos(a + da))};
      };
      c->harrow_pts[0] = pt(10, -0.55);
      c->harrow_pts[1] = pt(19, 0);
      c->harrow_pts[2] = pt(10, 0.55);
      lv_line_set_points(c->harrow, c->harrow_pts, 3);
      lv_obj_move_foreground(c->harrow);
      arrow = true;
    }
    if (arrow) lv_obj_clear_flag(c->harrow, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(c->harrow, LV_OBJ_FLAG_HIDDEN);
  }

  if (have) {
    char t[64];
    MapMarker self[1];
    const int tgt = caches_ ? caches_->target() : -1;
    if (note_[0]) {
      snprintf(t, sizeof(t), "%s", note_);
    } else if (tgt >= 0 && markers_ && markers_(self, 1) > 0 && self[0].kind == 0) {
      // Navigation: distance and direction to the target.
      const Geocache& g = caches_->at(tgt);
      const double d = geoDistance(self[0].lat, self[0].lon, g.lat, g.lon);
      const double b = geoBearing(self[0].lat, self[0].lon, g.lat, g.lon);
      if (d < 1000) snprintf(t, sizeof(t), "-> %s  %d m %s (%.0f°)", g.code, int(d + 0.5), compass(b), b);
      else snprintf(t, sizeof(t), "-> %s  %.1f km %s (%.0f°)", g.code, d / 1000, compass(b), b);
    } else {
      snprintf(t, sizeof(t), "Zoom %d  %.5f, %.5f%s", map_->zoom(), map_->centerLat(), map_->centerLon(),
               map_follow_ ? "  (following)" : "");
    }
    setText(c->mapinfo, t);
    lv_obj_clear_flag(c->mapinfo, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(c->mattr, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(c->mapinfo);
    lv_obj_move_foreground(c->mattr);
    for (lv_obj_t* b : c->mbtn) {
      lv_obj_clear_flag(b, LV_OBJ_FLAG_HIDDEN);
      lv_obj_move_foreground(b);
    }
    for (lv_obj_t* r : c->mcross) {
      if (map_follow_) {
        lv_obj_add_flag(r, LV_OBJ_FLAG_HIDDEN);
      } else {
        lv_obj_clear_flag(r, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(r);
      }
    }
  } else {
    for (lv_obj_t* r : c->mcross) lv_obj_add_flag(r, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(c->mapinfo, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(c->mattr, LV_OBJ_FLAG_HIDDEN);
    for (lv_obj_t* b : c->mbtn) lv_obj_add_flag(b, LV_OBJ_FLAG_HIDDEN);
  }
}

void AppUi::lvDrawBottom() {
  LvChat* c = lvc_;

  // The special character bar.
  if (overlayOn()) {
    lv_obj_clear_flag(c->varbar, LV_OBJ_FLAG_HIDDEN);
    for (int i = 0; i < KeyMap::kMaxVariants; ++i) {
      lv_obj_t* v = c->var[i];
      if (i >= ov_n_) {
        lv_obj_add_flag(v, LV_OBJ_FLAG_HIDDEN);
        continue;
      }
      lv_obj_clear_flag(v, LV_OBJ_FLAG_HIDDEN);
      setText(v, ov_vars_[i]);
      const bool sel = i == ov_sel_;
      lv_obj_set_style_text_font(v, sel ? &dm_font_20 : &dm_font_14, 0);
      lv_obj_set_width(v, sel ? 26 : 18);
      lv_obj_set_style_bg_color(v, c565(color::Cyan), 0);
      lv_obj_set_style_bg_opa(v, sel ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
      lv_obj_set_style_radius(v, sel ? 6 : 0, 0);
      lv_obj_set_style_border_width(v, sel ? 2 : 0, 0);
      lv_obj_set_style_border_color(v, lv_color_black(), 0);
      lv_obj_set_style_pad_ver(v, sel ? 2 : 0, 0);
    }
    c->nvar = ov_n_;
  } else {
    lv_obj_add_flag(c->varbar, LV_OBJ_FLAG_HIDDEN);
  }

  // The emoji icon (only in Chat) and the picker.
  const bool chat = scr_ == ScrChat && !lv_panel_;
  if (!typing_) emo_open_ = false;
  const bool emo = emo_open_ && chat;
  if (chat) lv_obj_clear_flag(c->emobtn, LV_OBJ_FLAG_HIDDEN);
  else lv_obj_add_flag(c->emobtn, LV_OBJ_FLAG_HIDDEN);
  lv_obj_set_style_bg_opa(c->emobtn, emo ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
  if (emo) {
    lv_obj_clear_flag(c->emo, LV_OBJ_FLAG_HIDDEN);
    const int n = emojiCount();
    const int row = emo_sel_ / kEmoCols;
    if (row < c->emo_top) c->emo_top = row;
    if (row >= c->emo_top + kEmoRows) c->emo_top = row - kEmoRows + 1;
    for (int k = 0; k < kEmoCols * kEmoRows; ++k) {
      const int i = c->emo_top * kEmoCols + k;
      char u[5] = "";
      if (i < n) u[utf8(dm_emoji_at(g_order[i]), u)] = 0;
      setText(c->emocell[k], u);
      lv_obj_set_style_bg_opa(c->emocell[k], i == emo_sel_ ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    }
  } else {
    lv_obj_add_flag(c->emo, LV_OBJ_FLAG_HIDDEN);
  }

  // Indtastning.
  char in[sizeof(in_) + 48];
  if (typing_) {
    snprintf(in, sizeof(in), "%s%s: %s_", tgt_ == TgtMcDm ? "DM " : "", tgt_name_, in_);
    lv_obj_set_style_text_color(c->input, lv_color_white(), 0);
    setRaw(c->input, in);  // the typed text and the conversation's name
    return;
  } else if (scr_ == ScrContacts) {
    snprintf(in, sizeof(in), "Click/Enter on a contact: write DM");
    lv_obj_set_style_text_color(c->input, c565(color::Gray), 0);
  } else {
    snprintf(in, sizeof(in), "Type to send to %s", tgt_name_[0] ? tgt_name_ : "...");
    lv_obj_set_style_text_color(c->input, c565(color::Gray), 0);
  }
  setText(c->input, in);
}

bool AppUi::lvTap(int x, int y) {
  LvChat* c = lvc_;
  if (!c) return false;
  const bool top = !lv_obj_has_flag(c->nav, LV_OBJ_FLAG_HIDDEN);  // a main screen (as drawn)
  if (top && y >= kH - kNavH) {  // the bottom bar
    navGo(x / kNavW);
    return true;
  }
  if (top && y < kStatH) return true;  // the status bar (no buttons)
  if (top && (scr_ == ScrHome || scr_ == ScrChats) && !lv_panel_) return lvHomeTap(x, y);
  const int hdr = top ? kStatH : lv_obj_has_flag(c->tabs, LV_OBJ_FLAG_HIDDEN) ? 0 : kTabH;
  if (menu_open_ && y >= hdr) return lvMenuTap(x, y);  // the gear menu catches taps below the header
  if (!top && y < hdr) {  // the header: the back button, or the title (in the chat: the gear menu)
    tab_focus_ = false;
    if (x < kBackW + 8 || menu_open_) headerBack();
    else if (scr_ == ScrChat && gearAllowed() && !lv_panel_) openTitleMenu();
    return true;
  }
  if (scr_ == ScrMap) {  // the zoom/GPS buttons (a slightly larger field than the button)
    for (int i = 0; i < 4; ++i) {
      if (!c->mbtn[i] || lv_obj_has_flag(c->mbtn[i], LV_OBJ_FLAG_HIDDEN)) continue;
      lv_area_t a;
      lv_obj_get_coords(c->mbtn[i], &a);
      if (x >= a.x1 - 6 && x <= a.x2 + 6 && y >= a.y1 - 4 && y <= a.y2 + 4) {
        handleMapKey(i == 0 ? '+' : i == 1 ? '-' : i == 2 ? 'c' : 'm');
        return true;
      }
    }
    return true;
  }
  if (scr_ == ScrChat) {
    lv_area_t a;
    // The Send button and the quick replies (finger margin: the whole height of the row).
    if (!lv_obj_has_flag(c->sendbtn, LV_OBJ_FLAG_HIDDEN)) {
      lv_obj_get_coords(c->sendbtn, &a);
      if (x >= a.x1 - 8 && y >= a.y1 - 6 && y <= a.y2 + 6) {
        if (in_len_) send();
        else notify("Type a message, then tap Send");
        return true;
      }
    }
    if (!lv_obj_has_flag(c->qrow, LV_OBJ_FLAG_HIDDEN)) {
      lv_obj_get_coords(c->qrow, &a);
      if (y >= a.y1 && y <= a.y2) {
        for (int i = 0; i < kQuick; ++i) {
          if (lv_obj_has_flag(c->qbtn[i], LV_OBJ_FLAG_HIDDEN)) continue;
          lv_area_t b;
          lv_obj_get_coords(c->qbtn[i], &b);
          if (x >= b.x1 - 3 && x <= b.x2 + 3) {
            sendQuick(i);
            return true;
          }
        }
        return true;
      }
    }
    lv_obj_get_coords(c->emobtn, &a);
    if (!lv_obj_has_flag(c->emobtn, LV_OBJ_FLAG_HIDDEN) && x <= a.x2 + 6 && y >= a.y1 - 4) {
      emojiToggle();
      return true;
    }
    if (!lv_obj_has_flag(c->emo, LV_OBJ_FLAG_HIDDEN)) {
      lv_obj_get_coords(c->emo, &a);
      if (y >= a.y1 && y <= a.y2) {
        for (int k = 0; k < kEmoCols * kEmoRows; ++k) {
          lv_obj_get_coords(c->emocell[k], &a);
          if (x >= a.x1 && x <= a.x2 && y >= a.y1 && y <= a.y2) {
            emo_sel_ = c->emo_top * kEmoCols + k;
            emojiInsert(emo_sel_);
            break;
          }
        }
        dirty_ = true;
        return true;
      }
    }
    if (c->advbtn) {  // "Send advert" under a DM without a receipt (finger margin around the button)
      lv_obj_get_coords(c->advbtn, &a);
      if (x >= a.x1 - 8 && x <= a.x2 + 8 && y >= a.y1 - 8 && y <= a.y2 + 8) {
        const char* r = menu_ ? menu_->runAction(">advert_flood") : nullptr;
        snprintf(note_, sizeof(note_), "%s", r && *r ? r : "Advert could not be sent");
        note_ms_ = millis();
        dirty_ = true;
        return true;
      }
    }
    // (The channel's / DM partner's menu: a tap on the title in the header.)
    // Tap on a bubble with a location: show/save on the map (the gear still works).
    for (int k = 0; k < c->nlocs; ++k) {
      lv_obj_get_coords(c->locobj[k], &a);
      if (x >= a.x1 && x <= a.x2 && y >= a.y1 && y <= a.y2) {
        openLocMenu(c->loclat[k], c->loclon[k]);
        return true;
      }
    }
    // Tap on another's message in a channel: the gear = the sender's menu, otherwise
    // "@[name] " in the input.
    const uint32_t n = lv_obj_get_child_cnt(c->list);
    for (uint32_t k = 0; k < n; ++k) {
      lv_obj_t* ch = lv_obj_get_child(c->list, k);
      const intptr_t id = reinterpret_cast<intptr_t>(lv_obj_get_user_data(ch));
      if (id <= 0 || id > kMaxMsgs) continue;
      lv_obj_get_coords(ch, &a);
      if (y >= a.y1 && y <= a.y2) {
        lv_area_t g;
        if (c->gear[id]) lv_obj_get_coords(c->gear[id], &g);
        if (c->gear[id] && x >= g.x1 - 12) openUserMenu(c->mnames[id], true);  // fingervenlig margen
        else mentionInsert(c->mnames[id]);
        return true;
      }
    }
  }
  if (scr_ == ScrSettings && menu_) {  // the touch pages: the Save bar, then the recorded tap targets
    lv_area_t a;
    if (!lv_obj_has_flag(c->sbar, LV_OBJ_FLAG_HIDDEN)) {
      lv_obj_get_coords(c->sbar, &a);
      if (y >= a.y1) {
        for (int b = 0; b < 2; ++b) {
          if (lv_obj_has_flag(c->sbar_btn[b], LV_OBJ_FLAG_HIDDEN)) continue;
          lv_obj_get_coords(c->sbar_btn[b], &a);
          if (x >= a.x1 - 6 && x <= a.x2 + 6) menu_->tapButton(b == 0 ? 1 : 0);  // 0 = Save, 1 = Cancel
        }
        dirty_ = true;
        return true;
      }
    }
    for (int k = c->nhit - 1; k >= 0; --k) {  // controls were recorded after their row: they win
      const LvChat::Hit& h = c->hit[k];
      lv_obj_get_coords(h.o, &a);
      const int m = h.act == kHitStep || h.act == kHitSeg ? 4 : 0;  // a finger margin on small buttons
      if (x < a.x1 - m || x > a.x2 + m || y < a.y1 - m || y > a.y2 + m) continue;
      switch (h.act) {
        case kHitTile: menu_->touchTile(h.arg); break;
        case kHitItem: menu_->touchItem(h.def); break;
        case kHitStep: menu_->touchStep(h.def, h.arg); break;
        case kHitSeg: menu_->touchSeg(h.def, h.arg); break;
        case kHitPick: menu_->touchPick(h.arg); break;
        default: break;
      }
      break;
    }
    dirty_ = true;
    return true;
  }
  if (scr_ == ScrChannels && chan_) {
    lv_area_t a;
    lv_obj_get_coords(c->title, &a);
    if (y >= a.y1 && y <= a.y2) {
      chan_->tapFilter();
      dirty_ = true;
      return true;
    }
    for (int r = 0; r < kKRows; ++r) {
      if (lv_obj_has_flag(c->krow[r], LV_OBJ_FLAG_HIDDEN)) continue;
      lv_obj_get_coords(c->krow[r], &a);
      if (y >= a.y1 && y <= a.y2) {
        chan_->tapOpen(r);  // one tap opens (touch-first; the trackball still selects first)
        dirty_ = true;
        return true;
      }
    }
  }
  if (scr_ == ScrContacts && !typing_) {  // one tap opens the DM (touch-first; the trackball selects)
    for (int r = 0; r < kCRows; ++r) {
      if (lv_obj_has_flag(c->crow[r], LV_OBJ_FLAG_HIDDEN)) continue;
      lv_area_t a;
      lv_obj_get_coords(c->crow[r], &a);
      if (y >= a.y1 && y <= a.y2) {
        const int i = c->ctop + r;
        if (i < contactRows()) {
          sel_ = i;  // back from the chat: Backspace twice here still deletes this contact
          openContact(i);
        }
        dirty_ = true;
        return true;
      }
    }
  }
  if (overlayOn() && !lv_obj_has_flag(c->varbar, LV_OBJ_FLAG_HIDDEN)) {
    for (int i = 0; i < c->nvar; ++i) {
      lv_area_t a;
      lv_obj_get_coords(c->var[i], &a);
      if (x >= a.x1 - 2 && x <= a.x2 + 2 && y >= a.y1 - 8 && y <= a.y2 + 8) {
        applyVariant(i);
        ov_n_ = 0;
        dirty_ = true;
        return true;
      }
    }
  }
  return true;
}

// ------------------------------------------------------------------ main screens (12 Dec 2026)
// Home, Chats, Contacts, Map and the Settings home share a thin status bar on top and the bottom bar.
namespace {
// "14:07" today, "Mon" this week, otherwise "12 Dec".
void shortWhen(uint32_t ts, char* out, size_t n) {
  out[0] = 0;
  if (!ts || !wallclock::valid()) return;
  const uint32_t now = wallclock::now();
  if (ts + 86400u * 6 < now || ts > now + 3600) {
    static const char* const kMon[12] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                         "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    const time_t t = ts;
    struct tm tm;
    localtime_r(&t, &tm);
    snprintf(out, n, "%d %s", tm.tm_mday, kMon[tm.tm_mon]);
    return;
  }
  const time_t t = ts, tn = now;
  struct tm tm, tmn;
  localtime_r(&t, &tm);
  localtime_r(&tn, &tmn);
  if (tm.tm_yday == tmn.tm_yday && tm.tm_year == tmn.tm_year) {
    wallclock::formatHm(ts, out, n);
  } else {
    static const char* const kDay[7] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    snprintf(out, n, "%s", kDay[tm.tm_wday]);
  }
}

// The row's last message as one line: "You: ..." for our own (a channel's "name: " is dropped).
void chatPreview(const AppUi::ChatRow& r, char* out, size_t n) {
  if (!r.text[0]) {
    out[0] = 0;
    return;
  }
  const char* t = r.text;
  if (r.out) {
    const char* colon = (r.kind == 0 || r.kind == 1) ? std::strstr(t, ": ") : nullptr;
    if (colon && colon - t < 24) t = colon + 2;
    char you[16];
    snprintf(out, n, "%s: %s", i18n::tr("You", you, sizeof(you)), t);
  } else {
    snprintf(out, n, "%s", t);
  }
}
}  // namespace

void AppUi::lvBuildHome() {}  // (Home is drawn on the main screen since 12 Dec 2026)

// The status bar and the bottom bar.
void AppUi::lvDrawNav() {
  LvChat* c = lvc_;
  const bool sos = sos_active_ && sos_active_();
  // The status bar: the screen's name, or a note (yellow), or the trackball's bar layer (arrows).
  char tn[48], t[80];
  const char* name = scr_ == ScrHome       ? "DualMesh"
                     : scr_ == ScrChats    ? i18n::tr("Chats", tn, sizeof(tn))
                     : scr_ == ScrContacts ? i18n::tr("Contacts", tn, sizeof(tn))
                     : scr_ == ScrMap      ? i18n::tr("Map", tn, sizeof(tn))
                                           : i18n::tr("Settings", tn, sizeof(tn));
  if (note_[0]) {
    setText(c->st_title, note_);
    lv_obj_set_style_text_color(c->st_title, c565(color::Yellow), 0);
  } else {
    if (tab_focus_) snprintf(t, sizeof(t), LV_SYMBOL_LEFT " %s " LV_SYMBOL_RIGHT, name);
    else if (scr_ == ScrContacts && contactRows() > 0) snprintf(t, sizeof(t), "%s  %d", name, contactRows());
    else snprintf(t, sizeof(t), "%s", name);
    setRaw(c->st_title, t);
    lv_obj_set_style_text_color(c->st_title, lv_color_white(), 0);
  }
  lv_obj_set_style_bg_color(c->stat, sos ? c565(color::Red) : lv_color_hex(0x0E1116), 0);
  const bool mc_on = chan_ ? chan_->mcOn() : node_ != nullptr;
  const bool mt_on = chan_ ? chan_->mtOn() : mt_ != nullptr;
  lv_obj_set_style_text_color(c->st_mc, lv_color_hex(mc_on ? kColMc : 0x4A5160), 0);
  lv_obj_set_style_text_color(c->st_mt, lv_color_hex(mt_on ? kColMt : 0x4A5160), 0);
  bool fix = false;
  if (markers_) {
    MapMarker m[1];
    fix = markers_(m, 1) > 0 && m[0].kind == 0;
  }
  lv_obj_set_style_text_color(c->st_gps, lv_color_hex(fix ? 0x3DD68C : 0x4A5160), 0);
  const int bat = battery_fn_ ? battery_fn_() : -1;
  if (bat < 0) {
    lv_obj_add_flag(c->st_bat, LV_OBJ_FLAG_HIDDEN);
  } else {
    lv_obj_clear_flag(c->st_bat, LV_OBJ_FLAG_HIDDEN);
    const char* sym = bat > 100 ? LV_SYMBOL_USB
                      : bat >= 80 ? LV_SYMBOL_BATTERY_FULL
                      : bat >= 55 ? LV_SYMBOL_BATTERY_3
                      : bat >= 30 ? LV_SYMBOL_BATTERY_2
                      : bat >= 10 ? LV_SYMBOL_BATTERY_1
                                  : LV_SYMBOL_BATTERY_EMPTY;
    setRaw(c->st_bat, sym);
    lv_obj_set_style_text_color(c->st_bat, bat <= 15 ? c565(color::Red) : lv_color_hex(0xC7CEDA), 0);
  }
  char hm[8] = "";
  if (wallclock::valid()) wallclock::formatHm(wallclock::now(), hm, sizeof(hm));
  setRaw(c->st_time, hm);

  // The bottom bar.
  static const char* const kLab[kNavItems] = {"Chats", "Contacts", "Home", "Map", "Settings"};
  const int cur = navItem();
  const uint32_t un_all = store_ ? store_->totalUnread() : 0;
  const uint32_t un_dm = store_ ? store_->unreadPrefix("mcd_") + store_->unreadPrefix("mtd_") : 0;
  for (int i = 0; i < kNavItems; ++i) {
    const bool on = i == cur;
    lv_obj_set_style_bg_opa(c->ncell[i], on ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(c->ncell[i], on ? 2 : 0, 0);
    lv_obj_set_style_border_color(c->ncell[i], lv_color_hex(on && tab_focus_ ? 0x00FFFF : kColMc), 0);
    lv_obj_set_style_text_color(c->nicon[i], lv_color_hex(on ? kColMc : kColMuted), 0);
    lv_obj_set_style_text_color(c->nlab[i], on ? lv_color_white() : lv_color_hex(kColMuted), 0);
    setText(c->nlab[i], kLab[i]);
    const uint32_t un = i == 0 ? un_all : i == 1 ? un_dm : 0;
    if (un) {
      char b[8];
      snprintf(b, sizeof(b), "%lu", (unsigned long)(un > 99 ? 99 : un));
      setRaw(c->nbadge[i], b);
      lv_obj_clear_flag(c->nbadge[i], LV_OBJ_FLAG_HIDDEN);
    } else {
      lv_obj_add_flag(c->nbadge[i], LV_OBJ_FLAG_HIDDEN);
    }
  }
}

// Home's dashboard.
void AppUi::lvDrawHome() {
  LvChat* c = lvc_;
  const bool sos = sos_active_ && sos_active_();
  const bool mc_on = chan_ ? chan_->mcOn() : node_ != nullptr;
  const bool mt_on = chan_ ? chan_->mtOn() : mt_ != nullptr;
  char a[80], b[96], tb[48];
  uint32_t border2 = kColLine;  // the newest message's card: amber while there is unread
  // The two networks: name, ON/OFF and how many nodes are known.
  for (int i = 0; i < 2; ++i) {
    const bool on = i == 0 ? mc_on : mt_on;
    setRaw(c->hl1[i], i == 0 ? "MeshCore" : "Meshtastic");
    lv_obj_set_style_text_color(c->hl1[i], lv_color_hex(i == 0 ? kColMc : kColMt), 0);
    setText(c->hpill[i], on ? "ON" : "OFF");
    lv_obj_set_style_bg_color(c->hpill[i], lv_color_hex(on ? 0x3DD68C : 0x4A5160), 0);
    const int heard = i == 0 ? n_contacts_ : (mt_ ? mt_->count() : 0);
    snprintf(a, sizeof(a), "%s", on ? i18n::tr("%d heard", tb, sizeof(tb)) : i18n::tr("Turned off", tb, sizeof(tb)));
    snprintf(b, sizeof(b), a, heard);
    setRaw(c->hl2[i], b);
  }
  // The newest message (unread first).
  {
    const int n = chatsCollect();
    int best = -1;
    uint32_t unread = 0;
    for (int k = 0; k < n; ++k) {
      unread += chats_[k].unread;
      if (best < 0 && chats_[k].unread) best = k;
    }
    for (int k = 0; k < n && best < 0; ++k)
      if (chats_[k].ts || chats_[k].text[0]) best = k;
    if (unread) {
      snprintf(a, sizeof(a), "%s", i18n::tr("NEWEST · %lu unread", tb, sizeof(tb)));
      snprintf(b, sizeof(b), a, (unsigned long)unread);
    } else {
      snprintf(b, sizeof(b), "%s", i18n::tr("NEWEST", tb, sizeof(tb)));
    }
    setRaw(c->hl1[2], b);
    lv_obj_set_style_text_color(c->hl1[2], lv_color_hex(unread ? kColMt : kColMuted), 0);
    if (unread) border2 = 0x5A4520;
    if (best >= 0) {
      char pv[64];
      chatPreview(chats_[best], pv, sizeof(pv));
      snprintf(b, sizeof(b), "%s \xC2\xB7 %s", chats_[best].name, pv);
      setRaw(c->hl2[2], b);
      shortWhen(chats_[best].ts, a, sizeof(a));
      setRaw(c->hpill[2], a);
    } else {
      setText(c->hl2[2], "No messages yet");
      setRaw(c->hpill[2], "");
    }
    lv_obj_set_style_text_color(c->hl2[2], lv_color_hex(best >= 0 ? 0xE8ECF2 : kColMuted), 0);
  }
  // GPS.
  {
    MapMarker m[1];
    const bool fix = markers_ && markers_(m, 1) > 0 && m[0].kind == 0;
    setText(c->hl1[3], fix ? "GPS fix" : "No GPS fix");
    lv_obj_set_style_text_color(c->hl1[3], fix ? lv_color_white() : lv_color_hex(kColMuted), 0);
    if (fix) {
      snprintf(b, sizeof(b), "%.4f, %.4f", m[0].lat, m[0].lon);
      setRaw(c->hl2[3], b);
    } else {
      setText(c->hl2[3], "Tap for the map");
    }
  }
  // SOS.
  setRaw(c->hl1[4], "SOS");
  setText(c->hl2[4], sos ? "ACTIVE" : "asks first");
  lv_obj_set_style_text_color(c->hl1[4], sos ? lv_color_white() : lv_color_hex(0xFFB4B4), 0);
  lv_obj_set_style_text_color(c->hl2[4], lv_color_hex(sos ? 0xFFFFFF : 0xE59A9A), 0);
  lv_obj_set_style_bg_color(c->hcard[4], lv_color_hex(sos ? 0xB3261E : 0x2A1416), 0);
  // The trackball's frame.
  for (int i = 0; i < kHomeTiles; ++i) {
    const bool sel = tb_nav_ && !tab_focus_ && i == home_sel_;
    uint32_t border = i == 4 ? 0x7A2E34 : kColLine;
    if (i == 2) border = border2;
    if (sel) border = 0x00FFFF;
    lv_obj_set_style_border_color(c->hcard[i], lv_color_hex(border), 0);
    lv_obj_set_style_border_width(c->hcard[i], sel ? 2 : 1, 0);
  }
}

// The Chats list: 4 rows from chtop; the last row = "Manage channels".
void AppUi::lvDrawChats() {
  LvChat* c = lvc_;
  const int n = chatsCollect();
  const int rows = n + 1;  // + Manage channels
  if (tb_nav_) {  // the trackball: keep the selection visible
    if (chats_sel_ < c->chtop) c->chtop = chats_sel_;
    if (chats_sel_ >= c->chtop + LvChat::kChRows) c->chtop = chats_sel_ - LvChat::kChRows + 1;
  } else {
    c->chtop = chats_scroll_;
  }
  if (c->chtop > rows - LvChat::kChRows) c->chtop = rows > LvChat::kChRows ? rows - LvChat::kChRows : 0;
  if (c->chtop < 0) c->chtop = 0;
  chats_scroll_ = c->chtop;
  for (int r = 0; r < LvChat::kChRows; ++r) {
    const int i = c->chtop + r;
    lv_obj_t* row = c->chrow[r];
    if (i >= rows) {
      lv_obj_add_flag(row, LV_OBJ_FLAG_HIDDEN);
      continue;
    }
    lv_obj_clear_flag(row, LV_OBJ_FLAG_HIDDEN);
    const bool sel = tb_nav_ && !tab_focus_ && i == chats_sel_;
    lv_obj_set_style_bg_opa(row, sel ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    if (i == n) {  // Manage channels
      setRaw(c->chav[r], LV_SYMBOL_SETTINGS);
      lv_obj_set_style_radius(c->chav[r], 8, 0);
      lv_obj_set_style_bg_color(c->chav[r], lv_color_hex(kColTile), 0);
      lv_obj_set_style_text_color(c->chav[r], lv_color_hex(kColMuted), 0);
      setText(c->chname[r], "Manage channels");
      lv_obj_set_style_text_color(c->chname[r], lv_color_hex(kColMuted), 0);
      lv_obj_add_flag(c->chtag[r], LV_OBJ_FLAG_HIDDEN);
      setRaw(c->chtime[r], "");
      setText(c->chprev[r], "Add, join, scan, hide");
      lv_obj_set_style_text_color(c->chprev[r], lv_color_hex(kColMuted), 0);
      lv_obj_add_flag(c->chbadge[r], LV_OBJ_FLAG_HIDDEN);
      continue;
    }
    const ChatRow& cr = chats_[i];
    const bool mc = cr.net != 2;
    const bool dm = cr.kind == 2 || cr.kind == 3 || (cr.kind < 0 && cr.conv[2] == 'd');
    const uint32_t col = mc ? kColMc : kColMt, bg = mc ? 0x1B2A40 : 0x3A2A12;
    // The avatar: a DM = a circle with initials in the network's color; a channel = a square with #.
    char ini[8] = "#";
    if (dm) {
      int k = 0;
      const char* nm = cr.name;
      ini[k++] = nm[0] ? nm[0] : '?';
      const char* sp = std::strchr(nm, ' ');
      if (sp && sp[1] && uint8_t(sp[1]) < 0x80) ini[k++] = sp[1];
      ini[k] = 0;
      if (uint8_t(ini[0]) >= 0x80) snprintf(ini, sizeof(ini), "?");
    }
    setRaw(c->chav[r], ini);
    lv_obj_set_style_radius(c->chav[r], dm ? LV_RADIUS_CIRCLE : 8, 0);
    lv_obj_set_style_bg_color(c->chav[r], lv_color_hex(dm ? col : bg), 0);
    lv_obj_set_style_text_color(c->chav[r], dm ? lv_color_black() : lv_color_hex(col), 0);
    setRaw(c->chname[r], cr.name);
    lv_obj_set_style_text_color(c->chname[r], cr.kind < 0 ? lv_color_hex(kColMuted) : lv_color_white(), 0);
    lv_obj_clear_flag(c->chtag[r], LV_OBJ_FLAG_HIDDEN);
    pillStyle(c->chtag[r], col, bg);
    lv_obj_set_style_text_font(c->chtag[r], &dm_font_12, 0);
    setRaw(c->chtag[r], mc ? "MC" : "MT");
    char w[16];
    shortWhen(cr.ts, w, sizeof(w));
    setRaw(c->chtime[r], w);
    char pv[64];
    chatPreview(cr, pv, sizeof(pv));
    if (pv[0]) setRaw(c->chprev[r], pv);
    else setText(c->chprev[r], "No messages yet");
    lv_obj_set_style_text_color(c->chprev[r], cr.unread ? lv_color_hex(0xE8ECF2) : lv_color_hex(kColMuted), 0);
    if (cr.unread) {
      char b[8];
      snprintf(b, sizeof(b), "%lu", (unsigned long)(cr.unread > 99 ? 99 : cr.unread));
      setRaw(c->chbadge[r], b);
      lv_obj_clear_flag(c->chbadge[r], LV_OBJ_FLAG_HIDDEN);
    } else {
      lv_obj_add_flag(c->chbadge[r], LV_OBJ_FLAG_HIDDEN);
    }
  }
}

// Taps on a main screen's content (Home's cards, the Chats rows). y is the screen's y.
bool AppUi::lvHomeTap(int x, int y) {
  LvChat* c = lvc_;
  if (!c) return true;
  if (scr_ == ScrHome) {
    for (int i = 0; i < kHomeTiles; ++i) {
      lv_area_t a;
      lv_obj_get_coords(c->hcard[i], &a);
      if (x >= a.x1 - 3 && x <= a.x2 + 3 && y >= a.y1 - 3 && y <= a.y2 + 3) {
        home_sel_ = i;
        openHomeTile(i);
        return true;
      }
    }
    return true;
  }
  if (scr_ == ScrChats) {
    for (int r = 0; r < LvChat::kChRows; ++r) {
      if (lv_obj_has_flag(c->chrow[r], LV_OBJ_FLAG_HIDDEN)) continue;
      lv_area_t a;
      lv_obj_get_coords(c->chrow[r], &a);
      if (y < a.y1 || y > a.y2) continue;
      const int i = c->chtop + r;
      if (i == n_chats_) switchTo(ScrChannels);  // Manage channels
      else chatsOpen(i);
      return true;
    }
  }
  return true;
}

// Is y on the chat's quick-reply row (a sideways drag there scrolls the row)?
bool AppUi::lvQuickRowAt(int y) const {
  const LvChat* c = lvc_;
  if (!c || lv_obj_has_flag(c->qrow, LV_OBJ_FLAG_HIDDEN)) return false;
  lv_area_t a;
  lv_obj_get_coords(c->qrow, &a);
  return y >= a.y1 && y <= a.y2;
}

}  // namespace dm
