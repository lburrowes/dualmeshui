// SPDX-License-Identifier: MIT
// DualMesh – messages for the UI, divided into conversations (a channel or a DM on one network).
//
// - The latest messages from all conversations in a ring buffer in PSRAM (used without an SD card).
// - Each conversation is saved on SD in /sd/dualmesh/msgs/<id>.txt (one line per message,
//   tab-separated: unix time, kind, status, hops, sender/channel, text). The file
//   is trimmed to the limit (msgs_per_channel / msgs_per_dm) when it is opened and when
//   it has grown too large.
// - The "view" is the open conversation (Chat): loaded from SD on a switch,
//   otherwise from the ring buffer. New messages in the open conversation are also put in it.
// - Unread are counted per conversation (in RAM; reset at restart).
// Conversation id: "mcc_xxxxxxxx" (MeshCore channel), "mcd_xxxxxxxxxxxx" (MeshCore DM,
// the public key's first 6 bytes), "mtc_xxxxxxxx" (Meshtastic channel).
// Used only from the loop() task.
#pragma once
#include <cstddef>
#include <cstdint>

namespace dm {

struct Msg {
  enum Kind : uint8_t { ChannelIn, ChannelOut, DirectIn, DirectOut };
  // Relayed (12 Dec 2026): a Meshtastic DM heard repeated by another node, but no ACK from the
  // recipient (Meshtastic's "implicit ACK"; the app shows it as reached the mesh, not as failed).
  enum Status : uint8_t { None, Queued, Delivered, Failed, Relayed };
  uint32_t rx_ms = 0;     // millis() when it came in / was sent (0 = loaded from SD)
  uint32_t ts = 0;        // unix time (0 = the clock was not set)
  uint32_t seq = 0;       // sequence number (for status updates of sent DMs)
  uint8_t net = 1;        // bit i NetId (MeshCore = 1, Meshtastic = 2)
  Kind kind = ChannelIn;
  Status status = None;
  uint8_t hops = 0;
  // Received signal (only for new incoming messages; not saved on SD). Used by the MQTT bridge.
  bool has_sig = false;
  int16_t rssi = 0;       // dBm
  int8_t snr_q4 = 0;      // SNR x 4 (dB)
  char conv[20] = "";     // conversation id
  char peer[32] = "";     // channel name, or the contact's name for a DM
  char text[168] = "";    // as received (channel: "sender: text")
};

// 32-bit FNV-1a (for conversation ids from a channel key; not cryptographic).
uint32_t fnv1a(const void* data, size_t n, uint32_t h = 2166136261u);

class MsgStore {
 public:
  static constexpr int kMaxLimit = 1000;  // highest limit per conversation
  static constexpr int kMaxConvs = 64;    // conversations with unread counting

  bool begin(size_t capacity = 100);
  void setSd(bool mounted) { sd_ = mounted; }
  void setLimits(int per_channel, int per_dm);
  int limitFor(const char* conv) const;
  // Time limit for the view (days, 0 = none); the count or the time that hits
  // first decides what Chat shows (the user's wish 15 Nov 2026).
  void setDayLimits(int channel_days, int dm_days);
  // Oldest unix time shown in the conversation (0 = all).
  uint32_t cutoffFor(const char* conv, uint32_t now_ts) const;
  // Clear one conversation / all conversations with a prefix ("mcc_", "mtc_", "mcd_"):
  // the file on SD, the messages in RAM and the unread. Returns the number of conversations.
  int clear(const char* conv);
  int clearPrefix(const char* prefix);

  // New message: in the ring buffer, in the view (if the conversation is open), on SD (persist)
  // and as unread (if incoming and the conversation is not open). Returns seq.
  uint32_t push(const Msg& m, bool persist = true);
  // Called for every new message (e.g. the MQTT bridge).
  using PushHook = void (*)(const Msg& m);
  void setPushHook(PushHook h) { hook_ = h; }
  // New status for a sent message (e.g. DM acknowledged); write = save it on SD now.
  void setStatus(uint32_t seq, Msg::Status st, bool write);

  // Open conversation (Chat).
  void open(const char* conv, const char* title);
  const char* openId() const { return open_id_; }
  const char* openTitle() const { return open_title_; }
  size_t viewSize() const { return v_count_; }
  const Msg& viewAt(size_t i) const;  // 0 = oldest
  bool viewActive() const { return view_active_; }  // Chat is shown (read at once)
  void setViewActive(bool on);

  // The Chats list (touch-first UI, 12 Dec 2026): every conversation's last message, newest first.
  // Filled by push() and, after start, from the last line of each file on SD (scanSd).
  struct Recent {
    char conv[20];
    char who[24];   // the sender (peer) of the last message; "" = own
    char text[48];  // the start of the last message
    uint32_t ts;    // unix time of the last message (0 = unknown)
    uint32_t unread;
    uint8_t net;    // 1 MeshCore, 2 Meshtastic
    bool out;       // the last message was sent by us
  };
  int recent(Recent* out, int max) const;
  void scanSd();  // read the last message of every conversation file (once, after start)

  uint32_t unread(const char* conv) const;
  uint32_t totalUnread() const;
  uint32_t unreadPrefix(const char* prefix) const;  // e.g. "mcd_" = all DMs
  // Writes 3 x the limit + 5 test messages to the conversation "zz_selvtest" (SD), opens it
  // again and checks count, order, trimming and unread; deletes the file afterwards
  // and reopens the conversation that was open. Monitor: M.
  bool selfTest();
  uint32_t version() const { return version_; }  // changes with every new/changed message
  void touch() { ++version_; }
  // Number of older messages in the ring buffer (no longer used by the UI).
  size_t size() const { return count_; }
  const Msg& at(size_t i) const;

 private:
  struct Conv {
    char id[20];
    uint32_t unread;
    char who[24];  // the last message (for the Chats list)
    char text[48];
    uint32_t ts;
    uint8_t net;
    bool out;
  };
  void noteLast(const Msg& m);
  Conv* conv(const char* id, bool create);
  void appendFile(const Msg& m);
  void loadFile(const char* id);
  void trimFile(const char* id, int keep);
  void path(const char* id, char* out, size_t n, const char* ext = "txt") const;
  Msg& viewAdd();

  Msg* buf_ = nullptr;  // ring buffer, all conversations
  size_t cap_ = 0, head_ = 0, count_ = 0;
  Msg* view_ = nullptr;  // open conversation (kMaxLimit)
  size_t v_head_ = 0, v_count_ = 0, v_cap_ = 0;
  char open_id_[20] = "";
  char open_title_[40] = "";
  bool view_active_ = false;
  Conv convs_[kMaxConvs] = {};
  int n_convs_ = 0;
  int per_channel_ = 200, per_dm_ = 200;
  int days_channel_ = 0, days_dm_ = 0;
  void forget(const char* id_or_prefix, bool prefix);
  bool sd_ = false;
  uint32_t seq_ = 0;
  uint32_t version_ = 0;
  PushHook hook_ = nullptr;
};

}  // namespace dm
