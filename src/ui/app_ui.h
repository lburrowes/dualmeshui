// SPDX-License-Identifier: MIT
// DualMesh – the UI logic (input, tabs, typing, screen off, SOS); drawn with LVGL in app_ui_lv.cpp.
//
// Tabs: Channel | Contact | Map | Settings. Status is at the top of Settings and opens as a subscreen.
// Navigation in three layers (22 Nov 2026): the tab bar -> the list -> the chat.
//   The tab bar (cursor on the tab): left/right selects a tab, down/click/Enter goes into the list.
//   The list: up/down selects; up above the top row = the tab bar (left does not jump there;
//   in Settings left folds the open group); right/click/Enter = in (Contact/Channel:
//   open the chat; Settings: as a click).
//   The chat (one channel or DM, opened from Contact or Channel): left or Backspace in an
//   empty field = back to the list; typed, unsent text is kept as a draft per conversation.
//   Click in the chat: jump to the newest (if you are there: the gear menu).
//   Unread: [n] in front of contacts/channels, '*' after the tab name.
//   Keyboard: start typing. Enter sends, Backspace deletes, empty Enter cancels.
//   Special characters: after a key with variants (e.g. a -> å æ á ...) they are shown above
//   the input; trackball left/right browses (the character changes at once),
//   tapping a character selects it, the next key/click confirms.
//   Touch: tapping the tabs at the top changes the screen.
// Touch-first layout (11 Dec 2026): the start screen is Home, six large tiles (Channels, Contacts, Map,
// Radio = Status, SOS, Settings; keys C N M R S, trackball + click). The tab bar is replaced by a 36 px
// header with a back button (list -> Home, chat -> list, subscreen -> where it was opened from) and
// the screen's title; Alt+H goes Home from anywhere. Lists have tall rows (one tap opens), the chat has
// quick replies and a Send button, and the map's buttons are larger. The trackball still works as before
// (left from the first tab = Home).
// Runs in the loop() task.
#pragma once
#include <cstdint>

#include "net/meshcore_node.h"
#include "net/meshcore_radio.h"
#include "net/msg_store.h"
#include "net/mt_node.h"
#include "ui/channels_ui.h"
#include "ui/input.h"
#include "ui/keymap.h"
#include "map/caches.h"
#include "map/map_points.h"
#include "map/track.h"
#include "map/map_view.h"
#include "ui/panel.h"
#include "ui/settings_ui.h"
#include "ui/status_display.h"

namespace dm {

class AppUi {
 public:
  static constexpr int kHeaderH = 36;  // the header (back button + title), replaces the 22 px tab bar
  // The main screens (Home, Chats, Contacts, Map, the Settings home) have a thin status bar on top and
  // the bottom bar (12 Dec 2026); a conversation, a settings page or a subscreen has the header instead.
  static constexpr int kStatH = 22, kNavH = 40, kNavItems = 5, kChatsRowPx = 44;
  static constexpr int kHomeTiles = 5;  // Home's dashboard: MeshCore, Meshtastic, newest message, GPS, SOS
  static constexpr int kQuick = 6;      // quick replies: quick_1..quick_5 (Settings) + the own position
  using StatusViewFn = void (*)(PanelView& v);  // Status as LVGL rows (all; the panel scrolls)
  struct Settings {
    uint8_t sensitivity = 5;  // 1..10 (spec: standard 5)
    bool invert_x = false, invert_y = false;
    uint16_t click_delay_ms = 150;
    uint8_t deadzone = 3;  // a tab change requires this many steps sideways (1..10)
    uint8_t map_sensitivity = 5;  // the map: pixels per trackball step = 4 x sensitivity + 4 (1..10)
    uint8_t kb_backlight = 127;           // keyboard backlight on activity (0 = never)
    uint16_t kb_backlight_timeout_s = 10; // turns off after this long without activity
    uint16_t screen_timeout_s = 20;       // the screen turns off after this long without activity (0 = never)
    uint8_t screen_brightness = 16;       // 1..16
    bool screen_timeout_on_usb = false;   // also when USB is connected to a PC
    bool (*usb_connected)() = nullptr;    // nullptr = counts as battery
  };

