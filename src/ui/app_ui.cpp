// SPDX-License-Identifier: MIT
#include "ui/app_ui.h"

#include "storage/sd_log.h"
#include "geo_text.h"
#include "i18n.h"
#include "net/channel_scan.h"
#include "ui/contact_colors.h"
#include "version.h"
#include "ui/lv/lv_port.h"
#include "lvgl.h"
#include "util/wall_clock.h"

#include <Arduino.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include "esp_heap_caps.h"

namespace dm {

namespace {
constexpr int kOvMaxCells = KeyMap::kMaxVariants;  // variants in the special character bar

}  // namespace

// Shared with the drawing code (app_ui_lv.cpp).
const char* contactTypeName(uint8_t t) {
  switch (t) {
    case ADV_TYPE_CHAT: return "chat";
    case ADV_TYPE_REPEATER: return "repeat";
    case ADV_TYPE_ROOM: return "room";
    case ADV_TYPE_SENSOR: return "sensor";
    default: return "?";
  }
}

void contactAge(char* out, size_t n, uint32_t secs) {
  if (secs < 90) snprintf(out, n, "%lus", (unsigned long)secs);
  else if (secs < 5400) snprintf(out, n, "%lum", (unsigned long)(secs / 60));
  else if (secs < 172800) snprintf(out, n, "%lut", (unsigned long)(secs / 3600));
  else snprintf(out, n, "%lud", (unsigned long)(secs / 86400));
}

void AppUi::begin(StatusDisplay* d, McNode* node, McRadio* radio, MsgStore* store, Keyboard* kb,
                  Trackball* tb, StatusViewFn status_view, const Settings& s, KeyMap* km,
                  Touch* touch) {
  km_ = km;
  touch_ = touch;
  d_ = d;
  node_ = node;
  radio_ = radio;
  store_ = store;
  kb_ = kb;
  tb_ = tb;
  status_panel_.vfn = status_view;
  applySettings(s);
  last_wake_ms_ = millis();
  contacts_ = static_cast<ContactInfo*>(
      heap_caps_calloc(kMaxContacts, sizeof(ContactInfo), MALLOC_CAP_SPIRAM));
  dirty_ = true;
}

void AppUi::applySettings(const Settings& s) {
  set_ = s;
  if (set_.sensitivity < 1) set_.sensitivity = 1;
  if (set_.sensitivity > 10) set_.sensitivity = 10;
  if (d_) d_->setBrightness(set_.screen_brightness);
  if (kb_lit_ && kb_) kb_->setBacklight(set_.kb_backlight);
}

void AppUi::screenWake(const char* why) {
  last_wake_ms_ = millis();
  if (dimmed_) {
    dimmed_ = false;
    d_->setDimmed(false);
  }
  if (!screen_off_) return;
  screen_off_ = false;
  if (power_fn_) power_fn_(true);  // full speed for drawing (power save)
  d_->setPower(true);
  draw(true);  // drawing was skipped while the screen was off
  DLOG.dbg("[UI] screen on (%s)\n", why);
}

void AppUi::screenSleep() {
  if (screen_off_) return;
  screen_off_ = true;
  dimmed_ = false;
  d_->setPower(false);
  DLOG.dbg("[UI] screen off after %u s without input\n", unsigned(set_.screen_timeout_s));
  if (power_fn_) power_fn_(false);
}

void AppUi::activity() {
  last_activity_ms_ = millis();
  last_wake_ms_ = last_activity_ms_;
  if (!kb_lit_ && kb_ && set_.kb_backlight) {
    kb_->setBacklight(set_.kb_backlight);
    kb_lit_ = true;
  }
}

// Pulses per step: sensitivity 10 = 1 pulse, 5 = 3, 1 = 6.
static int pulsesPerStep(uint8_t sens) { return 1 + (10 - sens) * 5 / 9; }

void AppUi::tick() {
  if (!d_) return;
  const uint32_t now = millis();
  // If the screen is off, input only wakes it (it is not used), so you do not
  // select or type anything blindly.
  const bool dark = screen_off_;
  bool input = false;
  if (kb_ && now - last_kb_ms_ >= 10) {
    last_kb_ms_ = now;
    for (int i = 0; i < 8; ++i) {  // empty a fast key sequence
      const char c = kb_->poll();
      if (!c) break;
      input = true;
      if (!dark) handleKey(c);
    }
    if (kb_->takeActivity()) {  // all keys, also Shift/Alt/Sym/Mic
      activity();
      input = true;
    }
  }
  if (tb_) {
    const TrackballEvent e = tb_->read(set_.click_delay_ms);
    if (e.dx || e.dy || e.click) {
      activity();
      input = true;
    }
    if (!dark) handleTrackball(e);
    sosHold(tb_->held());  // also works with the screen off
  }
  if (touch_ && now - last_touch_ms_ >= 20) {
    last_touch_ms_ = now;
    // A tap fires on release, so a drag (scroll in Chat, the user's wish 17 Nov 2026) does not
    // also become a tap on a message or tab. If the touch wakes the screen, it is used
    // only for that (nothing is selected blindly).
    int x, y;
    const Touch::Phase ph = touch_->poll(x, y);
    if (ph == Touch::Phase::Down) {
      activity();
      input = true;
      td_x_ = x;
      td_y_ = y;
      td_last_y_ = y;
      td_last_x_ = x;
      td_drag_ = false;
      td_acc_ = 0;
      td_wake_ = dark;
    } else if (ph == Touch::Phase::Move && !td_wake_) {
      activity();
      const int dy = y - td_y_;
      if (!td_drag_ && (dy > kDragStartPx || dy < -kDragStartPx || x - td_x_ > kDragStartPx ||
                        td_x_ - x > kDragStartPx))
        td_drag_ = true;
      const bool qdrag = scr_ == ScrChat && lvQuickRowAt(td_y_);  // the quick replies scroll sideways
      if (td_drag_ && qdrag) {
        quick_scroll_ -= x - td_last_x_;
        dirty_ = true;
      }
      if (td_drag_ && scr_ == ScrChats && !panelOn()) {  // the Chats list follows the finger, a row at a time
        tb_nav_ = false;
        td_acc_ += y - td_last_y_;
        while (td_acc_ >= kChatsRowPx || td_acc_ <= -kChatsRowPx) {
          const int step = td_acc_ > 0 ? 1 : -1;
          td_acc_ -= step * kChatsRowPx;
          chats_scroll_ -= step;  // finger up = further down the list
          if (chats_scroll_ < 0) chats_scroll_ = 0;
          dirty_ = true;
        }
      }
      if (td_drag_ && scr_ == ScrChat && !qdrag) {
        // Finger down = older messages come into view (as on a phone).
        td_acc_ += y - td_last_y_;
        while (td_acc_ >= kChatStepPx || td_acc_ <= -kChatStepPx) {
          const int step = td_acc_ > 0 ? 1 : -1;
          td_acc_ -= step * kChatStepPx;
          chat_scroll_ += step;
          if (chat_scroll_ < 0) chat_scroll_ = 0;
          dirty_ = true;
        }
      }
      if (td_drag_ && scr_ == ScrSettings && !panelOn() && !lv_panel_) {  // the settings page follows the finger
        set_scroll_ -= y - td_last_y_;
        dirty_ = true;
      }
      if (td_drag_ && scr_ == ScrMap && map_ && !menu_open_ && td_y_ >= kStatH && td_y_ < 240 - kNavH) {  // not from the bars
        // The map follows the finger (as on a phone).
        const int mx = td_last_x_ - x, my = td_last_y_ - y;
        if (mx || my) {
          map_follow_ = false;
          map_->panPx(mx, my);
          dirty_ = true;
        }
      }
      td_last_y_ = y;
      td_last_x_ = x;
    } else if (ph == Touch::Phase::Up) {
      if (!td_wake_ && !td_drag_ && !dark) handleTap(td_x_, td_y_);
      td_wake_ = false;
    }
  }
  if (input) screenWake("input");  // turns on a screen that is off and brightens a dimmed one
  // Shared location: when the conversation is chosen (Chat open), the text is ready in the input.
  if (share_pending_ && scr_ == ScrChat && tgt_ != TgtNone && !menu_open_) {
    share_pending_ = false;
    char t[48];
    const int n = geo::formatLoc(t, sizeof(t), share_lat_, share_lon_);
    if (in_len_ && in_len_ + 1 < sizeof(in_)) in_[in_len_++] = ' ';
    if (n > 0 && in_len_ + size_t(n) < sizeof(in_)) {
      memcpy(in_ + in_len_, t, size_t(n) + 1);
      in_len_ = uint16_t(in_len_ + n);
    }
    typing_ = true;
    snprintf(note_, sizeof(note_), share_save_ ? "Enter sends (the point is saved)" : "Enter sends the location");
    note_ms_ = millis();
    dirty_ = true;
  } else if (share_pending_ && (scr_ == ScrMap || scr_ == ScrSettings)) {
    share_pending_ = share_save_ = false;  // deling fortrudt
  }
  // The first conversation: MeshCore #Public (when the node runs).
  if (tgt_ == TgtNone && node_ && node_->channelCount() > 0) openChannel(0, 0, false);
  else if (tgt_ == TgtNone && chan_ && chan_->mtOn() && scan_ && scan_->mtChannelCount() > 0 &&
           (!node_ || !node_->channelCount()))
    openChannel(1, 0, false);  // MeshCore turned off: Meshtastic's primary channel
  if (store_) {
    // Read = Chat is shown on a screen that is on.
    store_->setViewActive(scr_ == ScrChat && !screen_off_);
    // A new message from another node (channel or DM, both networks) wakes the screen.
    const uint32_t u = store_->totalUnread();
    if (u > last_unread_) screenWake("new message");
    if (u != last_unread_) dirty_ = true;
    last_unread_ = u;
  }
  // A fresh clock from here: keyboard/touch are read over I²C above, so activity() and
  // send() have stamped times AFTER `now`. With `now` the difference wrapped around (uint32)
  // and turned off the keyboard backlight/removed the message at once ("only blinks briefly").
  const uint32_t t = millis();
  if (kb_lit_ && t - last_activity_ms_ >= uint32_t(set_.kb_backlight_timeout_s) * 1000u) {
    kb_->setBacklight(0);
    kb_lit_ = false;
  }
  // Screen off: only on battery (unless screen_timeout_on_usb). If USB is plugged
  // in, the screen turns on again.
  const bool usb = set_.usb_connected && set_.usb_connected();
  const bool may_sleep = set_.screen_timeout_s > 0 && (!usb || set_.screen_timeout_on_usb);
  // USB unplugged (or timeout turned on): the countdown starts now, not from the last
  // input (otherwise the screen turned off at once, because the time had run out on USB).
  if (may_sleep && !may_sleep_) last_wake_ms_ = t;
  may_sleep_ = may_sleep;
  if (!may_sleep) {
    if (screen_off_) screenWake("USB");
  } else if (!screen_off_) {
    const uint32_t idle = t - last_wake_ms_, limit = uint32_t(set_.screen_timeout_s) * 1000u;
    if (idle >= limit) {
      screenSleep();
    } else if (!dimmed_ && limit > 5000 && idle >= limit - 5000) {
      dimmed_ = true;  // dim 5 s before the screen turns off
      d_->setDimmed(true);
    }
  }

  static uint32_t colors_ms = 0;
  if (node_ && (colors_ms == 0 || t - colors_ms > 10000)) {  // name -> contact color
    colors_ms = t ? t : 1;
    ccolor::refresh(node_);
  }
  if (mt_ && mt_->version() != seen_mt_version_) {  // new/changed Meshtastic node
    seen_mt_version_ = mt_->version();
    if (scr_ == ScrContacts) dirty_ = true;
  }
  if (store_ && store_->version() != seen_version_) {
    seen_version_ = store_->version();
    if (scr_ == ScrChat || scr_ == ScrContacts || scr_ == ScrHome || scr_ == ScrChats) dirty_ = true;
  }
  if (note_[0] && t - note_ms_ > 4000) {
    note_[0] = 0;
    dirty_ = true;
  }
  // The map: one tile is loaded at a time (the SD bus is shared with the radio), and follow mode
  // keeps the own position in the middle.
  if (scr_ == ScrMap && map_ && !screen_off_) {
    if (map_->pump(1)) dirty_ = true;
    if (track_ && track_->version() != track_seen_) {  // a new point in the track / another track shown
      track_seen_ = track_->version();
      dirty_ = true;
    }
    if (caches_ && caches_->version() != caches_seen_) {  // found/target changed
      caches_seen_ = caches_->version();
      dirty_ = true;
    }
    static uint32_t follow_ms = 0;
    if (map_follow_ && t - follow_ms > 2000) {
      follow_ms = t;
      mapCenterSelf();
    }
  }
  // The status screen is updated every second; the others on changes (and every 5 s for age).
  const uint32_t period =
      (scr_ == ScrStatus || scr_ == ScrSettings || scr_ == ScrChannels) ? 1000 : 5000;
  if (scr_ == ScrChannels && chan_ && chan_->needsRedraw()) dirty_ = true;
  if (panelOn() && panel_->needsRedraw()) dirty_ = true;
  if (sos_confirm_ && t - sos_confirm_ms_ > 15000) {  // no answer: undo
    sos_confirm_ = false;
    dirty_ = true;
  }
  // Screen off: do not draw (saves SPI time for the radio); everything is drawn on wake-up.
  if (!screen_off_ && (dirty_ || now - last_draw_ms_ >= period)) draw(false);
  if (!screen_off_) {
    const uint32_t t_lv = micros();
    lvport::handle();
    const uint32_t us = micros() - t_lv;
    if (us > max_lv_us_) max_lv_us_ = us;
  }
}

void AppUi::handleKey(char c) {
  dirty_ = true;
  if (sos_confirm_) {  // Enter = confirm, everything else undoes
    sos_confirm_ = false;
    const bool on = sos_active_ && sos_active_();
    if ((c == '\r' || c == '\n') && sos_set_) {
      sos_set_(!on);
      snprintf(note_, sizeof(note_), on ? "SOS stopped" : "SOS ACTIVATED");
    } else {
      snprintf(note_, sizeof(note_), "SOS cancelled");
    }
    note_ms_ = millis();
    return;
  }
  if (upd_notice_) {  // popup about new firmware: Enter selects, Backspace/Esc = Later
    if (c == '\r' || c == '\n') updNoticeChoose(upd_sel_);
    else if (c == 0x08 || c == 0x7F || c == 0x1B) updNoticeChoose(1);
    return;
  }
  if (menu_open_) {  // gear menu: Enter runs, Backspace/Esc closes
    if (c == '\r' || c == '\n') menuRun();
    else if (c == 0x08 || c == 0x7F || c == 0x1B) menuClose();
    return;
  }
  if (c == Keyboard::kBackspaceRepeat) {  // held Backspace: only deletes text, never anything else
    bool text;
    if (panelOn()) text = false;  // the subscreens: only single presses
    else if (scr_ == ScrSettings) text = menu_ && menu_->textLen() > 0;
    else if (scr_ == ScrChannels) text = chan_ && chan_->inputLen() > 0;
    else text = in_len_ > 0;
    if (!text) return;
    c = 0x08;
  }
  if (tab_focus_) {  // the tab bar: Enter goes into the list; otherwise the key works as in the list
    tab_focus_ = false;
    if (c == '\r' || c == '\n' || c == 0x08 || c == 0x7F) return;
  }
  if (uint8_t(c) == (Keyboard::kAltFlag | 'h')) {  // Alt+H: Home from anywhere (h has no Alt symbol)
    goHome();
    return;
  }
  if (scr_ == ScrHome) {  // Home: C Chats, N Contacts, M Map, S Settings; Enter = the trackball's item
    const char k = char(uint8_t(c) & 0x7F) | 0x20;
    if (c == '\r' || c == '\n') {
      openHomeTile(home_sel_);
      return;
    }
    if (uint8_t(c) & Keyboard::kAltFlag) return;
    if (k == 'c') navGo(0);
    else if (k == 'n') navGo(1);
    else if (k == 'm') navGo(3);
    else if (k == 's') navGo(4);
    return;
  }
  if (uint8_t(c) & Keyboard::kAltFlag) {  // Alt + letter: a symbol, only where text is typed
    handleAlt(char(uint8_t(c) & 0x7F));
    return;
  }
  if (panelOn()) {
    panel_->key(c);
    if (panel_->wantsClose()) openPanel(nullptr);
    return;
  }
  if (scr_ == ScrMap) {  // the map takes all keys (zoom, center, back)
    handleMapKey(c);
    return;
  }
  if (c == kKeyEmoji) {  // Mic: the emoji picker (only in Chat/Contact)
    if (!panel_ && scr_ != ScrSettings && scr_ != ScrChannels) emojiToggle();
    return;
  }
  if (scr_ == ScrSettings && menu_ && (c == 0x08 || c == 0x7F || c == 0x1B) && menu_->atHome() &&
      !menu_->textLen()) {
    goHome();  // Backspace on the Settings home: back to Home (inside a page it goes back one level)
    return;
  }
  if (scr_ == ScrSettings || scr_ == ScrChannels) {  // the menu/channel tab takes all keys
    ov_n_ = 0;  // a new key confirms any selected special character
    if (scr_ == ScrSettings) {
      if (menu_) menu_->key(c);
    } else if (chan_) {
      chan_->key(c);
    }
    // Special characters as in Chat, when the key was typed in a text field that allows them.
    char* b;
    size_t cap;
    if (uint8_t(c) >= 0x20 && uint8_t(c) < 0x7F && extField(b, cap)) {
      const size_t n = strlen(b);
      if (n && b[n - 1] == c) showVariants(c, true);
    }
    return;
  }
  if (c == '\r' || c == '\n') {
    ov_n_ = 0;
    if (typing_ || in_len_) {
      send();
    } else if (scr_ == ScrContacts && contactRows() > 0) {
      openContact(sel_);
    } else if (scr_ == ScrChats) {
      chatsOpen(chats_sel_);
    }
    return;
  }
  if (c == 0x08 || c == 0x7F) {  // backspace
    ov_n_ = 0;
    if (in_len_) {
      do {
        --in_len_;
      } while (in_len_ && (uint8_t(in_[in_len_]) & 0xC0) == 0x80);
      in_[in_len_] = 0;
    } else if (scr_ == ScrChat) {
      typing_ = false;  // Backspace in an empty field: back to the list
      goBack();
    } else if (typing_) {
      typing_ = false;  // backspace in an empty line cancels
    } else if (scr_ == ScrChats) {
      goHome();
    } else if (scr_ == ScrContacts && contactRows() > 0) {
      deleteContact(sel_);  // twice = delete (the user's wish 17 Nov 2026)
    }
    return;
  }
  if (uint8_t(c) < 0x20) return;  // other control characters are ignored
  if (scr_ == ScrChats && !typing_) {  // typing in Chats: write to the selected conversation
    chatsCollect();
    if (chats_sel_ >= n_chats_ || chats_[chats_sel_].kind < 0) return;
    chatsOpen(chats_sel_);
  }
  if (!typing_) {
    if (scr_ == ScrContacts && contactRows() > 0) openContact(sel_);  // write a DM
    else if (scr_ != ScrChat) switchTo(ScrChat);  // type to the open conversation
    startTyping(false);
  }
  if (in_len_ + 1 < sizeof(in_) && in_len_ < MAX_TEXT_LEN) {
    in_[in_len_++] = c;
    in_[in_len_] = 0;
    showVariants(c);
  }
}

// The map: + / o = zoom in, - / i = zoom out (the keys' printing), c = center on own position (and follow it),
// Enter/m/d = the map's menu (share/save/remove), Backspace = the tab bar.
void AppUi::handleMapKey(char c) {
  if (!map_) return;
  if (c == 0x08 || c == 0x7F || c == 0x1B) {
    goHome();  // the map has no text field: Backspace = back (before: the tab bar)
  } else if (c == '+' || c == 'o' || c == 'O' || c == '=') {  // the O key has "+" printed on it
    map_->setZoom(map_->zoom() + 1);
  } else if (c == '-' || c == 'i' || c == 'I') {  // the I key has "-" printed on it
    map_->setZoom(map_->zoom() - 1);
  } else if (c == 'c' || c == 'C') {
    map_follow_ = true;
    mapCenterSelf();
  } else if (c == '\r' || c == '\n' || c == 'm' || c == 'M' || c == 'd' || c == 'D') {
    openMapMenu();
  } else if ((c == 'g' || c == 'G') && caches_panel_) {  // genvej: Geocaches
    openPanel(caches_panel_);
  } else if ((c == 's' || c == 'S') && tracks_panel_) {  // genvej: Gemte spor
    openPanel(tracks_panel_);
  } else if ((c == 'k' || c == 'K') && maps_panel_) {  // genvej: Kortpakker
    openPanel(maps_panel_);
  }
}

void AppUi::notify(const char* msg) {
  snprintf(note_, sizeof(note_), "%s", msg ? msg : "");
  note_ms_ = millis();
  dirty_ = true;
}

void AppUi::showOnMap(double lat, double lon) {
  if (!map_) return;
  if (panel_) openPanel(nullptr);
  switchTo(ScrMap);  // (the first opening centers on GPS; that is why the center is set afterwards)
  tab_focus_ = false;
  map_follow_ = false;
  map_->setCenter(lat, lon);
  dirty_ = true;
}

bool AppUi::mapTarget(double& lat, double& lon) {
  if (map_ && map_->centered() && !map_follow_) {
    lat = map_->centerLat();
    lon = map_->centerLon();
    return true;
  }
  MapMarker m[1];
  if (markers_ && markers_(m, 1) > 0 && m[0].kind == 0) {
    lat = m[0].lat;
    lon = m[0].lon;
    return true;
  }
  return false;
}

int AppUi::pointNearCenter() {
  if (!points_ || !map_) return -1;
  int best = -1;
  double bd = 15.0 * 15.0;  // at most 15 px from the crosshair
  for (int i = 0; i < points_->count(); ++i) {
    const double dx = map_->worldX(points_->at(i).lon) - map_->cx();
    const double dy = map_->worldY(points_->at(i).lat) - map_->cy();
    if (dx * dx + dy * dy < bd) {
      bd = dx * dx + dy * dy;
      best = i;
    }
  }
  return best;
}

void AppUi::openMapMenu() {
  menu_n_ = menu_sel_ = 0;
  menu_info_[0] = 0;
  double lat, lon;
  if (!mapTarget(lat, lon)) {
    snprintf(note_, sizeof(note_), "No position: move the map or wait for GPS");
    note_ms_ = millis();
    dirty_ = true;
    return;
  }
  share_lat_ = lat;
  share_lon_ = lon;
  geo::formatLoc(menu_title_, sizeof(menu_title_), lat, lon);
  menuAdd("Share in a conversation", MaLocShare);
  if (mt_ && scan_ && mt_->dataChannelIndex() >= 0 && mt_->dataChannelIndex() < scan_->mtChannelCount()) {
    char t[44];  // waypoint on "Data channel" (as position/telemetry)
    snprintf(t, sizeof(t), "Send as waypoint (%.20s)", scan_->mtChannel(mt_->dataChannelIndex()).name);
    menuAdd(t, MaWaypoint);
  }
  if (points_) {
    menuAdd("Share and save on map", MaLocShareSave);
    menuAdd("Save on map", MaLocSave);
    const int p = pointNearCenter();
    if (p >= 0) {
      char t[44];
      snprintf(t, sizeof(t), "Remove point (%.24s)", points_->at(p).label);
      menuAdd(t, MaLocRemove);
    }
    if (points_->count() > 0) {
      char t[44];
      snprintf(t, sizeof(t), "Clear all saved points (%d)", points_->count());
      menuAdd(t, MaLocClearAll);
    }
  }
  if (track_) {
    if (track_->recording()) menuAdd("Stop and save track", MaTrackStop);
    else menuAdd("Start track", MaTrackStart);
    if (tracks_panel_) menuAdd("Saved tracks", MaTrackList);
    if (caches_panel_) menuAdd("Geocaches", MaCaches);
    if (maps_panel_) menuAdd("Map packs", MaMaps);
    if (track_->shownName()[0]) menuAdd("Hide shown track", MaTrackHide);
  }
  menu_open_ = true;
  dirty_ = true;
}

void AppUi::openLocMenu(double lat, double lon) {
  menu_n_ = menu_sel_ = 0;
  menu_info_[0] = 0;
  loc_lat_ = lat;
  loc_lon_ = lon;
  geo::formatLoc(menu_title_, sizeof(menu_title_), lat, lon);
  menuAdd("Show on map", MaLocView);
  if (points_) menuAdd("Save on map", MaLocKeep);
  menu_open_ = true;
  dirty_ = true;
}

void AppUi::mapCenterSelf() {
  if (!map_ || !markers_) return;
  MapMarker m[1];
  if (markers_(m, 1) > 0 && m[0].kind == 0) {
    map_->setCenter(m[0].lat, m[0].lon);
  } else if (map_follow_) {
    map_follow_ = false;
    snprintf(note_, sizeof(note_), "No GPS position yet");
    note_ms_ = millis();
  }
  dirty_ = true;
}

bool AppUi::extField(char*& buf, size_t& cap) {
  if (scr_ == ScrSettings && !panel_ && menu_) return menu_->textField(buf, cap);
  if (scr_ == ScrChannels && chan_) return chan_->textField(buf, cap);
  return false;
}

bool AppUi::overlayOn() {
  if (ov_n_ <= 0) return false;
  if (!ov_ext_) return typing_;
  char* b;
  size_t cap;
  return extField(b, cap);
}

void AppUi::showVariants(char key, bool ext) {
  ov_ext_ = ext;
  ov_alt_ = false;
  ov_key_ = key;
  ov_sel_ = -1;
  // A keyboard in character mode cannot report Alt: its letters' bar also holds the Alt symbols.
  const bool syms = kb_ && !kb_->rawMode();
  ov_n_ = km_ ? km_->variants(key, ov_vars_, kOvMaxCells, syms) : 0;
}

// Alt + letter (e.g. Alt + e = €): types the first symbol of keyboards/symbols.kbd where text is typed (Chat,
// or a Settings/Channel text field that allows special characters) and shows the key's symbols in the bar,
// so the trackball can pick another one. Ignored in subscreens, on the map and in ASCII-only fields.
void AppUi::handleAlt(char letter) {
  const char* syms[KeyMap::kMaxSymbols];
  const int n = km_ ? km_->symbols(letter, syms, KeyMap::kMaxSymbols) : 0;
  if (n <= 0 || panelOn() || scr_ == ScrMap) return;
  char* buf = in_;
  size_t cap = sizeof(in_);
  const bool ext = scr_ == ScrSettings || scr_ == ScrChannels;
  if (ext) {
    if (!extField(buf, cap)) return;
  } else if (!typing_) {  // as a typed letter: start writing in the open conversation
    if (scr_ == ScrContacts && contactRows() > 0) openContact(sel_);
    else if (scr_ != ScrChat) switchTo(ScrChat);
    startTyping(false);
  }
  const size_t len = strlen(buf), sn = strlen(syms[0]);
  if (len + sn + 1 > cap || (!ext && len + sn > MAX_TEXT_LEN)) return;
  memcpy(buf + len, syms[0], sn + 1);
  if (!ext) in_len_ = uint16_t(len + sn);
  ov_ext_ = ext;
  ov_alt_ = true;
  ov_key_ = letter;
  ov_n_ = 0;
  for (int i = 0; i < n && i < kOvMaxCells; ++i) ov_vars_[ov_n_++] = syms[i];
  ov_sel_ = 0;
  dirty_ = true;
}

// Replace the last typed character with variant idx (or the base key at -1).
void AppUi::applyVariant(int idx) {
  char* buf = in_;
  size_t cap = sizeof(in_);
  if (ov_ext_ && !extField(buf, cap)) return;
  const size_t len = strlen(buf);
  if (!ov_n_ || len == 0) return;
  int start = int(len) - 1;
  while (start > 0 && (uint8_t(buf[start]) & 0xC0) == 0x80) --start;
  if (ov_alt_ && idx < 0) idx = 0;  // Alt symbols have no base key
  char rep[5] = {ov_key_, 0};
  if (idx >= 0 && idx < ov_n_) snprintf(rep, sizeof(rep), "%s", ov_vars_[idx]);
  const size_t n = strlen(rep);
  if (start + n + 1 > cap) return;  // no room for the longer character
  memcpy(buf + start, rep, n);
  buf[start + n] = 0;
  if (!ov_ext_) in_len_ = uint16_t(start + n);
  ov_sel_ = idx;
  dirty_ = true;
}

void AppUi::handleTap(int x, int y) {
  dirty_ = true;
  tb_nav_ = false;  // touch: no selection bar in the lists
  tab_focus_ = false;  // touch selects directly; the cursor in the tab bar is for the trackball
  if (lv_panel_ && lvPanelTop() == 0) {  // a full-screen QR code (no header): a tap closes it
    if (panelOn() && !sos_confirm_ && !upd_notice_) openPanel(nullptr);
    return;
  }
  if (lv_panel_ && y >= lvPanelTop()) {
    const int r = lvPanelRowAt(y);
    if (upd_notice_ && !sos_confirm_) {  // popup: row 0 = Update now, 1 = Later
      if (r == 0 || r == 1) updNoticeChoose(r);
      return;
    }
    if (r >= 0 && panelOn() && !sos_confirm_) {  // SOS is confirmed only with keys
      panel_->tapRow(r);
      if (panel_->wantsClose()) openPanel(nullptr);
    }
    return;
  }
  lvTap(x, y);
}

void AppUi::channelRemoved(int net, int idx) {
  const bool mc = net == 0 && tgt_ == TgtMcChannel, mt = net == 1 && tgt_ == TgtMtChannel;
  if (!mc && !mt) return;
  if (tgt_idx_ == idx) openChannel(net, 0, false);  // the open channel is gone: Public/primary
  else if (tgt_idx_ > idx) --tgt_idx_;              // the list has moved up one
  dirty_ = true;
}

void AppUi::contactRemoved() {
  if (tgt_ != TgtMcDm && tgt_ != TgtMtDm) return;
  if (node_ && node_->channelCount() > 0) openChannel(0, 0, false);
  else openChannel(1, 0, false);
}

// Backspace on a contact: the first time asks (the title line), the second time within 4 s deletes.
// MeshCore: the contact is removed and contacts.txt is saved; Meshtastic: the node is removed from
// the node database. Both come back if they send a new advert/NodeInfo. The DM history
// stays on SD.
void AppUi::deleteContact(int i) {
  const uint32_t now = millis();
  if (del_sel_ != i || now - del_ms_ > 4000) {
    del_sel_ = i;
    del_ms_ = now;
    char name[40] = "";
    if (i < n_contacts_) snprintf(name, sizeof(name), "%s", contacts_[i].name);
    else if (mt_ && i - n_contacts_ < mt_->count()) mt_->nameOf(mt_->at(i - n_contacts_).num, name, sizeof(name));
    snprintf(note_, sizeof(note_), "Delete %.24s? Backspace again = yes", name);
    note_ms_ = now;
    dirty_ = true;
    return;
  }
  del_sel_ = -1;
  bool ok = false;
  char name[40] = "";
  bool was_open = false;
  if (i < n_contacts_ && node_) {
    snprintf(name, sizeof(name), "%s", contacts_[i].name);
    was_open = tgt_ == TgtMcDm && std::memcmp(tgt_pub_, contacts_[i].id.pub_key, PUB_KEY_SIZE) == 0;
    ContactInfo* ct = node_->lookupContactByPubKey(contacts_[i].id.pub_key, PUB_KEY_SIZE);
    ok = ct && node_->removeContact(*ct);
    if (ok) {
      node_->markContactsDirty();
      node_->saveContactsIfDirty(0);
    }
  } else if (mt_ && i - n_contacts_ < mt_->count()) {
    const uint32_t num = mt_->at(i - n_contacts_).num;
    mt_->nameOf(num, name, sizeof(name));
    was_open = tgt_ == TgtMtDm && tgt_mt_ == num;
    ok = mt_->removeNode(num);
  }
  if (ok) DLOG.printf("[UI] contact deleted: %s\n", name);
  if (ok && was_open) contactRemoved();
  snprintf(note_, sizeof(note_), ok ? "Deleted: %.30s" : "Could not delete %.20s", name);
  note_ms_ = now;
  refreshContacts();
  if (sel_ >= contactRows()) sel_ = contactRows() ? contactRows() - 1 : 0;
  dirty_ = true;
}

void AppUi::openChannel(int net, int idx, bool show) {
  if (!store_) return;
  char conv[20] = "", title[40] = "";
  if (net == 0 && node_) {
    ChannelDetails cd;
    if (idx < 0 || idx >= node_->channelCount() || !node_->channelAt(idx, cd)) return;
    McNode::channelConvId(cd.channel, conv, sizeof(conv));
    snprintf(tgt_name_, sizeof(tgt_name_), "%s%s", cd.name[0] == '#' ? "" : "#", cd.name);
    snprintf(title, sizeof(title), "%s (MC)", tgt_name_);
    tgt_ = TgtMcChannel;
  } else if (net == 1 && scan_) {
    if (idx < 0 || idx >= scan_->mtChannelCount()) return;
    const MtChannel& c = scan_->mtChannel(idx);
    snprintf(conv, sizeof(conv), "%s", c.conv);
    snprintf(tgt_name_, sizeof(tgt_name_), "%s", c.name);
    snprintf(title, sizeof(title), "%s (MT)", c.name);
    tgt_ = TgtMtChannel;
  } else {
    return;
  }
  tgt_idx_ = idx;
  if (scr_ == ScrChat) draftSave();  // conversation change in the chat: the draft stays with the old one
  store_->open(conv, title);
  if (scr_ == ScrChat) draftLoad();
  chat_scroll_ = 0;
  if (show) switchTo(ScrChat);
  dirty_ = true;
}

void AppUi::openDm(const ContactInfo& c, bool show) {
  if (!store_) return;
  char conv[20], title[40];
  McNode::dmConvId(c.id.pub_key, conv, sizeof(conv));
  std::memcpy(tgt_pub_, c.id.pub_key, PUB_KEY_SIZE);
  snprintf(tgt_name_, sizeof(tgt_name_), "%s", c.name);
  snprintf(title, sizeof(title), "DM %s", c.name);
  tgt_ = TgtMcDm;
  if (scr_ == ScrChat) draftSave();  // conversation change in the chat: the draft stays with the old one
  store_->open(conv, title);
  if (scr_ == ScrChat) draftLoad();
  chat_scroll_ = 0;
  if (show) switchTo(ScrChat);
  dirty_ = true;
}

void AppUi::openContact(int i) {
  if (i < 0) return;
  if (i < n_contacts_) openDm(contacts_[i]);
  else if (mt_ && i - n_contacts_ < mt_->count()) openMtDm(mt_->at(i - n_contacts_).num);
}

void AppUi::openMtDm(uint32_t num, bool show) {
  if (!store_ || !mt_) return;
  char conv[20], title[48], name[40];
  MtNode::dmConvId(num, conv, sizeof(conv));
  mt_->nameOf(num, name, sizeof(name));
  snprintf(tgt_name_, sizeof(tgt_name_), "%s", name);
  snprintf(title, sizeof(title), "DM %s (MT)", name);
  tgt_ = TgtMtDm;
  tgt_mt_ = num;
  if (scr_ == ScrChat) draftSave();  // conversation change in the chat: the draft stays with the old one
  store_->open(conv, title);
  if (scr_ == ScrChat) draftLoad();
  chat_scroll_ = 0;
  if (show) switchTo(ScrChat);
  dirty_ = true;
}

void AppUi::openPanel(Panel* p) {
  if (panel_) panel_->clearClose();
  const bool back_home = !p && panel_from_home_;  // closing a subscreen opened from Home
  panel_from_home_ = false;
  panel_ = p;
  if (!p && menu_ && !menu_->changed()) menu_->load();  // the panel may have changed settings
  if (p) {
    if (scr_ != ScrMap) scr_ = ScrSettings;  // the map can open a panel itself (e.g. Saved tracks)
    p->clearClose();
    p->onOpen();
  }
  if (back_home) {
    scr_ = ScrHome;
    tab_focus_ = false;
  }
  dirty_ = true;
}

void AppUi::switchTo(Screen s) {
  const Screen prev = scr_;
  panel_from_home_ = false;
  if (s != prev || s != ScrSettings) panel_ = nullptr;  // a panel belongs to its tab (Settings/Map)
  menu_open_ = false;                      // the gear menu belongs to the open conversation
  if (s == ScrChat && prev != ScrChat)
    chat_parent_ = prev == ScrContacts ? ScrContacts : prev == ScrChannels ? ScrChannels : ScrChats;
  if (prev == ScrChat && s != ScrChat) {  // out of the chat: typed text becomes a draft
    draftSave();
    emo_open_ = false;
    ov_n_ = 0;
  }
  scr_ = s;
  if (scr_ == ScrChat) draftLoad();
  if (scr_ == ScrChat && prev != ScrChat) quick_scroll_ = 0;  // the quick replies start at the first
  if (scr_ == ScrContacts || scr_ == ScrChats || scr_ == ScrHome) refreshContacts();
  // The first time the map is opened: start at own position if the GPS knows it (otherwise at the
  // first map pack's center).
  static bool map_opened = false;
  if (scr_ == ScrMap && map_ && !map_opened) {
    map_opened = true;
    MapMarker m[1];
    if (markers_ && markers_(m, 1) > 0 && m[0].kind == 0) {
      map_->setCenter(m[0].lat, m[0].lon);
      map_follow_ = true;
    }
  }
  // Back from the chat: the cursor stays on the channel you came from.
  if (scr_ == ScrChannels && chan_ && prev != ScrChat) chan_->onEnter();
  // The menu shows the current values unless there are changes that are not saved.
  if (scr_ == ScrSettings && menu_ && !menu_->changed()) menu_->load();
  dirty_ = true;
}

void AppUi::goBack() {
  if (scr_ != ScrChat) return;
  tab_focus_ = false;
  switchTo(chat_parent_);
}

void AppUi::goHome() {
  tab_focus_ = false;
  menu_open_ = false;
  if (scr_ != ScrHome || panel_) switchTo(ScrHome);  // out of the chat: the draft is saved
}

// The header's back button: closes what is on top first (gear menu, popups), then one level back:
// chat -> its list, a subscreen -> where it was opened from, a list/the map/Settings -> Home.
void AppUi::headerBack() {
  dirty_ = true;
  tab_focus_ = false;
  if (menu_open_) {
    menuClose();
  } else if (sos_confirm_) {  // back = cancel (SOS is only ever confirmed with Enter)
    sos_confirm_ = false;
    snprintf(note_, sizeof(note_), "SOS cancelled");
    note_ms_ = millis();
  } else if (upd_notice_) {
    updNoticeChoose(1);  // Later
  } else if (panelOn()) {
    openPanel(nullptr);
  } else if (scr_ == ScrChat) {
    goBack();
  } else if (scr_ == ScrChannels) {
    switchTo(ScrChats);  // channel management is a page under Chats
  } else if (scr_ == ScrSettings && menu_ && menu_->touchBack()) {
    // one level back inside Settings (text edit -> picker -> page -> the category home)
  } else {
    goHome();
  }
}

// Home's dashboard (12 Dec 2026): 0 MeshCore card, 1 Meshtastic card, 2 the newest message, 3 GPS, 4 SOS.
void AppUi::openHomeTile(int i) {
  dirty_ = true;
  switch (i) {
    case 0:
    case 1:  // a network card: its settings page
      if (menu_) menu_->showHome(), menu_->touchTile(i);  // tiles 0/1 = MeshCore/Meshtastic
      switchTo(ScrSettings);
      break;
    case 2: {  // the newest message: unread first, else the latest conversation
      const int n = chatsCollect();
      int best = -1;
      for (int k = 0; k < n && best < 0; ++k)
        if (chats_[k].unread && chats_[k].kind >= 0) best = k;
      for (int k = 0; k < n && best < 0; ++k)
        if (chats_[k].ts && chats_[k].kind >= 0) best = k;
      if (best >= 0) chatsOpen(best);
      else navGo(0);
      break;
    }
    case 3: switchTo(ScrMap); break;
    case 4: sosAsk(); break;
    default: break;
  }
}

// ---------------------------------------------------------------- the bottom bar (12 Dec 2026)
int AppUi::navItem() const {
  switch (scr_) {
    case ScrChats: return 0;
    case ScrContacts: return 1;
    case ScrHome: return 2;
    case ScrMap: return 3;
    case ScrSettings: return 4;
    default: return -1;
  }
}

bool AppUi::topLevel() const {
  if (panelOn() || sos_confirm_ || upd_notice_) return false;
  switch (scr_) {
    case ScrHome:
    case ScrChats:
    case ScrMap: return true;
    case ScrContacts: return !typing_;
    case ScrSettings: return menu_ && menu_->atHome();
    default: return false;
  }
}

void AppUi::navGo(int item) {
  tab_focus_ = false;
  menu_open_ = false;
  dirty_ = true;
  switch (item) {
    case 0: switchTo(ScrChats); break;
    case 1: switchTo(ScrContacts); break;
    case 2: switchTo(ScrHome); break;
    case 3: switchTo(ScrMap); break;
    case 4:
      if (menu_) menu_->showHome();
      switchTo(ScrSettings);
      break;
    default: break;
  }
}

// ---------------------------------------------------------------- the Chats list (12 Dec 2026)
// The conversations with messages (newest first, from MsgStore::recent), then the channels that have
// none yet. Each row knows how to open itself: a channel by index, a DM by contact or node.
int AppUi::chatsCollect() {
  if (!chats_) chats_ = static_cast<ChatRow*>(heap_caps_calloc(kChatRows, sizeof(ChatRow), MALLOC_CAP_SPIRAM));
  if (!chats_ || !store_) return n_chats_ = 0;
  if (!last_contacts_ms_ || millis() - last_contacts_ms_ > 5000) refreshContacts();
  static MsgStore::Recent rec[MsgStore::kMaxConvs];
  const int nr = store_->recent(rec, MsgStore::kMaxConvs);
  int n = 0;
  auto findChannel = [&](const char* conv, ChatRow& r) {
    if (node_)
      for (int i = 0; i < node_->channelCount(); ++i) {
        ChannelDetails cd;
        char id[20];
        if (!node_->channelAt(i, cd)) continue;
        McNode::channelConvId(cd.channel, id, sizeof(id));
        if (std::strcmp(id, conv) != 0) continue;
        snprintf(r.name, sizeof(r.name), "%s%s", cd.name[0] == '#' ? "" : "#", cd.name);
        r.kind = 0;
        r.idx = i;
        return;
      }
    if (scan_)
      for (int i = 0; i < scan_->mtChannelCount(); ++i)
        if (std::strcmp(scan_->mtChannel(i).conv, conv) == 0) {
          snprintf(r.name, sizeof(r.name), "%s", scan_->mtChannel(i).name);
          r.kind = 1;
          r.idx = i;
          return;
        }
  };
  for (int k = 0; k < nr && n < kChatRows; ++k) {
    ChatRow& r = chats_[n];
    r = ChatRow();
    snprintf(r.conv, sizeof(r.conv), "%s", rec[k].conv);
    snprintf(r.who, sizeof(r.who), "%s", rec[k].who);
    snprintf(r.text, sizeof(r.text), "%s", rec[k].text);
    r.ts = rec[k].ts;
    r.unread = rec[k].unread;
    r.net = rec[k].net;
    r.out = rec[k].out;
    r.kind = -1;
    const char* c = r.conv;
    if (std::strncmp(c, "mcc_", 4) == 0 || std::strncmp(c, "mtc_", 4) == 0) {
      findChannel(c, r);
    } else if (std::strncmp(c, "mcd_", 4) == 0) {
      for (int i = 0; i < n_contacts_; ++i) {
        char id[20];
        McNode::dmConvId(contacts_[i].id.pub_key, id, sizeof(id));
        if (std::strcmp(id, c) != 0) continue;
        snprintf(r.name, sizeof(r.name), "%s", contacts_[i].name);
        r.kind = 2;
        r.idx = i;
        break;
      }
    } else if (std::strncmp(c, "mtd_", 4) == 0 && mt_) {
      for (int i = 0; i < mt_->count(); ++i) {
        char id[20];
        MtNode::dmConvId(mt_->at(i).num, id, sizeof(id));
        if (std::strcmp(id, c) != 0) continue;
        mt_->nameOf(mt_->at(i).num, r.name, sizeof(r.name));
        r.kind = 3;
        r.num = mt_->at(i).num;
        break;
      }
    }
    if (r.kind < 0) snprintf(r.name, sizeof(r.name), "%s", r.who[0] ? r.who : c + 4);  // no longer known
    ++n;
  }
  // The channels without messages (so every channel can be opened from here).
  auto addChannel = [&](const char* conv, const char* name, int kind, int idx) {
    for (int k = 0; k < n; ++k)
      if (std::strcmp(chats_[k].conv, conv) == 0) return;
    if (n >= kChatRows) return;
    ChatRow& r = chats_[n++];
    r = ChatRow();
    snprintf(r.conv, sizeof(r.conv), "%s", conv);
    snprintf(r.name, sizeof(r.name), "%s", name);
    r.net = kind == 0 ? 1 : 2;
    r.kind = int8_t(kind);
    r.idx = idx;
  };
  if (node_ && (!chan_ || chan_->mcOn()))
    for (int i = 0; i < node_->channelCount(); ++i) {
      ChannelDetails cd;
      char id[20], nm[40];
      if (!node_->channelAt(i, cd)) continue;
      McNode::channelConvId(cd.channel, id, sizeof(id));
      snprintf(nm, sizeof(nm), "%s%s", cd.name[0] == '#' ? "" : "#", cd.name);
      addChannel(id, nm, 0, i);
    }
  if (scan_ && (!chan_ || chan_->mtOn()))
    for (int i = 0; i < scan_->mtChannelCount(); ++i) addChannel(scan_->mtChannel(i).conv, scan_->mtChannel(i).name, 1, i);
  n_chats_ = n;
  if (chats_sel_ >= n) chats_sel_ = n ? n - 1 : 0;
  return n;
}

void AppUi::chatsOpen(int i) {
  if (i < 0 || i >= n_chats_ || !chats_) return;
  const ChatRow& r = chats_[i];
  chats_sel_ = i;
  switch (r.kind) {
    case 0: openChannel(0, r.idx); break;
    case 1: openChannel(1, r.idx); break;
    case 2:
      if (r.idx < n_contacts_) openDm(contacts_[r.idx]);
      break;
    case 3: openMtDm(r.num); break;
    default: notify("No longer in your contacts"); break;
  }
}

// The SOS tile: the same confirmation as holding the trackball for 5 s; only Enter confirms.
void AppUi::sosAsk() {
  if (!sos_set_) {
    notify("SOS is not available");
    return;
  }
  typing_ = false;
  ov_n_ = 0;
  sos_confirm_ = true;
  sos_confirm_ms_ = millis();
  dirty_ = true;
  DLOG.println("[SOS] SOS tile tapped: waiting for confirmation (Enter)");
}

// Quick replies (the chat's row above the input): fixed texts in the UI language, and the last one is
// the own GPS position (only when the GPS has a fix). Sent only on a tap, as if typed.
bool AppUi::quickText(int i, char* out, size_t n) {
  // Your own texts (Settings > Messages > Quick reply 1-5; empty = not shown). Without a settings menu
  // (no SD card): three built-in ones in the UI language.
  static const char* const kDefaults[kQuick - 1] = {"OK", "On my way", "Where are you?", "", ""};
  if (i >= 0 && i < kQuick - 1) {
    if (menu_) {
      char key[12];
      snprintf(key, sizeof(key), "quick_%d", i + 1);
      snprintf(out, n, "%s", menu_->edited(key));
      return out[0] != 0;
    }
    char buf[64];
    snprintf(out, n, "%s", i18n::tr(kDefaults[i], buf, sizeof(buf)));  // tr returns the key itself if untranslated
    return out[0] != 0;
  }
  if (i == kQuick - 1 && menu_ && std::strcmp(menu_->edited("quick_position"), "0") == 0) return false;
  if (i == kQuick - 1 && markers_) {
    MapMarker m[1];
    if (markers_(m, 1) > 0 && m[0].kind == 0) return geo::formatLoc(out, n, m[0].lat, m[0].lon) > 0;
  }
  return false;
}

void AppUi::sendQuick(int i) {
  if (typing_ || in_len_) return;  // only with an empty field (typed text is never replaced)
  char t[64];
  if (!quickText(i, t, sizeof(t))) return;
  snprintf(in_, sizeof(in_), "%s", t);
  in_len_ = uint16_t(std::strlen(in_));
  typing_ = true;
  send();
}

void AppUi::draftSave() {
  const char* conv = store_ ? store_->openId() : "";
  if (conv[0]) {
    int slot = -1;
    for (int i = 0; i < kDrafts && slot < 0; ++i)
      if (!std::strcmp(drafts_[i].conv, conv)) slot = i;
    if (in_len_) {
      if (slot < 0)
        for (int i = 0; i < kDrafts && slot < 0; ++i)
          if (!drafts_[i].conv[0]) slot = i;
      if (slot < 0) slot = draft_next_++ % kDrafts;  // full: overwrite the oldest
      snprintf(drafts_[slot].conv, sizeof(drafts_[0].conv), "%s", conv);
      snprintf(drafts_[slot].text, sizeof(drafts_[0].text), "%s", in_);
    } else if (slot >= 0) {
      drafts_[slot].conv[0] = 0;  // the field is emptied: the draft is gone
    }
  }
  in_len_ = 0;
  in_[0] = 0;
  typing_ = false;
}

void AppUi::draftLoad() {
  const char* conv = store_ ? store_->openId() : "";
  if (in_len_ || !conv[0]) return;
  for (int i = 0; i < kDrafts; ++i)
    if (!std::strcmp(drafts_[i].conv, conv)) {
      snprintf(in_, sizeof(in_), "%s", drafts_[i].text);
      in_len_ = uint16_t(std::strlen(in_));
      typing_ = in_len_ > 0;
      drafts_[i].conv[0] = 0;
      dirty_ = true;
      return;
    }
}

void AppUi::startTyping(bool dm) {
  if (!typing_ && !in_len_) in_[0] = 0;  // a loaded draft is kept
  typing_ = true;
  dm_ = dm;
  if (dm && sel_ < n_contacts_) {
    snprintf(dm_name_, sizeof(dm_name_), "%s", contacts_[sel_].name);
    std::memcpy(dm_pub_, contacts_[sel_].id.pub_key, PUB_KEY_SIZE);
  }
  if (scr_ != ScrChat && !dm) scr_ = ScrChat;
  dirty_ = true;
}

void AppUi::send() {
  if (in_len_ == 0) {  // empty Enter cancels
    typing_ = false;
    return;
  }
  bool ok = false;
  bool drop = false;  // the text cannot be sent here: clear it anyway
  if (tgt_ == TgtMtChannel) {
    ok = mt_ && mt_->sendText(tgt_idx_, in_);
    snprintf(note_, sizeof(note_), ok ? "Sent to %.30s" : "Not sent (Allow send is off?)", tgt_name_);
    drop = !ok;
  } else if (tgt_ == TgtMtDm && (!std::strcmp(in_, "/trace") || !std::strcmp(in_, "/traceroute"))) {
    // A command in a Meshtastic DM: traceroute to the node (the result comes in the conversation).
    ok = mt_ && mt_->sendTraceroute(tgt_mt_);
    snprintf(note_, sizeof(note_), ok ? "Traceroute sent, waiting for reply" : "Traceroute not sent");
    drop = true;
  } else if (tgt_ == TgtMtDm) {
    const int r = mt_ ? mt_->sendDm(tgt_mt_, in_) : 0;
    ok = r > 0;
    if (r < 0) snprintf(note_, sizeof(note_), "Key unknown - asked for NodeInfo");
    else snprintf(note_, sizeof(note_), ok ? "DM sent to %.26s" : "DM failed (%.24s)", tgt_name_);
    drop = r == 0;
  } else if (!radio_ || !radio_->txEnabled()) {
    snprintf(note_, sizeof(note_), "\"Allow send\" is off (Settings > MeshCore)");
    drop = true;
  } else if (tgt_ == TgtMcDm) {
    ContactInfo* c = node_->lookupContactByPubKey(tgt_pub_, PUB_KEY_SIZE);
    ok = c && node_->sendDirect(*c, in_);
    snprintf(note_, sizeof(note_), ok ? "DM sent to %.26s" : "DM failed (%.24s)", tgt_name_);
  } else if (tgt_ == TgtMcChannel) {
    ok = node_->sendChannel(tgt_idx_, in_);
    snprintf(note_, sizeof(note_), ok ? "Sent to %.30s" : "Could not send", tgt_name_);
  }
  if (tgt_ == TgtMcDm || tgt_ == TgtMcChannel || tgt_ == TgtMtChannel || tgt_ == TgtMtDm)  // the field log
    DLOG.dbg("[UI] %s to %s: %s (%s)\n",
                in_[0] == '/' && tgt_ == TgtMtDm ? "command" : (tgt_ == TgtMcDm || tgt_ == TgtMtDm) ? "DM" : "channel message",
                tgt_name_, in_,
                ok ? "queued" : "ERROR");
  note_ms_ = millis();
  if (ok && share_save_ && points_) {  // "Share and save": the point gets the conversation's name
    double la, lo;
    if (geo::parseLoc(in_, la, lo)) {
      points_->add(la, lo, tgt_name_);
      share_save_ = false;
    }
  }
  if (ok || drop) {
    typing_ = false;
    in_len_ = 0;
    in_[0] = 0;
    chat_scroll_ = 0;
  }
  dirty_ = true;
}

// Axis lock and dead zone (the user's wish 15 Nov 2026: scrolling up/down must not jump
// sideways). The axis that last gave a step blocks the other for kLockMs; scattered
// side pulses are forgotten after kIdleMs without side movement, so they do not add up
// during a long scroll; a tab change requires dead zone x pulses per step.
static constexpr uint32_t kLockMs = 500, kIdleMs = 400;

void AppUi::lockAxis(uint8_t axis) {
  lock_axis_ = axis;
  lock_ms_ = millis();
  if (axis == 1) acc_y_ = 0;
  else acc_x_ = 0;
}

void AppUi::handleTrackball(const TrackballEvent& e) {
  const int pps = pulsesPerStep(set_.sensitivity);
  const uint32_t now = millis();
  int dx = set_.invert_x ? -e.dx : e.dx;
  int dy = set_.invert_y ? -e.dy : e.dy;
  const bool locked = lock_axis_ && now - lock_ms_ < kLockMs;
  if (locked && lock_axis_ == 2) dx = 0;  // vertical movement in progress
  if (locked && lock_axis_ == 1) dy = 0;  // horizontal movement in progress
  if (dx) {
    if (now - last_x_ms_ > kIdleMs) acc_x_ = 0;
    last_x_ms_ = now;
  }
  acc_x_ += dx;
  acc_y_ += dy;
  if (e.dx || e.dy || e.click) tb_nav_ = true;  // the lists show the selection bar again
  if (upd_notice_ && !sos_confirm_) {  // popup about new firmware: up/down selects, click runs
    while (acc_y_ >= pps || acc_y_ <= -pps) {
      const int step = acc_y_ > 0 ? 1 : -1;
      acc_y_ -= step * pps;
      upd_sel_ = step > 0 ? 1 : 0;
      lockAxis(2);
    }
    acc_x_ = 0;
    if (e.click) updNoticeChoose(upd_sel_);
    dirty_ = true;
    return;
  }
  if (menu_open_) {  // gear menu: up/down selects, click runs, sideways closes
    while (acc_y_ >= pps || acc_y_ <= -pps) {
      const int step = acc_y_ > 0 ? 1 : -1;
      acc_y_ -= step * pps;
      menu_sel_ = (menu_sel_ + step + menu_n_) % (menu_n_ ? menu_n_ : 1);
      lockAxis(2);
    }
    if (acc_x_ >= pps * set_.deadzone || acc_x_ <= -pps * set_.deadzone) {
      acc_x_ = 0;
      menuClose();
    }
    if (e.click) menuRun();
    dirty_ = true;
    return;
  }
  if (emo_open_ && typing_) {  // the emoji picker: the trackball moves, click inserts
    const int n = emojiCount();
    while (acc_x_ >= pps || acc_x_ <= -pps) {
      const int step = acc_x_ > 0 ? 1 : -1;
      acc_x_ -= step * pps;
      emo_sel_ += step;
      lockAxis(1);
    }
    while (acc_y_ >= pps || acc_y_ <= -pps) {
      const int step = acc_y_ > 0 ? 1 : -1;
      acc_y_ -= step * pps;
      emo_sel_ += step * kEmoCols;
      lockAxis(2);
    }
    if (emo_sel_ < 0) emo_sel_ = 0;
    if (emo_sel_ >= n) emo_sel_ = n - 1;
    if (e.click) emojiInsert(emo_sel_);
    dirty_ = true;
    return;
  }
  if (overlayOn()) {
    while (acc_x_ >= pps || acc_x_ <= -pps) {
      const int step = acc_x_ > 0 ? 1 : -1;
      acc_x_ -= step * pps;
      const int lo = ov_alt_ ? 0 : -1;  // -1 = the base key (not for Alt symbols)
      int s = ov_sel_ + step;
      if (s < lo) s = ov_n_ - 1;
      if (s >= ov_n_) s = lo;
      applyVariant(s);
      lockAxis(1);
    }
  }
  if (panelOn()) {  // subscreen: a left jerk closes
    if (panel_->wantsX()) {
      while (acc_x_ >= pps || acc_x_ <= -pps) {
        const int step = acc_x_ > 0 ? 1 : -1;
        acc_x_ -= step * pps;
        panel_->stepX(step);
        dirty_ = true;
        lockAxis(1);
      }
    }
    const int dzp = set_.deadzone < 1 ? 1 : set_.deadzone;
    if (acc_x_ <= -dzp * pps) {
      acc_x_ = 0;
      lockAxis(1);
      openPanel(nullptr);
      return;
    }
    if (acc_x_ >= dzp * pps) acc_x_ = 0;  // right does nothing in a panel
    while (acc_y_ >= pps || acc_y_ <= -pps) {
      const int step = acc_y_ > 0 ? 1 : -1;
      acc_y_ -= step * pps;
      lockAxis(2);
      panel_->stepY(step);
      dirty_ = true;
    }
    if (e.click) {
      panel_->click();
      if (panel_ && panel_->wantsClose()) openPanel(nullptr);
      dirty_ = true;
    }
    return;
  }
  if ((scr_ == ScrHome || scr_ == ScrChats) && !tab_focus_ && !panelOn()) {
    // Home: the trackball moves through the dashboard's items; Chats: through the conversations.
    // Up from the first = the bottom bar's layer (left/right changes the screen).
    int& sel = scr_ == ScrHome ? home_sel_ : chats_sel_;
    const int n = scr_ == ScrHome ? kHomeTiles : chatsCollect();
    const int dzh = set_.deadzone < 1 ? 1 : set_.deadzone;
    int step = 0;
    if (acc_x_ >= dzh * pps || acc_x_ <= -dzh * pps) {
      step = acc_x_ > 0 ? 1 : -1;
      acc_x_ = 0;
      lockAxis(1);
    }
    while (acc_y_ >= pps || acc_y_ <= -pps) {
      step += acc_y_ > 0 ? 1 : -1;
      acc_y_ -= (acc_y_ > 0 ? 1 : -1) * pps;
      lockAxis(2);
    }
    if (step) {
      if (step < 0 && sel <= 0) tab_focus_ = true;
      sel += step;
      if (sel >= n) sel = n ? n - 1 : 0;
      if (sel < 0) sel = 0;
      dirty_ = true;
    }
    if (e.click && !tab_focus_) {
      if (scr_ == ScrHome) openHomeTile(home_sel_);
      else chatsOpen(chats_sel_);
    }
    return;
  }
  // In the menu left/right is used to change a value or to choose Save/Cancel.
  if (scr_ == ScrSettings && menu_ && menu_->wantsX()) {
    while (acc_x_ >= pps || acc_x_ <= -pps) {
      const int step = acc_x_ > 0 ? 1 : -1;
      acc_x_ -= step * pps;
      menu_->stepX(step);
      dirty_ = true;
      lockAxis(1);
    }
  }
  if (scr_ == ScrChannels && chan_ && chan_->wantsX()) {  // filteret Alle/MC/MT
    while (acc_x_ >= pps || acc_x_ <= -pps) {
      const int step = acc_x_ > 0 ? 1 : -1;
      acc_x_ -= step * pps;
      chan_->stepX(step);
      dirty_ = true;
      lockAxis(1);
    }
  }
  // The map: the trackball pans in both axes (no dead zone/axis lock), click centers on own
  // position. From the tab bar down/click goes into the map as in the other tabs.
  if (scr_ == ScrMap && map_ && !tab_focus_) {
    const int ms = set_.map_sensitivity < 1 ? 1 : (set_.map_sensitivity > 10 ? 10 : set_.map_sensitivity);
    const int kPxPerStep = 4 * ms + 4;  // standard 5 = 24 px
    const int sx = acc_x_ / pps, sy = acc_y_ / pps;
    if (sx || sy) {
      acc_x_ -= sx * pps;
      acc_y_ -= sy * pps;
      map_follow_ = false;  // you have moved the map yourself
      map_->panPx(sx * kPxPerStep, sy * kPxPerStep);
      dirty_ = true;
    }
    if (e.click) {
      map_follow_ = true;
      mapCenterSelf();
    }
    return;
  }
  // Sideways requires a clear jerk (dead zone x pulses per step). Three layers (22 Nov 2026):
  // the tab bar (left/right = tab), the list (left = the tab bar, right = in) and the chat
  // (left = back to the list; typed text is kept as a draft).
  const int dz = set_.deadzone < 1 ? 1 : set_.deadzone;
  if (acc_x_ >= dz * pps || acc_x_ <= -dz * pps) {
    const int dir = acc_x_ > 0 ? 1 : -1;
    lockAxis(1);
    acc_x_ = 0;
    if (tab_focus_) {  // the bottom bar's layer: left/right = the next screen in the bar
      const int cur = navItem() < 0 ? 2 : navItem();
      const int nx = cur + dir;
      if (nx >= 0 && nx < kNavItems) navGo(nx);
      tab_focus_ = true;
    } else if (scr_ == ScrChat) {
      if (dir < 0) goBack();
    } else if (scr_ == ScrChannels && chan_ && chan_->inputActive()) {
      // a name/key for a new channel is being typed: sideways does nothing
    } else if (dir < 0) {
      // Left in a list does not jump up to the tab bar by itself (wish 22 Nov 2026: you scroll
      // up there yourself). In Settings left folds the open group.
      if (scr_ == ScrSettings && menu_) menu_->collapse();
    } else if (scr_ == ScrContacts) {
      if (contactRows() > 0) openContact(sel_);
    } else if (scr_ == ScrChannels && chan_) {
      if (!chan_->atTop()) chan_->click();  // on the filter: only click/Enter
    } else if (scr_ == ScrSettings && menu_) {
      menu_->click();
    }
    dirty_ = true;
  }
  while (acc_y_ >= pps || acc_y_ <= -pps) {
    const int step = acc_y_ > 0 ? 1 : -1;
    acc_y_ -= step * pps;
    lockAxis(2);  // vertical step: side movement is blocked for a moment
    if (tab_focus_) {
      if (step > 0) tab_focus_ = false;  // down: into the list
    } else if (scr_ == ScrSettings && menu_) {
      if (step < 0 && menu_->atTop()) tab_focus_ = true;  // up above the top row
      else menu_->stepY(step);
    } else if (scr_ == ScrChannels && chan_) {
      if (step < 0 && chan_->atTop()) tab_focus_ = true;
      else chan_->stepY(step);
    } else if (scr_ == ScrChat) {
      chat_scroll_ -= step;  // down = newer
      if (chat_scroll_ < 0) chat_scroll_ = 0;
    } else if (scr_ == ScrContacts && !typing_) {
      if (step < 0 && sel_ <= 0) tab_focus_ = true;
      sel_ += step;
      if (sel_ < 0) sel_ = 0;
      if (sel_ >= contactRows()) sel_ = contactRows() ? contactRows() - 1 : 0;
    }
    dirty_ = true;
  }
  if (e.click && tab_focus_) {  // a click in the tab bar: into the list
    tab_focus_ = false;
    dirty_ = true;
    return;
  }
  if (e.click) {
    if (overlayOn() && ov_sel_ >= 0) ov_n_ = 0;  // confirm the selected character
    else if (scr_ == ScrSettings && menu_) ov_n_ = 0, menu_->click();
    else if (scr_ == ScrChannels && chan_) ov_n_ = 0, chan_->click();
    else if (typing_ && in_len_) send();
    else if (scr_ == ScrContacts && contactRows() > 0) openContact(sel_);
    else if (scr_ == ScrChat) {
      // The first click jumps to the newest messages; if you are there, a click opens the gear menu
      // (the channel's or the DM partner's), so it can also be used without touch.
      if (chat_scroll_ == 0 && gearAllowed()) openTitleMenu();
      chat_scroll_ = 0;
    }
    dirty_ = true;
  }
}

void AppUi::refreshContacts() {
  if (!contacts_ || !node_) return;
  n_contacts_ = node_->contactsSnapshot(contacts_, kMaxContacts);
  if (sel_ >= contactRows()) sel_ = contactRows() ? contactRows() - 1 : 0;
  last_contacts_ms_ = millis();
}

// Everything is drawn with LVGL (phase 4). The tabs have their own design; subscreens, Status and
// the SOS confirmation describe themselves as a PanelView, which lvDrawPanel draws.
void AppUi::draw(bool force) {
  if (splash_until_) {  // the boot logo must stay for at least 5 s (the user's wish)
    if (int32_t(millis() - splash_until_) < 0) return;
    DLOG.dbg("[UI] boot logo removed after %lu ms uptime\n", (unsigned long)millis());
    splash_until_ = 0;
    force = true;
  }
  if (!lvport::begin(d_)) return;
  const uint32_t t_draw = micros();
  last_draw_ms_ = millis();
  dirty_ = false;
  // Subscreen, Status or SOS confirmation: the data model is drawn by lvDrawPanel.
  lv_panel_ = sos_confirm_ || upd_notice_ || scr_ == ScrStatus || panelOn();
  if (sos_confirm_) sosConfirmView(pview_);
  else if (upd_notice_) updNoticeView(pview_);
  else if (panelOn()) panel_->view(pview_, kPanelRows);  // also a panel over the map
  else if (scr_ == ScrStatus) status_panel_.view(pview_, kPanelRows);
  lvDrawChat(force);  // (Home is a main screen in the same LVGL screen since 12 Dec 2026)
  lvport::handle();
  const uint32_t us = micros() - t_draw;
  if (us > max_draw_us_) max_draw_us_ = us;
}

void AppUi::takeUiStats(uint32_t& draw_us, uint32_t& lv_us, const char*& screen) {
  draw_us = max_draw_us_;
  lv_us = max_lv_us_;
  max_draw_us_ = max_lv_us_ = 0;
  static const char* names[ScrCount] = {"Status", "Chat", "Channel", "Contact", "Map", "Settings", "Home", "Chats"};  // as Screen
  screen = sos_confirm_ ? "SOS confirmation" : (panel_ ? panel_->title() : names[scr_]);
}

// SOS: the click held for 5 s (also with the screen off) -> confirmation screen.
static constexpr uint32_t kSosHoldMs = 5000;

void AppUi::sosHold(bool down) {
  if (!sos_set_) return;
  const uint32_t now = millis();
  if (!down) {
    hold_ms_ = 0;
    hold_fired_ = false;
    return;
  }
  if (!hold_ms_) hold_ms_ = now ? now : 1;
  if (!hold_fired_ && now - hold_ms_ >= kSosHoldMs) {
    hold_fired_ = true;
    typing_ = false;
    ov_n_ = 0;
    sos_confirm_ = true;
    sos_confirm_ms_ = now;
    screenWake("SOS");
    dirty_ = true;
    DLOG.println("[SOS] trackball held for 5 s: waiting for confirmation (Enter)");
  }
}

// The SOS confirmation in the same model as the subscreens (red bar, explanation, 112 warning).
void AppUi::showUpdateNotice(const char* ver, UpdateOpenFn open) {
  if (!ver || !ver[0] || !std::strcmp(ver, upd_ver_)) return;  // same version: only once
  snprintf(upd_ver_, sizeof(upd_ver_), "%s", ver);
  upd_open_ = open;
  upd_sel_ = 0;
  upd_notice_ = true;
  dirty_ = true;
}

void AppUi::updNoticeChoose(int sel) {
  upd_notice_ = false;
  dirty_ = true;
  if (sel == 0 && upd_open_) upd_open_();
}

void AppUi::updNoticeView(PanelView& v) {
  v.clear();
  snprintf(v.title, sizeof(v.title), "New firmware");
  snprintf(v.status, sizeof(v.status), "DualMesh %s is available on GitHub", upd_ver_);
  v.status_fg = color::Green;
  snprintf(v.status2, sizeof(v.status2), "You have %s", DM_FW_VERSION);
  PanelRow* a = v.add(PanelRow::Item, color::Green, "Update now");
  if (a) a->sel = upd_sel_ == 0;
  PanelRow* b = v.add(PanelRow::Item, color::White, "Later");
  if (b) b->sel = upd_sel_ == 1;
  snprintf(v.hint, sizeof(v.hint), "Click: choose   Backspace: later");
}

void AppUi::sosConfirmView(PanelView& v) {
  const bool on = sos_active_ && sos_active_();
  v.clear();
  snprintf(v.title, sizeof(v.title), "SOS");
  if (on) {
    v.add(PanelRow::Header, color::Red, "STOP SOS?");
    v.add(PanelRow::Info, color::White, "SOS is now sent every 5 minutes.");
    v.add(PanelRow::Blank, color::Gray, "");
    v.add(PanelRow::Info, color::Yellow, "Enter = stop SOS");
    v.add(PanelRow::Info, color::Gray, "Other key = continue SOS");
  } else {
    v.add(PanelRow::Header, color::Red, "SEND SOS?");
    v.add(PanelRow::Info, color::White, "Sends SOS with your position on MeshCore");
    v.add(PanelRow::Info, color::White, "Public and Meshtastic's primary channel");
    v.add(PanelRow::Info, color::White, "every 5 min until you stop it (hold the");
    v.add(PanelRow::Info, color::White, "trackball 5 s again). Position is sent");
    v.add(PanelRow::Info, color::White, "even if sharing is turned off.");
    snprintf(v.hint, sizeof(v.hint), "Enter = SEND SOS     Other key = cancel");
  }
  snprintf(v.note, sizeof(v.note), "Not a replacement for 112/911: call them!");
  v.note_fg = color::Salmon;
}

// The message's time (unix, 0 = unknown). Messages received before the clock was set
// (ts = 0) are computed back from the uptime if they are from this boot.
uint32_t chatMsgTs(const Msg& m, uint32_t now_ts) {
  if (m.ts) return m.ts;
  if (now_ts && m.rx_ms) return now_ts - (millis() - m.rx_ms) / 1000;
  return 0;
}

// Day as a number (year * 1000 + day of the year, local time); 0 = unknown.
int chatDayKey(uint32_t ts) {
  if (!ts) return 0;
  const time_t t = ts;
  struct tm tm;
  localtime_r(&t, &tm);
  return (tm.tm_year + 1900) * 1000 + tm.tm_yday;
}

// Date line: "Today, 15 November", "Yesterday, 14 November", "Saturday 8 November"
// (with the year if it is not this year), or "Unknown date".
void chatDayText(uint32_t ts, uint32_t now_ts, char* out, size_t n) {
  static const char* kDays[] = {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};
  static const char* kMonths[] = {"January", "February", "March", "April", "May", "June", "July",
                                  "August", "September", "October", "November", "December"};
  if (!ts) {
    snprintf(out, n, "Unknown date");
    return;
  }
  const time_t t = ts;
  struct tm tm;
  localtime_r(&t, &tm);
  const int d = chatDayKey(ts), today = chatDayKey(now_ts);
  const int yesterday = now_ts ? chatDayKey(now_ts - 86400) : -1;
  if (now_ts && d == today)
    snprintf(out, n, "Today, %d %s", tm.tm_mday, kMonths[tm.tm_mon]);
  else if (now_ts && d == yesterday)
    snprintf(out, n, "Yesterday, %d %s", tm.tm_mday, kMonths[tm.tm_mon]);
  else if (now_ts && d / 1000 == today / 1000)
    snprintf(out, n, "%s %d. %s", kDays[tm.tm_wday], tm.tm_mday, kMonths[tm.tm_mon]);
  else
    snprintf(out, n, "%s %d. %s %d", kDays[tm.tm_wday], tm.tm_mday, kMonths[tm.tm_mon], tm.tm_year + 1900);
}

// ---- Tandhjulsmenuer ------------------------------------------------------------------

bool AppUi::gearAllowed() const {
  // A short message no longer hides the gear: it has its own line below the header (11 Dec 2026).
  return scr_ == ScrChat && tgt_ != TgtNone && store_ && store_->openId()[0];
}

void AppUi::menuAdd(const char* label, MenuAct a) {
  if (menu_n_ >= kMenuMax) return;
  snprintf(menu_items_[menu_n_].label, sizeof(menu_items_[0].label), "%s", label);
  menu_items_[menu_n_].act = a;
  ++menu_n_;
}

// The sender's menu. in_channel: the name comes from a bubble in a channel; otherwise it is the DM's peer.
void AppUi::openUserMenu(const char* name, bool in_channel) {
  menu_n_ = menu_sel_ = 0;
  menu_info_[0] = 0;
  menu_mt_ = 0;
  menu_mc_ok_ = false;
  menu_in_dm_ = !in_channel;
  snprintf(menu_name_, sizeof(menu_name_), "%s", name ? name : "");
  const char* conv = store_ ? store_->openId() : "";
  if (in_channel) {
    menu_net_ = std::strncmp(conv, "mtc_", 4) == 0 ? 2 : 1;
    if (menu_net_ == 2 && mt_) {  // Meshtastic: the node from the name (or "!xxxxxxxx")
      if (menu_name_[0] == '!' && std::strlen(menu_name_) == 9) menu_mt_ = uint32_t(std::strtoul(menu_name_ + 1, nullptr, 16));
      for (int i = 0; !menu_mt_ && i < mt_->count(); ++i) {
        const MtNodeEntry& e = mt_->at(i);
        if (!std::strcmp(e.long_name, menu_name_) || !std::strcmp(e.short_name, menu_name_)) menu_mt_ = e.num;
      }
    } else if (menu_net_ == 1) {  // MeshCore: the contact from the name
      refreshContacts();
      for (int i = 0; i < n_contacts_; ++i)
        if (!std::strcmp(contacts_[i].name, menu_name_)) {
          std::memcpy(menu_mc_pub_, contacts_[i].id.pub_key, PUB_KEY_SIZE);
          menu_mc_ok_ = true;
          break;
        }
    }
  } else if (tgt_ == TgtMtDm) {
    menu_net_ = 2;
    menu_mt_ = tgt_mt_;
  } else if (tgt_ == TgtMcDm) {
    menu_net_ = 1;
    std::memcpy(menu_mc_pub_, tgt_pub_, PUB_KEY_SIZE);
    menu_mc_ok_ = true;
  } else {
    return;
  }
  snprintf(menu_title_, sizeof(menu_title_), LV_SYMBOL_SETTINGS " %.30s", menu_name_);
  if (in_channel) {
    char t[44];
    snprintf(t, sizeof(t), "Mention @%.30s", menu_name_);
    menuAdd(t, MaMention);
    if (menu_mt_ || menu_mc_ok_) menuAdd("Write DM", MaDm);
  }
  if (menu_net_ == 2 && menu_mt_ && mt_) {
    menuAdd("Traceroute", MaTrace);
    menuAdd("Request position", MaReqPos);
    menuAdd("Request telemetry", MaReqTelem);
    menuAdd("Request NodeInfo (name, key)", MaReqNode);
  }
  if (!in_channel) {
    menuAdd("Share my position", MaLocMyPos);
    if (test_.toggle && test_.priv && test_.priv(conv))
      menuAdd(test_.on && test_.on(conv) ? "Test message: turn off" : "Test message: turn on", MaTest);
    menuAdd("Clear conversation", MaClear);
  }
  menu_open_ = menu_n_ > 0;
  dirty_ = true;
}

// Kanalens menu (tandhjulet foran kanalnavnet).
void AppUi::openChanMenu() {
  if (tgt_ != TgtMcChannel && tgt_ != TgtMtChannel) return;
  menu_n_ = menu_sel_ = 0;
  menu_info_[0] = 0;
  menu_in_dm_ = false;
  menu_net_ = tgt_ == TgtMtChannel ? 2 : 1;
  snprintf(menu_title_, sizeof(menu_title_), LV_SYMBOL_SETTINGS " %.30s", tgt_name_);
  const char* conv = store_ ? store_->openId() : "";
  menuAdd("Show key (to share the channel)", MaKey);
  menuAdd("Share my position", MaLocMyPos);
  if (test_.toggle && test_.priv && test_.priv(conv))
    menuAdd(test_.on && test_.on(conv) ? "Test message: turn off" : "Test message: turn on", MaTest);
  menuAdd("Clear chat", MaClear);
  menu_open_ = true;
  dirty_ = true;
}

void AppUi::openTitleMenu() {
  if (tgt_ == TgtMcChannel || tgt_ == TgtMtChannel) openChanMenu();
  else openUserMenu(tgt_name_, false);
}

void AppUi::menuRun() {
  if (!menu_open_ || menu_sel_ < 0 || menu_sel_ >= menu_n_) return;
  const MenuAct a = menu_items_[menu_sel_].act;
  const char* conv = store_ ? store_->openId() : "";
  note_ms_ = millis();
  switch (a) {
    case MaMention:
      menuClose();
      mentionInsert(menu_name_);
      return;
    case MaDm:
      menuClose();
      if (menu_net_ == 2 && menu_mt_) {
        openMtDm(menu_mt_);
      } else if (menu_mc_ok_ && node_) {
        ContactInfo* c = node_->lookupContactByPubKey(menu_mc_pub_, PUB_KEY_SIZE);
        if (c) openDm(*c);
      }
      return;
    case MaTrace:
    case MaReqPos:
    case MaReqTelem:
    case MaReqNode: {
      menuClose();
      if (!mt_ || !menu_mt_) return;
      bool ok;
      const char* what;
      if (a == MaTrace) {
        ok = mt_->sendTraceroute(menu_mt_);
        what = "Traceroute";
      } else {
        const uint32_t port = a == MaReqPos ? 3 : a == MaReqTelem ? 67 : 4;
        ok = mt_->requestInfo(menu_mt_, port);
        what = a == MaReqPos ? "Position" : a == MaReqTelem ? "Telemetry" : "NodeInfo";
      }
      if (!menu_in_dm_) openMtDm(menu_mt_);  // the answer is in the DM
      snprintf(note_, sizeof(note_), ok ? "%s: requested, the reply appears here" : "%s: not sent", what);
      note_ms_ = millis();
      return;
    }
    case MaTest: {
      menuClose();
      const int r = test_.toggle ? test_.toggle(conv) : -1;
      snprintf(note_, sizeof(note_), r > 0 ? "Test message turned on here" : r == 0 ? "Test message turned off"
                                                                               : "Test message: DM/private channel only");
      return;
    }
    case MaKey: {
      if (tgt_ == TgtMcChannel && node_) {
        ChannelDetails d;
        if (node_->channelAt(tgt_idx_, d)) {
          bool long_key = false;
          for (int i = 16; i < 32; ++i) long_key |= d.channel.secret[i] != 0;
          char hex[65];
          const int nb = long_key ? 32 : 16;
          for (int i = 0; i < nb; ++i) snprintf(hex + 2 * i, 3, "%02x", d.channel.secret[i]);
          snprintf(menu_info_, sizeof(menu_info_), "Key (hex): %s", hex);
        }
      } else if (tgt_ == TgtMtChannel && scan_ && tgt_idx_ < scan_->mtChannelCount()) {
        snprintf(menu_info_, sizeof(menu_info_), "PSK (base64): %s", scan_->mtChannel(tgt_idx_).psk_b64);
      }
      dirty_ = true;
      return;  // the menu stays open, so the key can be read
    }
    case MaClear:
      snprintf(menu_items_[menu_sel_].label, sizeof(menu_items_[0].label), "Confirm: clear (cannot be undone)");
      menu_items_[menu_sel_].act = MaClearYes;
      dirty_ = true;
      return;
    case MaClearYes:
      menuClose();
      if (store_) store_->clear(conv);
      chat_scroll_ = 0;
      snprintf(note_, sizeof(note_), "Conversation cleared");
      return;
    case MaLocShare:
    case MaLocShareSave:
      // Choose the conversation in Channel/Contact; the text is put in the input when Chat opens.
      menuClose();
      share_pending_ = true;
      share_save_ = a == MaLocShareSave;
      switchTo(ScrChannels);
      snprintf(note_, sizeof(note_), "Choose a channel or contact to share in");
      note_ms_ = millis();
      return;
    case MaLocSave:
      menuClose();
      if (points_) points_->add(share_lat_, share_lon_, "Saved");
      snprintf(note_, sizeof(note_), "Saved on map");
      return;
    case MaLocRemove: {
      menuClose();
      const int p = pointNearCenter();
      if (p >= 0 && points_) points_->remove(p);
      snprintf(note_, sizeof(note_), "Point removed");
      return;
    }
    case MaLocClearAll:  // two clicks, like "Clear the conversation"
      snprintf(menu_items_[menu_sel_].label, sizeof(menu_items_[0].label), "Confirm: clear all points");
      menu_items_[menu_sel_].act = MaLocClearAllYes;
      dirty_ = true;
      return;
    case MaLocClearAllYes:
      menuClose();
      if (points_) points_->clear();
      snprintf(note_, sizeof(note_), "All saved points cleared");
      return;
    case MaTrackStart:
      menuClose();
      if (track_ && track_->start()) snprintf(note_, sizeof(note_), "Recording track");
      else snprintf(note_, sizeof(note_), "Tracks need an SD card");
      return;
    case MaTrackStop:
      menuClose();
      if (track_) track_->stop();
      snprintf(note_, sizeof(note_), "Track saved (see Saved tracks)");
      return;
    case MaTrackHide:
      menuClose();
      if (track_) track_->hide();
      return;
    case MaTrackList:  // the list opens over the map; when it closes, you are back on the map
      menuClose();
      if (tracks_panel_) openPanel(tracks_panel_);
      return;
    case MaCaches:
      menuClose();
      if (caches_panel_) openPanel(caches_panel_);
      return;
    case MaMaps:
      menuClose();
      if (maps_panel_) openPanel(maps_panel_);
      return;
    case MaWaypoint: {  // the crosshair's point as a Meshtastic waypoint (name: a saved point here, otherwise the time)
      menuClose();
      if (!mt_) return;
      char name[32];
      const int p = pointNearCenter();
      if (p >= 0 && points_) {
        snprintf(name, sizeof(name), "%.30s", points_->at(p).label);
      } else {
        char hm[8];
        wallclock::formatHm(wallclock::now(), hm, sizeof(hm));
        snprintf(name, sizeof(name), "DualMesh %s", hm);
      }
      uint32_t id = 0;
      const bool ok = mt_->sendWaypoint(mt_->dataChannelIndex(), share_lat_, share_lon_, name, "", id);
      if (ok && points_) points_->upsertWaypoint(id, share_lat_, share_lon_, name);
      snprintf(note_, sizeof(note_), ok ? "Waypoint sent: %.30s" : "Waypoint not sent", name);
      return;
    }
    case MaLocMyPos: {  // the chat's menu: own GPS position in the input
      menuClose();
      MapMarker m[1];
      if (!markers_ || markers_(m, 1) < 1 || m[0].kind != 0) {
        snprintf(note_, sizeof(note_), "No GPS position yet");
        return;
      }
      share_lat_ = m[0].lat;
      share_lon_ = m[0].lon;
      share_pending_ = true;
      share_save_ = false;
      return;
    }
    case MaLocView:
      menuClose();
      showOnMap(loc_lat_, loc_lon_);
      return;
    case MaLocKeep: {
      menuClose();
      const char* t = store_ && store_->openTitle()[0] ? store_->openTitle() : tgt_name_;
      if (!std::strncmp(t, "DM ", 3)) t += 3;
      if (points_) points_->add(loc_lat_, loc_lon_, t);
      snprintf(note_, sizeof(note_), "Saved on map (%.24s)", t);
      return;
    }
  }
}

}  // namespace dm
