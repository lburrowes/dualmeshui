// SPDX-License-Identifier: MIT
// DualMesh – the settings menu (the "Settings" tab).
//
// Shows all user settings from settings.ini as a list,
// an explanation, a help line and the buttons Save / Cancel.
// The settings are grouped (Status, WiFi, Bluetooth, GPS, Profile, Messages, MeshCore, Meshtastic,
// MQTT, Map, Screen, Keyboard and trackball, System – the user's order); each group has its color and an
// empty line in between. PRINCIPLE (the user's requirement): a new setting goes in the group
// for the thing it belongs to – also power management that only applies to one thing (e.g.
// the screen's off time is under Screen). The group "Power management" was removed (the user's
// wish 15 Nov 2026); if general power settings come along, the group is agreed again.
// PRINCIPLE: MeshCore always comes before Meshtastic in menus and lists.
//   Trackball up/down: select.  Click: on/off (yes/no) or start changing.
//   While changing: trackball left/right (or up/down) changes the value,
//   text is typed on the keyboard; click or Enter = done.
//   Save writes the changed values to SD and applies them (radio settings
//   require a restart, which main.cpp then does). Cancel undoes all changes.
// Changes apply only after Save.
//
// Touch-first pages (11 Dec 2026): Settings opens on a category home (MeshCore and Meshtastic as two
// cards, the other groups as tiles); a tile opens the group's page, where each setting has a real
// control: switch (on/off), - / + stepper (numbers), segmented buttons (2-3 choices), a picker page
// (long lists: presets, regions, languages), a text field or an action. tview() describes it;
// AppUi draws it. The trackball and keyboard move through the same pages (left/Backspace = back).
#pragma once
#include <cstddef>
#include <cstdint>

namespace dm {

class SdStore;
class StatusDisplay;

class SettingsUi {
 public:
  // Called after Save. restart = a radio setting has changed.
  using SavedFn = void (*)(bool restart);
  // Action (e.g. "Clear log"): run right after two clicks; returns a short note.
  // Keys starting with '>' open a subscreen and run after one click.
  using ActionFn = const char* (*)(const char* key);
  // Extra check before Save (e.g. airtime); returns an error note or nullptr.
  using CheckFn = const char* (*)(const SettingsUi& ui);
  // Secret values (mqtt_pass) are not saved in settings.ini but given to this one
  // (encrypted file); the field is empty afterwards. Set after begin().
  using SecretFn = void (*)(const char* key, const char* value);
  void setSecretFn(SecretFn f) { on_secret_ = f; }

  void begin(SdStore* store, SavedFn on_saved, ActionFn on_action = nullptr,
             CheckFn on_check = nullptr);
  // The edited (not yet saved) value; "" if the key does not exist.
  const char* edited(const char* key) const;
  void load();  // loads the values from SdStore (undoes changes)

  // What to show (for LVGL). rows = visible rows.
  static constexpr int kViewRows = 10;
  struct ViewRow {
    enum Kind : uint8_t { Header, Item, Empty, Blank } kind;
    char label[48];
    char value[96];
    uint16_t color;     // gruppens farve
    bool changed, locked, sel;
    bool raw;           // the value is the user's own text: shown untranslated
  };
  struct View {
    int nrows;
    ViewRow rows[kViewRows];
    char help[200];
    bool help_dim;
    char hint[64];
    uint16_t hint_fg;
    bool save_sel, cancel_sel, changed, editing;
  };
  void view(View& v, int rows);
  // Tap from LVGL: row no. r of the visible ones, or button 0 = Save, 1 = Cancel.
  void tapRow(int r);
  void tapButton(int b);

  void key(char c);       // tastatur
  // The text field being edited now, if it may have special characters (æøå ...); otherwise false.
  bool textField(char*& buf, size_t& cap);
  void stepY(int dir);    // trackball up/down
  bool atTop() const;     // top row and nothing being edited: up goes to the tab bar
  void collapse();        // trackball left: fold the open group (the cursor on the header)
  size_t textLen() const; // the length of the text field being edited (0 = none)
  bool wantsX() const;    // true: left/right is used here (otherwise the tab changes)
  void stepX(int dir);    // trackball left/right
  void click();
  bool changed() const;   // changes that are not saved