  void begin(StatusDisplay* d, McNode* node, McRadio* radio, MsgStore* store, Keyboard* kb,
             Trackball* tb, StatusViewFn status_view, const Settings& s, KeyMap* km = nullptr,
             Touch* touch = nullptr);
  void tick();  // call often from loop()
  // New values from the settings menu (take effect at once).
  void applySettings(const Settings& s);
  const Settings& settings() const { return set_; }
  void setSettingsUi(SettingsUi* s) { menu_ = s; }
  void setChannelsUi(ChannelsUi* c) { chan_ = c; }
  void setChannelScan(ChannelScan* s) { scan_ = s; }
  void setMtNode(MtNode* m) { mt_ = m; }
  // The map: the tiles and the markers (own position first, then nodes with a position).
  // points = saved points (shared locations), which markers also shows.
  void setMap(MapView* m, MapMarkersFn markers, MapPoints* points = nullptr, TrackLog* track = nullptr) {
    map_ = m;
    markers_ = markers;
    points_ = points;
    track_ = track;
  }
  void setTracksPanel(Panel* p) { tracks_panel_ = p; }
  // Called when the screen turns on (true) or off (false); main.cpp changes the CPU speed.
  void setPowerFn(void (*f)(bool screen_on)) { power_fn_ = f; }
  // Battery level for the Home screen's status line: 0..100 %, or -1 = unknown (nullptr = not shown).
  void setBatteryFn(int (*f)()) { battery_fn_ = f; }
  bool screenIsOff() const { return screen_off_; }
  // Short message (as after sending), e.g. when a background download is done.
  void notify(const char* msg);
  void setMapsPanel(Panel* p) { maps_panel_ = p; }
  void setCaches(Caches* c, Panel* list) {
    caches_ = c;
    caches_panel_ = list;
  }
  // Close any subscreen and show the map centered here (the map does not follow the GPS afterwards).
  void showOnMap(double lat, double lon);
  void openMtDm(uint32_t num, bool show = true);
  // Open a conversation in Chat. net 0 = MeshCore channel idx, 1 = Meshtastic channel idx.
  void openChannel(int net, int idx, bool show = true);
  void openDm(const ContactInfo& c, bool show = true);
  static void openChannelCb(void* ctx, int net, int idx) {
    static_cast<AppUi*>(ctx)->openChannel(net, idx);
  }
  // A channel was deleted: if Chat is on it, switch to Public/primary; otherwise the index is fixed,
  // so messages are not sent to another channel when the list moves up.
  static void channelRemovedCb(void* ctx, int net, int idx) { static_cast<AppUi*>(ctx)->channelRemoved(net, idx); }
  void channelRemoved(int net, int idx);
  // A contact was deleted: if Chat is on the DM with it, switch to Public/primary.
  void contactRemoved();
  void deleteContact(int i);
  int del_sel_ = -1;       // contact waiting for confirmation (second Backspace)
  uint32_t del_ms_ = 0;
  bool typing() const { return in_len_ > 0 || typing_; }
  // Open a subscreen (from Settings); nullptr closes it.
  void openPanel(Panel* p);
  void openStatus() { openPanel(&status_panel_); }
  // New firmware found (checked on WiFi connect): popup over everything with "Update now" (calls
  // open, e.g. open Update firmware) and "Later". Shown once per version per boot.
  using UpdateOpenFn = void (*)();
  void showUpdateNotice(const char* ver, UpdateOpenFn open);
  // SOS: called with the trackball click's raw state (held down); see sos_*.
  using SosFn = bool (*)();          // is SOS active?
  using SosSetFn = void (*)(bool on);
  void setSos(SosFn active, SosSetFn set) {
    sos_active_ = active;
    sos_set_ = set;
  }
  bool screenOn() const { return !screen_off_; }
  // The boot logo stays on the screen until this time (millis) is reached; the UI draws only after that.
  void holdSplashUntil(uint32_t ms) { splash_until_ = ms ? ms : 1; }
  // The test message (main.cpp): only in a DM or private channel, turned on from the gear menu.
  struct TestFns {
    bool (*on)(const char* conv) = nullptr;      // is it running in this conversation?
    int (*toggle)(const char* conv) = nullptr;   // 1 on, 0 off, -1 not allowed
    bool (*priv)(const char* conv) = nullptr;    // DM or private channel?
  };
  void setTestFns(const TestFns& f) { test_ = f; }
  // For the field log: longest draw (AppUi::draw) and LVGL update (lv_timer_handler)
  // since last time, in µs; reset. screen = active tab/subscreen.
  void takeUiStats(uint32_t& draw_us, uint32_t& lv_us, const char*& screen);

