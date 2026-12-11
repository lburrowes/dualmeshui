// SPDX-License-Identifier: MIT
// DualMesh – the "Channel" tab: our channels (MeshCore and Meshtastic) with unread
// messages, adding and deleting. (Heard channels/scanning removed 17 Nov 2026.)
//
//   Row 1: filter. If it says "(Enter for filter)", it is selected with click/Enter;
//            then left/right switches between < All > / < MeshCore > /
//            < Meshtastic >, and click/Enter finishes. Otherwise left/right switches
//            tab as everywhere.
//   Rows 2-12: our channels (green, yellow with unread [n]) and
//            "+ Add MeshCore/Meshtastic channel".
//   Row 13: details / question.  Row 14: help or input.
//   Click/Enter: our channel = open in Chat; "+ Add" = type name (and key). Empty
//   Backspace undoes. Backspace twice on a channel = delete (not Public/primary).
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace dm {

class ChannelScan;
class McNode;
class MsgStore;
class StatusDisplay;

class ChannelsUi {
 public:
  enum Filter : uint8_t { All, OnlyMc, OnlyMt, FilterCount };
  // net 0 = MeshCore (idx = kanalindeks i McNode), 1 = Meshtastic (idx i ChannelScan).
  using OpenFn = void (*)(void* ctx, int net, int idx);
  // Called after a deletion, so Chat can fix its channel index (network, deleted index).
  using RemovedFn = void (*)(void* ctx, int net, int idx);
  void setRemovedFn(RemovedFn f) { removed_ = f; }

  void begin(ChannelScan* scan, McNode* node, MsgStore* store, OpenFn open, void* ctx);
  void onEnter();
  // Which networks are turned on (Settings). A turned-off network is not shown (channels, heard
  // channels and "+ Add"); with only one network there is no filter to choose.
  void setNets(bool mc, bool mt) {
    mc_on_ = mc;
    mt_on_ = mt;
  }
  bool bothNets() const { return mc_on_ && mt_on_; }
  bool mcOn() const { return mc_on_; }
  bool mtOn() const { return mt_on_; }  // the tab is selected: the cursor on the first channel, no filter running

  // What to show (shared by the text display and LVGL): filter, the visible
  // rows, the detail line and help/input. rows = number of visible rows.
  static constexpr int kViewRows = 12;
  struct ViewRow {
    char net[3];        // "MC"/"MT" ("" for "+ Add")
    char name[48];      // channel name or "+ Add ... channel"
    char unread[8];     // "3" or ""
    char pkts[8];       // number of heard packets or ""
    char age[8];        // time since last heard or ""
    uint16_t fg;        // tekstfarve (RGB565)
    bool add, sel, confirm;
  };
  struct View {
    char filter[64];
    bool filter_sel, filter_edit, single_net;
    int nrows;
    ViewRow rows[kViewRows];
    char detail[96];
    uint16_t detail_fg;
    bool input;          // typing (name or key)
    char input_text[64]; // what is typed (or the help text)
  };
  void view(View& v, int rows);
  // Tap from LVGL: the filter or row no. r of the visible ones.
  void tapFilter();
  void tapRow(int r);
  // Touch-first list (wish 11 Dec 2026): one tap opens the channel (or starts "+ Add") at once.
  void tapOpen(int r);
  void key(char c);
  // The name field under "+ Add" (special characters allowed); the key is base64 and has none.
  bool textField(char*& buf, size_t& cap) {
    if (input_step_ != 1) return false;
    buf = in_name_;
    cap = sizeof(in_name_);
    return true;
  }
  void stepY(int dir);
  // Navigation (22 Nov 2026): up from the filter goes to the tab bar; inputLen > 0 = a held
  // Backspace may delete in the name/key field.
  bool atTop() const { return sel_ < 0 && !filter_edit_ && !input_step_; }
  bool inputActive() const { return input_step_ != 0; }
  size_t inputLen() const { return !input_step_ ? 0 : strlen(input_step_ == 1 ? in_name_ : in_key_); }
  bool wantsX() const { return filter_edit_; }
  void stepX(int dir);
  void click();
  bool needsRedraw() const;

 private:
  enum ItemType : uint8_t { McJoined, MtJoined, AddMc, AddMt };
  struct Item {
    ItemType type;
    int idx;  // McJoined: kanalindeks, MtJoined: MT-indeks
  };
  static constexpr int kMaxItems = 40 + 8 + 2;
  void removeSelected();
  RemovedFn removed_ = nullptr;
  int collect(Item* out, int cap) const;
  void cycle(int dir);
  void note(const char* fmt, ...);
  void activate(const Item& it);
  void finishInput();

  ChannelScan* scan_ = nullptr;
  McNode* node_ = nullptr;
  MsgStore* store_ = nullptr;
  OpenFn open_ = nullptr;
  void* ctx_ = nullptr;

  Filter filter_ = All;
  bool mc_on_ = true, mt_on_ = true;
  bool filter_edit_ = false;
  int sel_ = 0;  // -1 = the filter, otherwise position in the list
  int top_ = 0;
  int view_rows_ = 11;  // visible rows in the last view (for taps)
  uint32_t drawn_version_ = 0, drawn_store_ = 0;
  bool dirty_ = true;

  // Confirm deletion (index in the list, -1 = none).
  int confirm_ = -1;
  // Input of a new channel: 0 = none, 1 = name, 2 = key.
  uint8_t input_step_ = 0;
  uint8_t input_net_ = 0;
  char in_name_[32] = "";
  char in_key_[48] = "";
  char note_[48] = "";
  uint32_t note_ms_ = 0;
};

}  // namespace dm