  // ---- touch-first pages
  enum class TMode : uint8_t { Home, Group, Picker };
  enum class TKind : uint8_t { Bool, Int, Seg, Pick, Text, Action };
  static constexpr int kTMaxItems = 20, kTMaxTiles = 13, kTMaxSegs = 3;
  struct TItem {
    int16_t def;
    TKind kind;
    char label[40];
    char value[64];       // shown value (Int/Pick/Text/Action hint); raw = the user's own text
    bool on, locked, restart, changed, sel, editing, armed, raw;
    uint8_t nseg;         // Seg: the choices
    const char* seg[kTMaxSegs];
    int8_t cur;           // Seg: the chosen one (-1 = none)
  };
  struct TTile {
    uint8_t group;
    const char* name;     // English (the drawing translates)
    char sub[48];         // one-line summary
    char sub2[48];        // network cards: a second line
    uint16_t color;
    int8_t on;            // network cards: 1 on, 0 off; -1 = no pill
    bool changed, sel, card;
  };
  struct TView {
    TMode mode;
    char title[48];       // translated by the drawing
    uint16_t color;
    int ntiles;
    TTile tiles[kTMaxTiles];
    int nitems;
    TItem items[kTMaxItems];
    int npick, pick_cur, pick_sel;  // Picker: filtered count, the current value, the cursor
    char filter[24];
    bool changed, save_sel, cancel_sel;
    char note[48];
    uint16_t note_fg;
  };
  void tview(TView& v);
  const char* pickOpt(int k) const;  // Picker: option no. k of the filtered list
  bool atHome() const { return page_ < 0 && pick_ < 0; }
  void showHome();             // the category home (when Settings is opened from Home)
  bool touchBack();            // one level back (text edit, picker, page); false = already home
  void touchTile(int t);       // tap on tile no. t (view order)
  void touchItem(int def);     // tap on a setting's row
  void touchStep(int def, int dir);
  void touchSeg(int def, int k);
  void touchPick(int k);

 private:
  enum class Type : uint8_t { Bool, Int, Enum, Text, Action };
  enum Group : uint8_t {
    GStatus, GWifi, GBluetooth, GGps, GMap, GProfile, GMessages, GMeshCore, GMeshtastic, GMqtt, GScreen, GInput,
    GSystem,
    GCount
  };
  struct Def {
    const char* key;
    const char* label;
    Type type;
    int min, max, step;   // Int; Text: max = length
    uint8_t opts;         // Enum: which list
    bool restart;         // requires a restart (radio)
    const char* zero;     // Int: text for 0 / Text: text for an empty value
    Group group;
  };
  // View rows: group header, setting, "none yet" or empty line.
  struct Row {
    enum Kind : uint8_t { Header, Item, Empty, Blank } kind;
    uint8_t group;
    int16_t def;  // Item: indeks i kDefs
  };
  static constexpr int kMaxRows = 160;  // settings + 2 per group (header, empty line); see static_assert in .cpp
  void buildRows();
  int rowOf(int def) const;
  void scrollTo(int def);
  static const Def kDefs[];
  static const int kCount;
  // List in rows 1-8, explanation in 9-12, help in 13, Save/Cancel in 14.
  static constexpr int kVal = 128, kListRows = 8, kFirstRow = 1, kHelpRows = 4;

  int optCount(uint8_t list) const;
  const char* opt(uint8_t list, int i) const;
  void change(int i, int dir);
  void save();
  void cancel();
  void note(const char* text);
  bool isChanged(int i) const;
  // The network is turned off (MeshCore/Meshtastic): the setting is dimmed and locked.
  // Returns an explanation or nullptr.
  const char* lockedBy(int i) const;

  SdStore* store_ = nullptr;
  SavedFn on_saved_ = nullptr;
  ActionFn on_action_ = nullptr;

 public:
  // Run a menu action from elsewhere in the UI (e.g. the chat's "Send advert"); nullptr = none set.
  const char* runAction(const char* key) { return on_action_ ? on_action_(key) : nullptr; }

 private:
  CheckFn on_check_ = nullptr;
  SecretFn on_secret_ = nullptr;
  int armed_ = -1;          // action waiting for a second click
  uint32_t armed_ms_ = 0;
  char (*val_)[kVal] = nullptr;   // PSRAM: edited values
  char (*orig_)[kVal] = nullptr;  // the values in settings.ini
  // sel_: setting no.; kCount = Save, kCount + 1 = Cancel; negative = group header
  // (-1 - group). top_ = top shown row.
  int sel_ = -1, top_ = 0;
  // Touch pages: page_ = the open group (-1 = home), pick_ = the setting whose picker is open (-1 = none).
  int page_ = -1, pick_ = -1, pick_sel_ = 0, home_sel_ = 0;
  char filter_[24] = "";
  int tileGroup(int t) const;          // view order -> group
  bool pickMatch(const char* o) const;
  int pickCount() const;
  void valueText(int i, char* out, size_t n) const;
  void groupSummary(int g, char* sub, size_t n, char* sub2, size_t n2, int8_t& on) const;
  // The groups are folded from boot (the user's wish 17 Nov 2026); a click opens/closes.
  bool open_[GCount] = {};
  bool onHeader() const { return sel_ < 0; }
  int headerGroup() const { return -1 - sel_; }
  bool onItem() const { return sel_ >= 0 && sel_ < kCount; }
  int selRow() const;  // the row for sel_ (header or setting)
  int view_rows_ = kListRows;     // visible rows in the current view
  Row rows_[kMaxRows] = {};
  int n_rows_ = 0;
  bool editing_ = false;
  char note_[48] = "";
  uint32_t note_ms_ = 0;
};

}  // namespace dm