 private:
  // The tabs are ScrChannels..ScrSettings in that order (Channel | Contact | Map | Settings).
  // ScrHome (the start screen) is after the tabs, so kFirstTab..ScrSettings stay the four tabs.
  // ScrChats (12 Dec 2026): channels and DMs in one list with the last message (the bottom bar's Chats).
  enum Screen : uint8_t { ScrStatus, ScrChat, ScrChannels, ScrContacts, ScrMap, ScrSettings, ScrHome, ScrChats, ScrCount };
  // Kortet (fase 7).
  MapView* map_ = nullptr;
  MapMarkersFn markers_ = nullptr;
  bool map_follow_ = false;  // center on own position when it moves
  // Shared locations (wish 22 Nov 2026): the map's menu shares the crosshair's point in a conversation
  // (text "📍 latitude, longitude" in the input), optionally also as a point; received ones are saved only when
  // you choose so (tap on the bubble).
  MapPoints* points_ = nullptr;
  TrackLog* track_ = nullptr;  // tracks: recording and a shown, saved track
  uint32_t track_seen_ = 0;
  bool share_pending_ = false;  // choose conversation: the text is put in the input when Chat opens
  bool share_save_ = false;     // save the point when the message is sent
  double share_lat_ = 0, share_lon_ = 0;
  double loc_lat_ = 0, loc_lon_ = 0;  // the location in the bubble that was tapped
  void openMapMenu();
  // A panel is open on the current tab (Settings or Map).
  bool panelOn() const { return panel_ && (scr_ == ScrSettings || scr_ == ScrMap); }
  Panel* tracks_panel_ = nullptr;  // "Saved tracks" (opened from the map's menu)
  Caches* caches_ = nullptr;       // geocaches (points and navigation on the map)
  Panel* caches_panel_ = nullptr;  // "Geocaches" (kortets menu)
  Panel* maps_panel_ = nullptr;    // "Kortpakker" (kortets menu)
  void (*power_fn_)(bool screen_on) = nullptr;
  uint32_t caches_seen_ = 0;
  bool mapTarget(double& lat, double& lon);  // the crosshair (or GPS when the map follows)
  int pointNearCenter();                      // saved point under the crosshair (-1 = none)
  void openLocMenu(double lat, double lon);   // tap on a bubble with a location
  void handleMapKey(char c);
  void mapCenterSelf();
  void lvDrawMap();
  static constexpr Screen kFirstTab = ScrChannels;
  void switchTo(Screen s);

  void handleKey(char c);
  void handleTrackball(const TrackballEvent& e);
  void startTyping(bool dm);
  void send();
  void draw(bool force);
  void refreshContacts();
  void handleTap(int x, int y);
  void showVariants(char key, bool ext = false);
  void handleAlt(char letter);  // Alt + letter: a symbol (keyboards/symbols.kbd), the rest in the bar
  bool extField(char*& buf, size_t& cap);  // text field in Settings/Channel with special characters
  void applyVariant(int idx);  // -1 = grundtegnet
  void activity();  // key/trackball/touch: turn on the keyboard backlight
  void screenWake(const char* why);
  void screenSleep();
  bool overlayOn();
  // LVGL drawing (app_ui_lv.cpp). lv_owner_ = LVGL owns the screen right now.
  struct LvChat;
  LvChat* lvc_ = nullptr;
  uint32_t splash_until_ = 0;  // 0 = no logo to wait for
  uint32_t max_draw_us_ = 0, max_lv_us_ = 0;  // feltloggen (takeUiStats)
  static constexpr int kPanelRows = 7;  // list rows in a subscreen with a data model
  bool lv_panel_ = false;  // LVGL shows the panel's data model (pview_)
  PanelView pview_;
  // Emoji picker (the user's wish 16 Nov 2026): the Mic key or the icon in front of
  // the input; the trackball selects, a click inserts (the picker stays open).
  static constexpr char kKeyEmoji = 0x1E;
  static constexpr int kEmoCols = 10, kEmoRows = 4;
  bool emo_open_ = false;
  int emo_sel_ = 0;
  void emojiToggle();
  void emojiInsert(int i);   // i = position in the picker's order
  int emojiCount() const;
  void mentionInsert(const char* name);  // "@[name] " in the input (MeshCore mention)
  // Gear menus (17 Nov 2026): the sender's functions (gear in another's bubble, or
  // in front of the name in a DM) and the channel's functions (gear in front of the channel name). Only the items
  // that can be used for that exact sender/channel are shown.
  enum MenuAct : uint8_t {
    MaDm, MaMention, MaTrace, MaReqPos, MaReqTelem, MaReqNode, MaTest, MaKey, MaClear, MaClearYes,
    MaLocShare, MaLocShareSave, MaLocSave, MaLocRemove, MaLocView, MaLocKeep, MaLocMyPos,
    MaLocClearAll, MaLocClearAllYes, MaTrackStart, MaTrackStop, MaTrackHide, MaTrackList, MaCaches, MaMaps, MaWaypoint
  };
  struct MenuItem {
    char label[40];
    MenuAct act;
  };
  static constexpr int kMenuMax = 12;
  bool menu_open_ = false;
  char menu_title_[44] = "";
  char menu_info_[120] = "";   // e.g. the channel's key (shown below the title)
  MenuItem menu_items_[kMenuMax] = {};
  int menu_n_ = 0, menu_sel_ = 0;
  char menu_name_[33] = "";    // the sender's name (for an @ mention)
  int menu_net_ = 0;           // 1 = MeshCore, 2 = Meshtastic
  uint32_t menu_mt_ = 0;       // Meshtastic node (0 = unknown)
  bool menu_mc_ok_ = false;    // MeshCore contact found
  uint8_t menu_mc_pub_[PUB_KEY_SIZE] = {};
  bool menu_in_dm_ = false;
  TestFns test_{};
  void openUserMenu(const char* name, bool in_channel);
  void openChanMenu();
  void openTitleMenu();  // the gear in the title: the channel's menu or the DM partner's
  void menuAdd(const char* label, MenuAct a);
  void menuRun();
  void menuClose() {
    menu_open_ = false;
    dirty_ = true;
  }
  void lvDrawMenu();
  bool lvMenuTap(int x, int y);
  bool gearAllowed() const;  // gear in front of the title (a conversation is open in Chat)
  int lvPanelTop() const;  // y where the subscreen's content starts (below the tab bar)
  void lvDrawPanel();
  int lvPanelRowAt(int y) const;  // list row under y (-1 = none)
  void lvBuildChat();
  void lvRebuildMsgs();
  void lvDrawChat(bool force);  // Chat and Contact (same frame)
  void lvDrawMsgs(bool force);
  void lvDrawContacts();
  void lvDrawBottom();
  void lvDrawChannels(const ChannelsUi::View& v);
  void lvDrawSettings(const SettingsUi::TView& v);
  bool lvTap(int x, int y);
  // Home (the start screen) and the header's back button.
  int home_sel_ = 0;                    // the trackball's tile on Home
  bool tb_nav_ = false;                 // the trackball was used last (lists show the selection bar)
  int set_scroll_ = 0;                  // Settings: the page's scroll position in px (touch drag)
  bool panel_from_home_ = false;        // the open subscreen was opened from Home (back = Home)
  int (*battery_fn_)() = nullptr;
  void goHome();
  void headerBack();
  void navGo(int item);                 // the bottom bar: 0 Chats, 1 Contacts, 2 Home, 3 Map, 4 Settings
  int navItem() const;                  // the bar's item for the current screen (-1 = none)
  bool topLevel() const;                // a main screen: status bar + bottom bar
  // The Chats list: built from MsgStore::recent() + every channel; rows resolve to a target.
 public:
  struct ChatRow {
    char conv[20];
    char name[32];
    char who[24];
    char text[48];
    uint32_t ts, unread;
    uint8_t net;   // 1 MeshCore, 2 Meshtastic
    int8_t kind;   // 0 MC channel, 1 MT channel, 2 MC DM, 3 MT DM, -1 unknown (cannot open)
    bool out;
    int idx;       // channel / contact index
    uint32_t num;  // Meshtastic node
  };

 private:
  static constexpr int kChatRows = 80;
  ChatRow* chats_ = nullptr;            // PSRAM
  int n_chats_ = 0, chats_sel_ = 0, chats_scroll_ = 0, quick_scroll_ = 0;
  int chatsCollect();
  void chatsOpen(int i);
  void lvDrawChats();
  void lvDrawNav();
  bool lvQuickRowAt(int y) const;
  void openHomeTile(int i);
  void sosAsk();                        // SOS tile: the same confirmation as holding the trackball
  bool quickText(int i, char* out, size_t n);  // false = not available (no GPS for the location)
  void sendQuick(int i);
  void lvBuildHome();
  void lvDrawHome();
  bool lvHomeTap(int x, int y);

  StatusDisplay* d_ = nullptr;
  McNode* node_ = nullptr;
  McRadio* radio_ = nullptr;
  MsgStore* store_ = nullptr;
  Keyboard* kb_ = nullptr;
  Trackball* tb_ = nullptr;
  Settings set_{};
  SettingsUi* menu_ = nullptr;  // fanen "Indst."
  ChannelsUi* chan_ = nullptr;  // fanen "Kanal"
  ChannelScan* scan_ = nullptr;
  MtNode* mt_ = nullptr;  // Meshtastic nodes (shown in Contact after MeshCore)
  uint32_t tgt_mt_ = 0;   // Meshtastic-DM: nodenummer
  uint32_t seen_mt_version_ = 0;
  // The Contact tab: MeshCore contacts first, then Meshtastic nodes.
  int contactRows() const { return n_contacts_ + (mt_ ? mt_->count() : 0); }
  void openContact(int i);
  Panel* panel_ = nullptr;  // open subscreen (shown under the Settings tab)
  // The status screen as a subscreen in Settings (the rows come from main.cpp's statusView).
  class StatusPanel : public Panel {
   public:
    StatusViewFn vfn = nullptr;
    const char* title() const override { return "Status"; }
    void onOpen() override { top_ = 0; }
    // main.cpp fills all rows; here `rows` are shown from top_ (up/down scrolls).
    void view(PanelView& v, int rows) override {
      last_ = millis();
      v.clear();
      if (vfn) vfn(v);
      const int n = v.nrows;
      if (top_ > n - rows) top_ = n > rows ? n - rows : 0;
      if (top_ < 0) top_ = 0;
      for (int i = 0; i < rows && top_ + i < n; ++i) v.rows[i] = v.rows[top_ + i];
      v.nrows = n - top_ < rows ? n - top_ : rows;
      v.scroll_up = top_ > 0;
      v.scroll_down = top_ + rows < n;
    }
    void key(char c) override {
      if (c == 0x08 || c == 0x7F || c == '\r' || c == '\n') requestClose();
    }
    void stepY(int dir) override { top_ += dir; }  // the limits are checked in view()
    void click() override { requestClose(); }
    bool needsRedraw() const override { return millis() - last_ >= 1000; }

   private:
    uint32_t last_ = 0;
    int top_ = 0;
  };
  StatusPanel status_panel_;
  // SOS: hold the trackball click for 5 s -> confirm with Enter (any other key undoes).
  SosFn sos_active_ = nullptr;
  SosSetFn sos_set_ = nullptr;
  uint32_t hold_ms_ = 0;    // the click held down since (0 = not down)
  bool hold_fired_ = false;
  bool sos_confirm_ = false;
  uint32_t sos_confirm_ms_ = 0;
  bool upd_notice_ = false;      // popup: new firmware
  int upd_sel_ = 0;              // 0 = Update now, 1 = Later
  char upd_ver_[24] = "";
  UpdateOpenFn upd_open_ = nullptr;
  void updNoticeView(PanelView& v);
  void updNoticeChoose(int sel);
  void sosHold(bool down);
  void sosConfirmView(PanelView& v);
  // The open conversation (where typed text is sent).
  enum TargetKind : uint8_t { TgtNone, TgtMcChannel, TgtMcDm, TgtMtChannel, TgtMtDm };
  TargetKind tgt_ = TgtNone;
  int tgt_idx_ = 0;
  uint8_t tgt_pub_[PUB_KEY_SIZE] = {};
  char tgt_name_[32] = "";
  uint32_t last_unread_ = 0;  // total number of unread (wakes the screen when it increases)

  Screen scr_ = ScrHome;  // start on Home (11 Dec 2026; before: the Channel list); ScrChat is a subpage
  // Navigation (22. nov 2026): fanelinjen -> liste -> chat.
  static constexpr int kTabs = 4;      // Kanal | Kontakt | Kort | Indst. (kFirstTab..ScrSettings)
  bool tab_focus_ = false;             // the cursor is in the tab bar
  Screen chat_parent_ = ScrChannels;   // the list the chat was opened from (back goes there)
  void goBack();                       // chat -> listen
  // Drafts per conversation: text that is not sent when you leave the chat.
  struct Draft {
    char conv[20];
    char text[168];
  };
  static constexpr int kDrafts = 6;
  Draft drafts_[kDrafts] = {};
  int draft_next_ = 0;
  void draftSave();  // save the field for the open conversation (an empty field deletes the draft) and empty it
  void draftLoad();  // load the open conversation's draft (only if the field is empty)
  int acc_x_ = 0, acc_y_ = 0;  // trackball pulses toward the next step
  uint8_t lock_axis_ = 0;      // 0 = none, 1 = horizontal, 2 = vertical
  uint32_t lock_ms_ = 0, last_x_ms_ = 0;
  void lockAxis(uint8_t axis);
  int chat_scroll_ = 0;        // lines up from the bottom
  // Touch: start, last point, whether it is a drag, collected pixels and whether the touch woke
  // the screen. A "step" in the chat is 20 px (same as the trackball, kScrollStepPx in app_ui_lv).
  static constexpr int kDragStartPx = 10, kChatStepPx = 20;
  int td_x_ = 0, td_y_ = 0, td_last_y_ = 0, td_last_x_ = 0, td_acc_ = 0;
  bool td_drag_ = false, td_wake_ = false;
  int sel_ = 0;                // valgt kontakt
  uint32_t seen_version_ = 0, drawn_version_ = 0, unread_ = 0;
  uint32_t last_draw_ms_ = 0, last_kb_ms_ = 0, last_contacts_ms_ = 0;
  bool dirty_ = true;

  // Indtastning
  bool typing_ = false, dm_ = false;
  char in_[168] = "";
  uint16_t in_len_ = 0;
  char dm_name_[32] = "";
  uint8_t dm_pub_[PUB_KEY_SIZE] = {};
  char note_[48] = "";  // short message at the bottom (e.g. "sent")
  uint32_t note_ms_ = 0;

  KeyMap* km_ = nullptr;
  Touch* touch_ = nullptr;
  uint32_t last_touch_ms_ = 0;
  uint32_t last_activity_ms_ = 0;
  bool kb_lit_ = false;
  bool screen_off_ = false, dimmed_ = false;
  uint32_t last_wake_ms_ = 0;  // latest input or received message
  bool may_sleep_ = false;     // previous tick: was the screen allowed to turn off?
  uint32_t heard_ = 0;         // received channel messages + DMs
  char ov_key_ = 0;                          // the physical key the variants belong to
  const char* ov_vars_[KeyMap::kMaxVariants] = {};
  bool ov_ext_ = false;                     // the overlay belongs to a field in Settings/Channel
  int ov_n_ = 0, ov_sel_ = -1;               // -1 = the base key
  bool ov_alt_ = false;                      // the bar holds Alt symbols (no base key to go back to)

  static constexpr int kMaxContacts = 64;  // shown in the UI (newest first)
  ContactInfo* contacts_ = nullptr;        // PSRAM
  int n_contacts_ = 0;
};

}  // namespace dm
