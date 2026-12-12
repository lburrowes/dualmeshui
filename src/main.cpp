// SPDX-License-Identifier: MIT
// DualMesh – firmware for the LilyGo T-Deck Plus: MeshCore and Meshtastic with one SX1262 radio.
// setup() starts the hardware, the radio task with the scheduler and the networks; loop() runs the
// UI, MeshCore, Meshtastic, BLE, WiFi, MQTT and the serial monitor, and writes statistics every 10 s.
// The log goes to USB and to the SD card.
// Keys in the serial monitor:  s = statistics now,  p = plan,  h = help (all keys)
#include <Arduino.h>
#include <new>

#include "storage/sd_log.h"
#include "driver/spi_master.h"
#include "esp_heap_caps.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "nvs.h"
#include "hal/gps.h"
#include "hal/sx1262_hal.h"
#include "net/channel_scan.h"
#include "net/meshcore_node.h"
#include "net/meshcore_radio.h"
#include "net/ble_serial.h"
#include "net/mc_companion.h"
#include "net/mt_ble.h"
#include "net/mt_phone.h"
#include "net/mt_node.h"
#include "net/mt_tx.h"
#include "net/mqtt_bridge.h"
#include "net/wifi_mgr.h"
#include "presets_meshcore.h"
#include "presets_meshtastic.h"
#include "soc/usb_serial_jtag_struct.h"
#include "radio_scheduler.h"
#include "storage/sd_crypt.h"
#include "storage/sd_store.h"
#include "ui/app_ui.h"
#include "ui/input.h"
#include "ui/keymap.h"
#include "ui/channels_ui.h"
#include "ui/settings_ui.h"
#include "ui/status_display.h"
#include "ui/ble_ui.h"
#include "ui/crypto_ui.h"
#include "ui/colors_ui.h"
#include "ui/contact_colors.h"
#include "ui/nvs_ui.h"
#include "ui/perms_ui.h"
#include "ui/reset_ui.h"
#include "ui/profile_ui.h"
#include "ui/gps_ui.h"
#include "ui/mqtt_ui.h"
#include "ui/about_ui.h"
#include "ui/report_ui.h"
#include "diag/crash_info.h"
#include "ui/wifi_ui.h"
#include "storage/sd_fastwrite.h"
#include "storage/usb_disk.h"
#include "map/map_view.h"
#include "ui/lang.h"
#include "ui/tracks_ui.h"
#include "ui/caches_ui.h"
#include "ui/maps_ui.h"
#include "ui/downloads_ui.h"
#include "ui/ota_ui.h"
#include "net/dl.h"
#include "esp_ota_ops.h"
#include <WiFi.h>
#include "net/okapi.h"
#include "net/tls_gate.h"
#include "ui/logo/dualmesh_logo_tdeck.h"  // only here (static const data)
#include "util/appendf.h"
#include "util/wall_clock.h"

using namespace dm;

namespace pin {
constexpr int POWER_ON = 10;  // powers the peripherals (radio, screen, keyboard)
constexpr int TFT_CS = 12;    // the screen and SD share the SPI bus with the radio:
constexpr int SD_CS = 39;     // their CS must be held high
constexpr int RADIO_CS = 9;   // also the radio's, until its driver takes over
constexpr int SCK = 40, MISO = 38, MOSI = 41;
}  // namespace pin

static SdStore g_store;

// MeshCore (phase 2): radio adapter over the scheduler and the MeshCore client itself.
static McRadio g_mc_radio;
static ArduinoMillis g_mc_ms;
static EspRng g_mc_rng;
static VolatileRTCClock g_mc_rtc;
static StaticPoolPacketManager g_mc_pool(16);
static SimpleMeshTables g_mc_tables;
// McNode (with 350 contacts, about 80 KB) is in PSRAM, so there is internal RAM for
// WiFi and Bluetooth. PSRAM is ready before global constructors run.
static McNode& g_mc_node = *new (heap_caps_malloc(sizeof(McNode), MALLOC_CAP_SPIRAM))
    McNode(g_mc_radio, g_mc_ms, g_mc_rng, g_mc_rtc, g_mc_pool, g_mc_tables);
static bool g_mc_started = false;
static MsgStore g_msgs;   // messages for the UI (PSRAM)
static Keyboard g_kb;
static Trackball g_tb;
static AppUi g_ui;
static KeyMap g_km;      // special characters per key (keyboard layouts)
static Touch g_touch;
static SettingsUi g_menu;  // the "Settings" tab
static ChannelScan g_chan_scan;  // our Meshtastic channels
static dm::MtNode g_mt_node;     // Meshtastic: decoding and node database (phase 3)
static ChannelsUi g_chan_ui;     // the "Channel" tab
static uint32_t g_restart_at = 0;  // restart after Save of radio settings
static bool g_restart_launcher = false;  // the restart must end in the launcher (deep sleep)
static BleSerial g_ble;           // Bluetooth for the MeshCore app
static McCompanion g_companion;   // MeshCores companion-protokol over BLE
static dm::MtBle g_mt_ble;         // Bluetooth for the Meshtastic app
static dm::MtPhone g_mt_phone;     // Meshtastics telefon-API
static bool g_mt_app = false;      // Bluetooth is used by the Meshtastic app
static BleUi g_ble_ui;
static ProfileUi g_profile_ui;    // export/import of the profile
static ColorsUi g_colors_ui;      // kontaktfarver
static NvsUi g_nvs_ui;
static ResetUi g_reset_ui;
static PermsUi g_perms_ui;        // telemetry permissions per contact
static CryptoUi g_crypto_ui;      // SD encryption / unlocking
static WifiMgr g_wifi;
static dm::MqttBridge g_mqtt;
static dm::MqttUi g_mqtt_ui;
static dm::AboutUi g_about_ui;
static dm::ReportUi g_report_ui;  // Indst. > System > Fejlrapport
static WifiUi g_wifi_ui;
static Gps g_gps;
static GpsUi g_gps_ui;
static dm::MapView g_map;  // kortet (fase 7)
static dm::MapPoints g_map_points;  // shared locations on the map
static dm::TrackLog g_track;        // spor (optagelse + vist spor)
static dm::TracksUi g_tracks_ui;    // kortets menu > Gemte spor
static dm::Caches g_caches;         // geocaches from /dualmesh/caches/*.gpx
static dm::CachesUi g_caches_ui;    // kortets menu > Geocaches
static dm::MapsUi g_maps_ui;        // kortets menu > Kortpakker
// Download from GitHub (Settings): keyboard layouts, languages, map packs and firmware updates.
static dm::DownloadsUi g_dl_kbd, g_dl_lang, g_dl_maps;
static dm::OtaUi g_ota_ui;
static int g_dl_test = 0;  // monitor G: 1 = katalog, 2 = version.txt
// Meshtastic sending: loop -> queue -> radio task.
struct MtTxFrame {
  uint8_t len;
  uint8_t data[255];
};
static QueueHandle_t g_mt_txq = nullptr;
static TaskHandle_t g_radio_task = nullptr;
static constexpr uint32_t kMtTxNotifyBit = 0x20000000u;
static volatile int g_mt_profile = -1;
static uint32_t g_mc_freq_hz = 0, g_mt_freq_hz = 0;  // for the noise floor (Sx1262Hal::noiseFloorDbm)
// Networks turned on/off in Settings (meshcore_enabled / meshtastic_enabled; at least one; restart).
static bool g_mc_on = true, g_mt_on = true;
static volatile uint32_t g_mt_tx_done = 0;
// SOS (the user's wish 15 Nov 2026): hold the trackball 5 s + Enter. Sends "SOS" with
// position on MeshCore Public and Meshtastic's primary channel every sos_interval_min
// (default 5) until it is stopped. Survives a restart (sos_active in settings.ini).
static bool g_sos = false;
static uint32_t g_sos_next_ms = 0, g_sos_rounds = 0;
// SOS waits for a GPS fix before the first round (the user's requirement). The GPS is turned on if it
// is off, and turned off again when SOS stops. Without a fix after kSosFixWaitMs it is sent
// anyway (without/with the last known position), and the position comes along when there is a fix.
static bool g_sos_wait_fix = false, g_sos_gps_auto = false;
static uint32_t g_sos_start_ms = 0;
static constexpr uint32_t kSosFixWaitMs = 3 * 60 * 1000;
// Test message with a fixed interval (meshcore_test_interval_min, default 15) to one conversation: a DM
// or a private channel, never Public/primary or #hashtag (decision 17 Nov 2026). Turned on
// from the gear in the conversation; the conversation is saved in test_conv, on/off in meshcore_hourly_test.
// Stops when a message from someone else arrives in the conversation.
static bool g_hourly_test = false;
static uint32_t g_next_test_ms = 0;
static char g_test_conv[20] = "";             // conversation id (mcc_/mcd_/mtc_/mtd_)
static volatile bool g_test_reply = false;    // a message from someone else in the test conversation
static constexpr const char* kTestText =
    "Test message from DualMesh firmware, is anyone receiving?";
static char g_test_text[128] = "";        // meshcore_test_text (empty = kTestText)
static uint32_t g_test_period_ms = 15 * 60 * 1000;  // meshcore_test_interval_min
static volatile int g_mc_profile = -1;     // MeshCores profilindeks i scheduleren
static volatile uint32_t g_tx_done_tag = 0;
static volatile uint32_t g_tx_done_count = 0;
static int8_t g_region_power_dbm = 22;     // the region's power limit

// ------------------------------------------------------------ profiles
// The radio settings are chosen in /dualmesh/settings.ini on the SD card (default: EU).
// The tables of all Meshtastic regions/presets and MeshCore presets are in
// lib/dualmesh (presets_meshtastic / presets_meshcore). Keys:
//   meshtastic_region  = EU_868            (region code, see 'l' in the monitor)
//   meshtastic_preset  = LONG_FAST         (empty = the region's default)
//   meshtastic_channel =                   (name of the primary channel; empty = default channel)
//   meshtastic_slot    = 0                 (0 = automatic, otherwise 1-based frequency slot)
//   meshcore_preset    = EU/UK (Narrow)    (title as in the MeshCore app)
//   meshcore_custom    =                   (freq_hz,bw_hz,sf,cr – overrides the preset)
static char g_radio_desc[2][64];

static void defaultSetting(const char* key, const char* value) {
  if (g_store.mounted() && !g_store.get(key)) g_store.set(key, value);
}

static const char* setting(const char* key, const char* def) {
  const char* v = g_store.mounted() ? g_store.get(key) : nullptr;
  return (v && *v) ? v : def;
}

// The keyboard's special characters: the screen language's own layout (English has none, so no bar pops up
// on letters) + "Extra characters" (keyboard_extra). The old keyboard_layouts (default "da,latin") is ignored.
static void keymapApply() {
  char ids[96];
  snprintf(ids, sizeof(ids), "%s,%s", dm::lang::activeId(), setting("keyboard_extra", ""));
  g_km.begin(ids, g_store.mounted());
}

static LoRaProfile meshtasticFromSettings() {
  const mt::RegionInfo* r = mt::regionByName(setting("meshtastic_region", "EU_868"));
  if (!r || !r->listed) {
    dm::DLOG.printf("[RADIO] unknown Meshtastic region '%s' - using EU_868\n",
                  setting("meshtastic_region", ""));
    r = mt::region(mt::Region::EU_868);
  }
  const mt::PresetInfo* p = mt::presetByName(setting("meshtastic_preset", ""));
  if (!p || !mt::regionAllowsPreset(r->id, p->id)) {
    if (p) dm::DLOG.printf("[RADIO] %s does not allow %s - using the region's default\n", r->name, p->name);
    p = mt::preset(r->default_preset);
  }
  if (!mt::sx1262Supports(r->id, p->id)) {
    dm::DLOG.printf("[RADIO] %s/%s cannot run on the T-Deck's SX1262 - using EU_868\n", r->name,
                  p->name);
    r = mt::region(mt::Region::EU_868);
    p = mt::preset(r->default_preset);
  }
  if (mt::planLicensedOnly(r->plan))
    dm::DLOG.printf("[RADIO] WARNING: %s requires an amateur radio license\n", r->name);
  g_region_power_dbm = r->power_limit_dbm;
  const char* ch = setting("meshtastic_channel", "");
  const uint32_t slot = uint32_t(g_store.getInt("meshtastic_slot", 0));
  LoRaProfile x;
  if (!mt::makeProfile(r->id, p->id, x, ch, slot)) mt::makeProfile(r->id, p->id, x, ch, 0);
  snprintf(g_radio_desc[0], sizeof(g_radio_desc[0]), "%s %s", r->name, p->name);
  return x;
}

// Extra MeshCore presets from SD (/dualmesh/meshcore/presets.txt), so new presets from MeshCore
// can be used without new firmware: "title;freq_hz;bw_hz;sf;cr[;path_hash_size[;deprecated 0/1]]".
// The same title as a built-in one replaces it; new titles are added. Read once at boot.
static void loadMcPresetsFromSd() {
  static bool done = false;
  if (done) return;
  done = true;
  FILE* f = fopen("/sd/dualmesh/meshcore/presets.txt", "r");
  if (!f) return;
  constexpr size_t kMax = 8192;
  char* buf = static_cast<char*>(malloc(kMax + 1));
  if (!buf) {
    fclose(f);
    return;
  }
  const size_t n = fread(buf, 1, kMax, f);
  fclose(f);
  buf[n] = 0;
  int bad = 0;
  const int ok = mc::loadExtraPresets(buf, &bad);
  free(buf);
  dm::DLOG.printf("[RADIO] presets.txt: %d MeshCore presets loaded%s, %d lines rejected%s\n", ok,
                  n == kMax ? " (the file is over 8 KB, the rest is ignored)" : "", bad,
                  bad ? " (see the format in the README)" : "");
}

static LoRaProfile meshcoreFromSettings() {
  loadMcPresetsFromSd();
  const char* custom = setting("meshcore_custom", "");
  unsigned long f = 0, bw = 0;
  unsigned sf = 0, cr = 0;
  if (*custom && sscanf(custom, "%lu,%lu,%u,%u", &f, &bw, &sf, &cr) == 4 && f >= 150000000 &&
      f <= 960000000 && sf >= 5 && sf <= 12 && cr >= 5 && cr <= 8) {
    snprintf(g_radio_desc[1], sizeof(g_radio_desc[1]), "custom %.3f MHz SF%u", f / 1e6, sf);
    return mc::makeProfile(f, bw, uint8_t(sf), uint8_t(cr));
  }
  if (*custom) dm::DLOG.printf("[RADIO] meshcore_custom '%s' is invalid - ignored\n", custom);
  const mc::PresetInfo* p = mc::findPreset(setting("meshcore_preset", "EU/UK (Narrow)"));
  if (!p) {
    dm::DLOG.printf("[RADIO] unknown MeshCore preset '%s' - using EU/UK (Narrow)\n",
                  setting("meshcore_preset", ""));
    p = mc::findPreset("EU/UK (Narrow)");
  }
  if (p->deprecated) dm::DLOG.printf("[RADIO] WARNING: MeshCore preset '%s' is deprecated\n", p->title);
  snprintf(g_radio_desc[1], sizeof(g_radio_desc[1]), "%s", p->title);
  return mc::makeProfile(*p);
}

// Path hash size for our MeshCore floods: meshcore_path_hash 1-3, or 0 = auto (the preset's value, otherwise 1).
static uint8_t mcPathHashSize() {
  const int v = g_store.getInt("meshcore_path_hash", 0);
  if (v >= 1 && v <= 3) return uint8_t(v);
  if (!*setting("meshcore_custom", "")) {
    const mc::PresetInfo* p = mc::findPreset(setting("meshcore_preset", "EU/UK (Narrow)"));
    if (p && p->path_hash_size >= 1 && p->path_hash_size <= 3) return p->path_hash_size;
  }
  return 1;
}

static void mcPathHashApply() {
  if (!g_mc_started) return;
  const uint8_t n = mcPathHashSize();
  if (n == g_mc_node.pathHashSize()) return;
  g_mc_node.setPathHashSize(n);
  dm::DLOG.printf("[MC] path hash size %u byte(s)\n", unsigned(n));
}

static void listPresets() {
  dm::DLOG.println("[LIST] Meshtastic regions (meshtastic_region), * = requires a license, - = not on the SX1262:");
  for (size_t i = 0; i < mt::regionCount(); ++i) {
    const mt::RegionInfo& r = mt::regionAt(i);
    if (!r.listed) continue;
    dm::DLOG.printf("  %-11s %8.3f-%8.3f MHz  %5.1f%% %2d dBm  default %s%s%s\n", r.name,
                  r.freq_start_mhz, r.freq_end_mhz, r.duty_cycle_pct, r.power_limit_dbm,
                  mt::presetEnumName(r.default_preset), mt::planLicensedOnly(r.plan) ? " *" : "",
                  mt::sx1262Supports(r.id, r.default_preset) ? "" : " -");
  }
  dm::DLOG.println("[LIST] Meshtastic presets (meshtastic_preset):");
  for (uint8_t i = 0; i < mt::kPresetCount; ++i) {
    const mt::PresetInfo* p = mt::preset(mt::Preset(i));
    if (p && !p->deprecated)
      dm::DLOG.printf("  %-14s BW %6.1f kHz SF%-2u CR4/%u\n", mt::presetEnumName(p->id),
                    p->bw_hz / 1000.0, p->sf, p->cr);
  }
  dm::DLOG.println("[LIST] MeshCore presets (meshcore_preset):");
  for (size_t i = 0; i < mc::presetCount(); ++i) {
    const mc::PresetInfo& p = mc::presetAt(i);
    dm::DLOG.printf("  %-26s %8.3f MHz BW %5.1f SF%-2u CR4/%u%s\n", p.title, p.freq_hz / 1e6,
                  p.bw_hz / 1000.0, p.sf, p.cr, p.deprecated ? " (deprecated)" : "");
  }
}

static uint16_t expectedSyncReg(uint8_t sw) {
  return uint16_t(((sw & 0xF0) | 0x04) << 8 | ((sw & 0x0F) << 4 | 0x04));
}

// ------------------------------------------------------------ pakkelog
struct LogPkt {
  uint8_t net_mask, group;
  uint16_t len;
  int16_t rssi;
  int8_t snr_q4;
  uint32_t t_ms;
  uint8_t data[kMaxPacket];  // the whole packet
};
static QueueHandle_t g_log = nullptr;

// State that the radio task fills in and the screen shows (read from loop()).
struct BootInfo {
  volatile int stage = 0;  // 0 starting, 1 radio OK, 2 radio error, 3 running, 4 scheduler error
  uint8_t status = 0;
  uint16_t errors = 0, errors_after = 0;
  uint16_t sync_mc = 0, sync_mt = 0;
  uint32_t retune_us = 0;
};
static BootInfo g_boot;

struct LastRx {
  volatile uint32_t t_ms = 0;
  volatile int16_t rssi = 0;
  volatile int8_t snr_q4 = 0;
};
static LastRx g_last[2];

static StatusDisplay g_disp;
static bool g_disp_ok = false;
static uint32_t g_splash_ms = 0;  // when the boot logo was shown (0 = not shown)
static bool g_spi_ok = false;

struct Router : IPacketSink {
  void onPacket(const RxPacket& p) override {
    if (p.net_mask & netBit(NetId::MeshCore)) g_mc_radio.pushRx(p);
    LogPkt l{};
    l.net_mask = p.net_mask;
    l.group = p.group;
    l.len = p.len;
    l.rssi = p.rssi_dbm;
    l.snr_q4 = p.snr_q4;
    l.t_ms = millis();
    memcpy(l.data, p.data, p.len < sizeof(l.data) ? p.len : sizeof(l.data));
    for (int n = 0; n < 2; ++n)
      if (p.net_mask & (1u << n)) {
        g_last[n].t_ms = l.t_ms;
        g_last[n].rssi = p.rssi_dbm;
        g_last[n].snr_q4 = p.snr_q4;
      }
    xQueueSend(g_log, &l, 0);  // drop if the log is behind – never block the radio
  }
  void onTxDone(uint8_t profile, uint32_t tag) override {
    if (int(profile) == g_mc_profile) g_mc_radio.onTxDone();
    if (int(profile) == g_mt_profile) g_mt_tx_done = g_mt_tx_done + 1;
    g_tx_done_tag = tag;
    g_tx_done_count = g_tx_done_count + 1;  // loop() logs it (no print in the radio task)
  }
};

static Router g_router;
static Sx1262Pins g_pins;
static Sx1262Hal* g_hal = nullptr;
static RadioScheduler* g_sched = nullptr;
static SchedulerConfig g_cfg;
static volatile bool g_ready = false;

static const char* mcType(uint8_t t) {
  static const char* n[] = {"REQ", "RESPONSE", "TXT_MSG", "ACK", "ADVERT", "GRP_TXT",
                            "GRP_DATA", "ANON_REQ", "PATH", "TRACE", "MULTIPART"};
  return t < 11 ? n[t] : (t == 0x0F ? "RAW_CUSTOM" : "?");
}
static const char* mcRoute(uint8_t r) {
  static const char* n[] = {"TRANSPORT_FLOOD", "FLOOD", "DIRECT", "TRANSPORT_DIRECT"};
  return n[r & 3];
}

static void printPacket(const LogPkt& l) {
  const float snr = l.snr_q4 / 4.0f;
  const size_t n = l.len < sizeof(l.data) ? l.len : sizeof(l.data);
  if (l.net_mask == netBit(NetId::Meshtastic)) g_mt_node.onPacket(l.data, n, l.rssi, l.snr_q4, l.t_ms);
  if (l.net_mask == netBit(NetId::Meshtastic) && l.len >= 16) {
    auto u32 = [&](int o) {
      return uint32_t(l.data[o]) | uint32_t(l.data[o + 1]) << 8 |
             uint32_t(l.data[o + 2]) << 16 | uint32_t(l.data[o + 3]) << 24;
    };
    const uint8_t fl = l.data[12];
    dm::DLOG.dbg("[RX MT] %7.1fs from=!%08lx to=!%08lx id=%08lx hop=%u/%u channel=0x%02X "
                  "len=%u rssi=%d snr=%.1f\n",
                  l.t_ms / 1000.0f, (unsigned long)u32(4), (unsigned long)u32(0),
                  (unsigned long)u32(8), fl & 7, (fl >> 5) & 7, l.data[13], l.len, l.rssi,
                  snr);
  } else if (l.net_mask == netBit(NetId::MeshCore) && l.len >= 1) {
    const uint8_t h = l.data[0];
    dm::DLOG.dbg("[RX MC] %7.1fs %s %s v%u len=%u rssi=%d snr=%.1f\n", l.t_ms / 1000.0f,
                  mcRoute(h), mcType((h >> 2) & 0x0F), h >> 6, l.len, l.rssi, snr);
  } else {
    dm::DLOG.dbg("[RX ??] %7.1fs net_mask=%u len=%u rssi=%d snr=%.1f\n", l.t_ms / 1000.0f,
                  l.net_mask, l.len, l.rssi, snr);
  }
}

static void printPlan() {
  if (!g_sched) return;
  uint64_t gaps[kMaxGroups];
  g_sched->estimateGaps(gaps);
  const SchedulerStats& st = g_sched->stats();
  if (st.calibrations)
    dm::DLOG.dbg("[PLAN] mode=%s CALIBRATED (measured p98): switch %.0f us\n",
                  g_cfg.mode == SchedulerConfig::Mode::LowPower ? "LowPower" : "MaxSensitivity",
                  st.retune_cal_us);
  else
    dm::DLOG.dbg("[PLAN] mode=%s model: switch %u us (calibrating after the first CADs)\n",
                  g_cfg.mode == SchedulerConfig::Mode::LowPower ? "LowPower" : "MaxSensitivity",
                  (unsigned)g_cfg.retune_us);
  for (size_t g = 0; g < g_sched->groupCount(); ++g) {
    const GroupPlan& p = g_sched->plan(g);
    dm::DLOG.dbg("[PLAN] %-10s SF%u BW%.1f preamble %.1f ms, CAD %u sym %.1f ms%s, "
                  "allowed gap %.1f ms, planned gap %.1f ms -> %s\n",
                  p.rx.name, p.rx.sf, p.rx.bw_hz / 1000.0, p.preamble_us / 1000,
                  p.cad.symbols, p.cad_us / 1000, p.cad_shortened ? " (auto)" : "",
                  p.slack_us / 1000, gaps[g] / 1000.0,
                  (p.detectable && gaps[g] <= p.slack_us) ? "GUARANTEED" : "NOT GUARANTEED");
    if (p.detectable && gaps[g] > p.slack_us)
      dm::DLOG.dbg("[PLAN]   %-10s gap %.0f %% over allowed: chosen over a CAD below %u symbols "
                    "(only nodes with a short preamble are affected; see late_tolerance)\n",
                    p.rx.name, 100.0 * (gaps[g] / p.slack_us - 1.0), (unsigned)g_cfg.min_cad_syms);
    if (st.calibrations && g == 0)
      dm::DLOG.dbg("[PLAN]   (discarded too short CAD measurements: %lu)\n",
                    (unsigned long)st.cad_too_short);
    if (st.calibrations)
      dm::DLOG.dbg("[PLAN]   %-10s CAD overhead beyond N symbols: without switch %.1f ms, after switch %.1f ms\n",
                    p.rx.name, p.cad_over_us[0] / 1000, p.cad_over_us[1] / 1000);
  }
}

static const char* settleText(Settle st);

static float batteryVolts();
static const char* usbText(int src);
static int usbSource();
static bool usbConnected();

// Uptime as in the log file's timestamp (HH:MM:SS.mmm), so events can be matched.
static const char* upTime(uint32_t ms, char* out, size_t n) {
  if (!ms) {
    snprintf(out, n, "-");
    return out;
  }
  snprintf(out, n, "%02lu:%02lu:%02lu.%03lu", (unsigned long)(ms / 3600000),
           (unsigned long)(ms / 60000 % 60), (unsigned long)(ms / 1000 % 60),
           (unsigned long)(ms % 1000));
  return out;
}


static void fmtDeg(int32_t e7, char* out, size_t n);

// Field log (the user's wish 16 Nov 2026: the T-Deck is taken along without a PC). Every minute:
// GPS (fix and position, so received packets can be compared with the place - the position
// stays in the SD log and is sent nowhere), memory (leaks over hours) and UI
// (screen, tab, longest draw and LVGL update).
static void logFieldMinute(uint32_t now) {
  static uint32_t last = 0;
  if (last && now - last < 60000) return;
  last = now ? now : 1;
  if (g_gps.enabled()) {
    const dm::GpsFix& f = g_gps.fix();
    if (f.valid) {
      char la[16], lo[16];
      fmtDeg(f.lat_e7, la, sizeof(la));
      fmtDeg(f.lon_e7, lo, sizeof(lo));
      dm::DLOG.dbg("[GPS] fix %u/%u sat, HDOP %u.%u, pos %s,%s, altitude %ld m, speed %u.%u km/h\n",
                      f.sats, g_gps.satsInView(), f.hdop_x10 / 10, f.hdop_x10 % 10, la, lo,
                      long(f.alt_dm / 10), f.speed_kmh_x10 / 10, f.speed_kmh_x10 % 10);
    } else {
      dm::DLOG.dbg("[GPS] no fix (%s, %u sats seen)\n", g_gps.stateText(), g_gps.satsInView());
    }
  }
  {
    uint32_t busy = 0, secs = 0, errs = 0;
    dm::sdfw::takeStats(busy, secs, errs);
    if (secs || errs)
      dm::DLOG.dbg("[SD] wrote %lu sectors, longest busy %lu ms (the bus free meanwhile), errors %lu\n",
                      (unsigned long)secs, (unsigned long)busy, (unsigned long)errs);
  }
  {
    const dm::MtNode::Stats& s = g_mt_node.stats();
    if (g_mt_on)
      dm::DLOG.dbg("[MT] us: !%08lx; total %lu packets:%lu decoded (text %lu, position %lu, nodeinfo %lu, "
                      "routing %lu, telemetry %lu, other %lu), %lu not read, %lu repeats, "
                      "%lu relayed, %lu cancelled; %d nodes\n",
                      (unsigned long)dm::mt_tx::nodeNum(), (unsigned long)s.pkts, (unsigned long)s.decoded, (unsigned long)s.text,
                      (unsigned long)s.position, (unsigned long)s.nodeinfo, (unsigned long)s.routing,
                      (unsigned long)s.telemetry, (unsigned long)s.other, (unsigned long)s.undecoded,
                      (unsigned long)s.dupes, (unsigned long)s.relayed, (unsigned long)s.relay_canceled,
                      g_mt_node.count());
  }
  if (g_hal) {
    uint32_t rc = 0, rt = 0;
    const int nc = g_mc_on ? g_hal->noiseFloorDbm(g_mc_freq_hz, &rc) : 0;
    const int nt = g_mt_on ? g_hal->noiseFloorDbm(g_mt_freq_hz, &rt) : 0;
    dm::DLOG.dbg("[NOISE] noise floor MeshCore %d dBm (%lu rounds), Meshtastic %d dBm (%lu rounds); 0 = not measured\n",
                    nc, (unsigned long)rc, nt, (unsigned long)rt);
  }
  dm::DLOG.dbg("[MEM] internal %u KB free (largest block %u KB, lowest %u KB), PSRAM %u KB free\n",
                  unsigned(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
                  unsigned(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024),
                  unsigned(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) / 1024),
                  unsigned(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
  if (g_disp_ok) {
    uint32_t draw_us = 0, lv_us = 0;
    const char* scr = "";
    g_ui.takeUiStats(draw_us, lv_us, scr);
    dm::DLOG.dbg("[UI] screen %s, showing %s, longest draw %.1f ms, LVGL %.1f ms\n",
                    g_ui.screenOn() ? "on" : "off", scr, draw_us / 1000.0, lv_us / 1000.0);
  }
}

static void printStats() {
  if (!g_sched) return;
  static SchedulerStats prev{};
  static uint32_t prev_ms = 0;
  const SchedulerStats s = g_sched->stats();
  const uint32_t now = millis();
  const double win_us = (now - prev_ms) * 1000.0;
  char tbuf[16];
  if (!dm::DLOG.debug() && now / 600000 != prev_ms / 600000) {  // minimal log: one status line every 10 min
    dm::DLOG.printf("[STAT] %lus state=%s tx=%lu | internal %u KB free (lowest %u KB) | %.2f V, %s\n",
                    (unsigned long)(now / 1000), settleText(g_sched->settleState()), (unsigned long)s.tx_ok,
                    unsigned(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
                    unsigned(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) / 1024), batteryVolts(),
                    usbText(usbSource()));
  }
  dm::DLOG.dbg("[STAT] %lus retunes=%lu watchdog=%lu early-abort=%s irq=%lu state=%s "
                "tx=%lu (lbt-busy %lu, duty-wait %lu, airtime %.0f ms)\n",
                (unsigned long)(now / 1000), (unsigned long)s.retunes, (unsigned long)s.watchdog,
                s.early_abort_active ? "on" : "OFF",
                (unsigned long)(g_hal ? g_hal->irqCount() : 0), settleText(g_sched->settleState()),
                (unsigned long)s.tx_ok, (unsigned long)s.tx_lbt_busy, (unsigned long)s.tx_duty_waits,
                s.tx_time_us / 1000.0);
  dm::DLOG.dbg("[POWER] %.2f V, %s\n", batteryVolts(), usbText(usbSource()));
  logFieldMinute(now);
  for (size_t g = 0; g < g_sched->groupCount(); ++g) {
    const GroupStats& a = s.g[g];
    const GroupStats& b = prev.g[g];
    const uint32_t cads = a.cads - b.cads;
    const uint32_t fa = a.rx_timeouts - b.rx_timeouts;
    const uint32_t noise = a.noise - b.noise;
    dm::DLOG.dbg("[STAT]   %-10s cad=%lu hits=%lu preamb=%lu ok=%lu errors=%lu noise=%lu (%.2f%%) "
                  "weak=%lu timeout=%lu peak=%u maxgap=%.1fms (late=%lu) maxgap-rx=%.1fms "
                  "cad-time=%.0f%% rx-time=%.0f%% | window: maxgap=%.1fms at %s\n",
                  g_sched->plan(g).rx.name, (unsigned long)cads,
                  (unsigned long)(a.detections - b.detections),
                  (unsigned long)(a.preambles - b.preambles),
                  (unsigned long)(a.rx_ok - b.rx_ok), (unsigned long)(a.rx_bad - b.rx_bad),
                  (unsigned long)noise, cads ? 100.0 * noise / cads : 0.0,
                  (unsigned long)(a.weak - b.weak), (unsigned long)fa,
                  g_sched->plan(g).cad.det_peak, a.max_gap_us / 1000.0,
                  (unsigned long)(a.late_gaps - b.late_gaps), a.max_gap_busy_us / 1000.0,
                  win_us > 0 ? 100.0 * (a.cad_time_us - b.cad_time_us) / win_us : 0.0,
                  win_us > 0 ? 100.0 * (a.rx_time_us - b.rx_time_us) / win_us : 0.0,
                  a.win_max_gap_us / 1000.0,
                  upTime(uint32_t(a.win_max_gap_at_us / 1000), tbuf, sizeof(tbuf)));
  }
  // Long pauses in this window: written together on one [SLOW] line with times,
  // so the cause can be found (SD write, screen, menu Save ...). Limit: a clean gap
  // over 1.5 x allowed, or a profile switch over 10 ms.
  {
    uint32_t sd_at = 0;
    const uint32_t sd_us = dm::DLOG.takeSlowestFlush(sd_at);
    const uint32_t sw_us = g_hal ? g_hal->diag().retune_win_max_us : 0;
    const uint32_t sw_at = g_hal ? uint32_t(g_hal->diag().retune_win_at_us / 1000) : 0;
    bool slow = sw_us > 10000;
    for (size_t g = 0; g < g_sched->groupCount(); ++g)
      if (s.g[g].win_max_gap_us > 1.5 * g_sched->plan(g).slack_us) slow = true;
    if (slow) {
      char line[200];
      size_t n = dm::appendf(line, sizeof(line), 0, "[SLOW]");
      for (size_t g = 0; g < g_sched->groupCount(); ++g)
        n = dm::appendf(line, sizeof(line), n, " %s gap %.0f ms at %s,", g_sched->plan(g).rx.name,
                        s.g[g].win_max_gap_us / 1000.0,
                        upTime(uint32_t(s.g[g].win_max_gap_at_us / 1000), tbuf, sizeof(tbuf)));
      n = dm::appendf(line, sizeof(line), n, " switch %.1f ms at %s,", sw_us / 1000.0,
                      upTime(sw_at, tbuf, sizeof(tbuf)));
      dm::appendf(line, sizeof(line), n, " SD log %.1f ms at %s", sd_us / 1000.0,
                  upTime(sd_us ? sd_at : 0, tbuf, sizeof(tbuf)));
      dm::DLOG.dbgln(line);
    } else if (sd_us > 20000) {
      dm::DLOG.dbg("[SLOW] SD log write %.1f ms at %s (the radio coped)\n",
                      sd_us / 1000.0, upTime(sd_at, tbuf, sizeof(tbuf)));
    }
  }
  if (g_hal) {
    static Sx1262Hal::Diag pd{};
    const Sx1262Hal::Diag d = g_hal->diag();
    const uint32_t nr = d.retunes - pd.retunes;
    dm::DLOG.dbg("[DIAG] cad-end: RC=%lu XOSC=%lu other=%lu | switch=%lu avg=%.0fus max=%luus "
                  "window-max=%luus | "
                  "busy: total=%.1f%% max=%luus >1ms=%lu | tcxo=%luus errchecks=%lu xosc-errors=%lu "
                  "bits=0x%04X\n",
                  (unsigned long)(d.cad_end_rc - pd.cad_end_rc),
                  (unsigned long)(d.cad_end_xosc - pd.cad_end_xosc),
                  (unsigned long)(d.cad_end_other - pd.cad_end_other), (unsigned long)nr,
                  nr ? double(d.retune_sum_us - pd.retune_sum_us) / nr : 0.0,
                  (unsigned long)d.retune_max_us, (unsigned long)d.retune_win_max_us,
                  win_us > 0 ? 100.0 * double(d.busy_sum_us - pd.busy_sum_us) / win_us : 0.0,
                  (unsigned long)d.busy_max_us, (unsigned long)(d.busy_waits_long - pd.busy_waits_long),
                  (unsigned long)g_pins.tcxo_delay_us, (unsigned long)(d.err_checks - pd.err_checks),
                  (unsigned long)(d.xosc_errs - pd.xosc_errs), d.err_bits);
    if (d.hdr_errs != pd.hdr_errs || d.crc_errs != pd.crc_errs) {
      char fe[48] = "";
      if (d.fe_err_valid) snprintf(fe, sizeof(fe), " freq_error=%+ld Hz", (long)d.fe_err_hz);
      dm::DLOG.dbg("[RXERR] header=%lu crc=%lu (the window) | latest: %.3f MHz rssi=%d snr=%.1f%s\n",
                      (unsigned long)(d.hdr_errs - pd.hdr_errs), (unsigned long)(d.crc_errs - pd.crc_errs),
                      d.err_freq_hz / 1e6, int(d.err_rssi), d.err_snr_q4 / 4.0, fe);
    }
    static int32_t fe_logged = INT32_MIN;
    if (d.fe_ok_valid && d.fe_ok_hz != fe_logged) {  // frequency error of the latest good packet
      fe_logged = d.fe_ok_hz;
      dm::DLOG.dbg("[FREQ] latest received packet: frequency error %+ld Hz\n", (long)d.fe_ok_hz);
    }
    pd = d;
    g_hal->resetWindow();
  }
  g_sched->resetWindow();
  prev = s;
  prev_ms = now;
}

// ------------------------------------------------------------ learned CAD threshold
// The scheduler raises/lowers the CAD threshold (det_peak) from the measured noise. The
// learned value is saved on the SD card per radio profile, so the next boot does not
// start with a wave of false alarms. Saved only on change: the first time
// after 3 min, then at most every 10 min (SD writes share the bus with the radio).
static void peakKey(const GroupPlan& p, char* out, size_t n) {
  snprintf(out, n, "cad_peak_%lu_sf%u_bw%lu", (unsigned long)p.rx.freq_hz, p.rx.sf,
           (unsigned long)p.rx.bw_hz);
}

static uint8_t g_saved_peak[kMaxGroups] = {};

// Called in the radio task right after sched.start(); g_store is only read here.
static void loadDetPeaks() {
  for (size_t g = 0; g < g_sched->groupCount(); ++g) {
    char k[48];
    peakKey(g_sched->plan(g), k, sizeof(k));
    const long v = g_store.mounted() ? g_store.getInt(k, 0) : 0;
    if (v > 0 && v < 256) {
      g_sched->setDetPeak(g, uint8_t(v));
      dm::DLOG.dbg("[SD] %s: CAD threshold %u from the last run\n", g_sched->plan(g).rx.name,
                    g_sched->plan(g).cad.det_peak);
    }
    g_saved_peak[g] = g_sched->plan(g).cad.det_peak;
  }
}

static void saveDetPeaksIfChanged() {
  static uint32_t next_ms = 180000;  // the first time after 3 min (the threshold has adapted)
  if (!g_sched || !g_store.mounted() || millis() < next_ms) return;
  bool changed = false;
  for (size_t g = 0; g < g_sched->groupCount(); ++g)
    if (g_sched->plan(g).cad.det_peak != g_saved_peak[g]) changed = true;
  if (!changed) return;
  next_ms = millis() + 600000;
  for (size_t g = 0; g < g_sched->groupCount(); ++g) {
    char k[48];
    peakKey(g_sched->plan(g), k, sizeof(k));
    g_saved_peak[g] = g_sched->plan(g).cad.det_peak;
    g_store.setInt(k, g_saved_peak[g]);
  }
  const uint32_t t0 = millis();
  const bool ok = g_store.save();
  dm::DLOG.dbg("[SD] CAD thresholds saved: %s (%lu ms)\n", ok ? "OK" : "ERROR",
                (unsigned long)(millis() - t0));
}

// ------------------------------------------------------------ SD: reset / format
// Via the serial monitor; the menu calls the same functions.
// Reset deletes ONLY /dualmesh/ on the card (a launcher's files etc. are not touched).
// Format erases the whole card and requires typing FORMAT.
enum class Confirm : uint8_t { None, ResetDualMesh, FormatSd, PublicText, NodeName, SetSetting, AddChannel, UsbDisk };

// The SD card as a USB drive: save everything, write the log and restart in storage mode (storage/usb_disk.h).
static void enterUsbDisk(const char* from) {
  dm::DLOG.printf("[SD] restarting as a USB drive (%s); the serial port disappears until the drive is ejected\n", from);
  g_store.save();
  dm::DLOG.flush(true);
  dm::usbdisk::rebootIntoStorage(setting("language", "English"));  // the screen there follows the language choice
}
static void onMenuSaved(bool restart);
static void mqttSecret(const char* key, const char* value);
static void menuReload();
static void mtConfigure();
static Confirm g_confirm = Confirm::None;
static char g_confirm_buf[MAX_TEXT_LEN + 1];
static uint8_t g_confirm_len = 0;
static uint32_t g_confirm_ms = 0;

static void startSdLog();

// Why the device started (in the log file: shows e.g. crashes or brownouts).
static const char* resetReasonText() {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON: return "power connected";
    case ESP_RST_UNKNOWN: return "unknown (e.g. USB port opened)";
    case ESP_RST_SW: return "software restart";
    case ESP_RST_PANIC: return "CRASH (panic)";
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT: return "WATCHDOG";
    case ESP_RST_BROWNOUT: return "BROWNOUT (low voltage - normal after off/on with the switch)";
    case ESP_RST_DEEPSLEEP: return "woke from deep sleep";
    case ESP_RST_EXT: return "reset button";
    default: {
      static char b[24];  // e.g. a USB serial reset when the port is opened
      snprintf(b, sizeof(b), "code %d", int(esp_reset_reason()));
      return b;
    }
  }
}

static void askConfirm(Confirm what) {
  if (what == Confirm::FormatSd && g_store.state() == SdState::NoCard) {
    dm::DLOG.println("[SD] no card to format");
    return;
  }
  g_confirm = what;
  g_confirm_len = 0;
  g_confirm_ms = millis();
  if (what == Confirm::NodeName)
    dm::DLOG.println("[MC] Type a new node name + Enter (at most 31 characters, an empty line cancels):");
  else if (what == Confirm::PublicText)
    dm::DLOG.println("[MC] Type a message to #Public + Enter (an empty line cancels):");
  else if (what == Confirm::SetSetting)
    dm::DLOG.println("[MENU] Type key=value + Enter (e.g. mqtt_enabled=1; an empty line cancels):");
  else if (what == Confirm::AddChannel)
    dm::DLOG.println("[CHANNEL] Type mc,name,key or mt,name,psk + Enter (key base64; empty = "
                     "new random/default; an empty line cancels):");
  else if (what == Confirm::UsbDisk)
    dm::DLOG.println("[SD] SD card as USB drive: the T-Deck restarts without radio, and the card shows up as a drive "
                     "on the PC. Type STORAGE + Enter to continue.");
  else if (what == Confirm::ResetDualMesh)
    dm::DLOG.println("[SD] Reset DualMesh: deletes ONLY the folder /dualmesh/ on the SD card "
                   "(except exported profiles in /dualmesh/eksport/ and map packs). Type YES + Enter to continue.");
  else
    dm::DLOG.println("[SD] Format SD card: ERASES EVERYTHING on the card, also files from other "
                   "firmwares/launcher. Type FORMAT + Enter to continue.");
}

static bool handleConfirm(int c) {
  if (g_confirm == Confirm::None) return false;
  if (millis() - g_confirm_ms > (g_confirm == Confirm::PublicText ? 120000u : 30000u)) {
    g_confirm = Confirm::None;
    return false;
  }
  if (c != '\r' && c != '\n') {
    if (g_confirm_len < sizeof(g_confirm_buf) - 1) g_confirm_buf[g_confirm_len++] = char(c);
    return true;
  }
  if (g_confirm_len == 0) {  // \r\n: wait for the rest; an empty message cancels
    if ((g_confirm == Confirm::PublicText || g_confirm == Confirm::NodeName ||
         g_confirm == Confirm::SetSetting || g_confirm == Confirm::AddChannel) && c == '\r') {
      g_confirm = Confirm::None;
      dm::DLOG.println("[MC] cancelled");
    }
    return true;
  }
  g_confirm_buf[g_confirm_len] = 0;
  const Confirm what = g_confirm;
  g_confirm = Confirm::None;
  if (what == Confirm::NodeName) {
    g_confirm_buf[31] = 0;
    g_store.set("meshcore_name", g_confirm_buf);
    const bool saved = g_store.save();
    g_mc_node.setName(g_confirm_buf);
    // Advert, so others learn the new name (without position).
    const bool adv = g_mc_radio.txEnabled() && g_mc_node.sendAdvert();
    dm::DLOG.printf("[MC] node name now \"%s\" (%s), advert %s\n", g_mc_node.nodeName(),
                    saved ? "saved on SD" : "NOT saved", adv ? "queued" : "not sent");
    return true;
  }
  if (what == Confirm::AddChannel) {
    // Developer shortcut (test): add a channel like "+ Add" in the Channel tab. The key is not logged.
    char* net = g_confirm_buf;
    char* name = strchr(net, ',');
    if (!name) {
      dm::DLOG.println("[CHANNEL] expected mc,name,key or mt,name,psk");
      return true;
    }
    *name++ = 0;
    char* key = strchr(name, ',');
    if (key) *key++ = 0;
    const char* note = nullptr;
    int idx = -1;
    if (!strcmp(net, "mc") && g_mc_started) idx = g_mc_node.addUserChannel(name, key ? key : "", &note);
    else if (!strcmp(net, "mt")) idx = g_chan_scan.addMtChannel(name, key ? key : "", &note);
    else note = "net must be mc or mt (and MeshCore must be running)";
    dm::DLOG.printf("[CHANNEL] %s channel \"%s\": %s (index %d)\n", net, name, note ? note : "?", idx);
    return true;
  }
  if (what == Confirm::SetSetting) {
    // Developer shortcut: set a setting as in the menu (applies at once; radio requires a restart).
    char* eq = strchr(g_confirm_buf, '=');
    if (!eq || eq == g_confirm_buf) {
      dm::DLOG.println("[MENU] expected key=value");
      return true;
    }
    *eq = 0;
    if (!strcmp(g_confirm_buf, "mqtt_pass") || !strcmp(g_confirm_buf, "ble_pin")) {
      mqttSecret(g_confirm_buf, eq + 1);  // never in settings.ini or the log
    } else {
      g_store.set(g_confirm_buf, eq + 1);
      dm::DLOG.printf("[MENU] %s = '%s' (monitor, %s)\n", g_confirm_buf, eq + 1,
                      g_store.save() ? "saved" : "NOT saved");
    }
    menuReload();
    onMenuSaved(false);
    return true;
  }
  if (what == Confirm::PublicText) {
    const bool ok = g_mc_node.sendPublic(g_confirm_buf);
    dm::DLOG.printf("[MC] #Public: \"%s\" %s\n", g_confirm_buf, ok ? "queued" : "ERROR");
    return true;
  }
  const char* need = what == Confirm::ResetDualMesh ? "YES" : what == Confirm::UsbDisk ? "STORAGE" : "FORMAT";
  dm::DLOG.flush(true);
  if (strcmp(g_confirm_buf, need) != 0) {
    dm::DLOG.println("[SD] cancelled");
    return true;
  }
  if (what == Confirm::UsbDisk) enterUsbDisk("monitor");
  const uint32_t t0 = millis();
  if (what == Confirm::ResetDualMesh) {
    const bool ok = g_store.resetDualMesh();
    for (auto& p : g_saved_peak) p = 0;  // so the learned values are saved again later
    dm::DLOG.printf("[SD] DualMesh data reset: %s (%lu ms)\n", ok ? "OK" : "ERROR",
                  (unsigned long)(millis() - t0));
  } else {
    dm::DLOG.println("[SD] formatting... (the radio may miss packets meanwhile)");
    const bool ok = g_store.formatCard();
    for (auto& p : g_saved_peak) p = 0;
    dm::DLOG.printf("[SD] formatting: %s (%lu ms) - SD: %s\n", ok ? "OK" : "ERROR",
                  (unsigned long)(millis() - t0), g_store.status());
  }
  startSdLog();  // the folder is deleted: start a new log file
  return true;
}

static void printMeshCore() {
  if (!g_mc_started) {
    dm::DLOG.println("[MC] node not started");
    return;
  }
  const McNodeStats& ms = g_mc_node.nodeStats();
  dm::DLOG.printf("[MC] node \"%s\" identity %s, transmit %s, contacts %d, adverts %lu (new %lu), "
                "channel messages %lu, DM %lu, dropped in queue %lu\n",
                g_mc_node.nodeName(), g_mc_node.identityNote(),
                g_mc_radio.txEnabled() ? "ON" : "OFF", g_mc_node.contactCount(),
                (unsigned long)ms.adverts, (unsigned long)ms.new_contacts,
                (unsigned long)ms.channel_msgs, (unsigned long)ms.direct_msgs,
                (unsigned long)g_mc_radio.rxDropped());
}

static const char* settleText(Settle st) {
  switch (st) {
    case Settle::Calibrating: return "calibrating";
    case Settle::AdaptingCad: return "adapting CAD";
    default: return "stable";
  }
}

// ------------------------------------------------------------ radio task
static void radioTask(void*) {
  static Sx1262Hal hal(g_pins);
  g_hal = &hal;
  *hal.taskHandle() = xTaskGetCurrentTaskHandle();
  g_radio_task = xTaskGetCurrentTaskHandle();
  if (!hal.begin()) {
    dm::DLOG.println("[ERROR] SX1262 could not be started (SPI device)");
    g_boot.stage = 2;
    vTaskDelete(nullptr);
  }
  dm::DLOG.printf("[HW] status=0x%02X errors=0x%04X sync-register=0x%04X (expected 0x1424 after reset)\n",
                hal.chipStatus(), hal.deviceErrors(), hal.syncWordRegister());
  g_boot.status = hal.chipStatus();
  g_boot.errors = hal.deviceErrors();
  if (hal.deviceErrors() & 0x0020)
    dm::DLOG.println("[INFO] XOSC_START_ERR at boot (normal before the TCXO is set up) - clearing now");
  hal.clearDeviceErrors();

  LoRaProfile mt = meshtasticFromSettings();
  LoRaProfile mc = meshcoreFromSettings();
  // Transmit power per network (the user's wish 17 Nov 2026): the setting, but never over
  // the region's limit (e.g. EU 869.4-869.65: 27 dBm, EU_433: 10) or the chip's 22 dBm.
  auto txPower = [](const char* key) {
    const int lim = g_region_power_dbm < 22 ? g_region_power_dbm : 22;
    int v = g_store.getInt(key, lim);
    if (v > lim) v = lim;
    if (v < 1) v = 1;
    return int8_t(v);
  };
  mt.tx_power_dbm = txPower("meshtastic_tx_power");
  mc.tx_power_dbm = txPower("meshcore_tx_power");
  dm::DLOG.printf("[RADIO] Meshtastic: %s  %.4f MHz BW %.1f kHz SF%u CR4/%u preamble %u\n",
                g_radio_desc[0], mt.freq_hz / 1e6, mt.bw_hz / 1000.0, mt.sf, mt.cr, mt.preamble_syms);
  dm::DLOG.printf("[RADIO] MeshCore:   %s  %.4f MHz BW %.1f kHz SF%u CR4/%u preamble %u\n",
                g_radio_desc[1], mc.freq_hz / 1e6, mc.bw_hz / 1000.0, mc.sf, mc.cr, mc.preamble_syms);
  if (g_mc_on && g_mt_on && sameCadChannel(mt, mc))
    dm::DLOG.println("[RADIO] WARNING: both networks on the same channel and modulation - CAD cannot tell "
                   "them apart, and up to half of the packets are lost. Choose another preset.");
  hal.applyProfile(mc);
  g_boot.sync_mc = hal.syncWordRegister();
  dm::DLOG.printf("[HW] sync after the MeshCore profile: 0x%04X (expected 0x%04X)\n", hal.syncWordRegister(),
                expectedSyncReg(mc.sync_word));
  hal.applyProfile(mt);
  g_boot.sync_mt = hal.syncWordRegister();
  dm::DLOG.printf("[HW] sync after the Meshtastic profile: 0x%04X (expected 0x%04X)\n",
                hal.syncWordRegister(), expectedSyncReg(mt.sync_word));
  const uint32_t rt = hal.measureRetuneUs(mt, mc, 200);
  dm::DLOG.printf("[HW] profile switch: %lu us on average (200 switches)\n", (unsigned long)rt);
  g_boot.errors_after = hal.deviceErrors();
  dm::DLOG.printf("[HW] errors after test=0x%04X status=0x%02X\n", g_boot.errors_after, hal.chipStatus());

  g_boot.retune_us = rt;
  g_boot.stage = 1;
  g_cfg.retune_us = rt + 50;
  // Adapt the CAD threshold faster: Meshtastic does only ~15 CAD/s, so a window
  // of 1000 CADs would take over a minute per step.
  g_cfg.adapt_window = 300;
  // A CAD always ends in STDBY_RC (TCXO off), so every CAD without a preceding
  // profile switch pays the TCXO startup. Plan for it.
  if (g_pins.tcxo) g_cfg.cad_fixed_us += g_pins.tcxo_delay_us;
  g_mc_radio.begin(mc, xTaskGetCurrentTaskHandle(), McRadio::kTxNotifyBit);
  g_mc_radio.setTxEnabled(g_store.getInt("meshcore_tx", 1) != 0);
  dm::DLOG.printf("[RADIO] transmit power MeshCore %d dBm, Meshtastic %d dBm (the region's limit %d dBm), "
                  "MeshCore sending %s\n",
                  mc.tx_power_dbm, mt.tx_power_dbm, g_region_power_dbm, g_mc_radio.txEnabled() ? "ON" : "OFF");
  static RadioScheduler sched(hal, g_router, g_cfg);
  g_sched = &sched;
  hal.attach(&sched);
  if (g_mt_on) g_mt_profile = sched.addProfile(mt);
  if (g_mc_on) g_mc_profile = sched.addProfile(mc);
  g_mc_freq_hz = mc.freq_hz;
  g_mt_freq_hz = mt.freq_hz;
  dm::DLOG.printf("[RADIO] networks: MeshCore %s, Meshtastic %s\n", g_mc_on ? "ON" : "OFF", g_mt_on ? "ON" : "OFF");
  if (!sched.start()) {
    dm::DLOG.println("[ERROR] scheduler start failed");
    g_boot.stage = 4;
  } else {
    g_boot.stage = 3;
  }
  loadDetPeaks();
  g_ready = true;

  for (;;) {
    uint32_t bits = 0;
    // Only one network: the radio listens constantly, so wake every 250 ms and take a noise sample.
    const bool one_net = g_mc_on != g_mt_on;
    xTaskNotifyWait(0, 0xFFFFFFFFu, &bits, one_net ? pdMS_TO_TICKS(250) : portMAX_DELAY);
    if (one_net) {
      static uint32_t last_ms = 0;
      if (millis() - last_ms >= 250) {
        last_ms = millis();
        hal.sampleNoiseIdle();
      }
    }
    if (bits & 0x80000000u) hal.serviceTimer();
    if (bits & 0x1u) hal.serviceIrq();
    if (bits & McRadio::kTxNotifyBit) {  // MeshCore wants to send: give the packet to the scheduler
      static uint32_t tag = 0;
      McRadioFrame f;
      while (g_mc_radio.popTx(f)) {
        if (g_mc_profile < 0 || !sched.enqueueTx(uint8_t(g_mc_profile), f.data, f.len, ++tag)) {
          dm::DLOG.println("[MC] TX queue full - the packet is dropped");
          g_mc_radio.onTxDone();  // let MeshCore go on
        }
      }
    }
    if (bits & kMtTxNotifyBit) {  // Meshtastic packet from loop()
      static uint32_t mt_tag = 0x80000000u;
      MtTxFrame f;
      while (g_mt_txq && xQueueReceive(g_mt_txq, &f, 0) == pdTRUE)
        if (g_mt_profile < 0 || !sched.enqueueTx(uint8_t(g_mt_profile), f.data, f.len, ++mt_tag))
          g_mt_tx_done = g_mt_tx_done + 1;  // dropped; the log shows it via the queue counter
    }
    g_mc_radio.setBusy(sched.busy());
  }
}

// ------------------------------------------------------------ power
// Battery voltage: GPIO4 behind a 1:2 voltage divider (LilyGo BOARD_BAT_ADC).
// Average of 8 measurements; with USB connected it shows the charging voltage (~4.2 V).
static float batteryVolts() {
  uint32_t mv = 0;
  for (int i = 0; i < 8; ++i) mv += analogReadMilliVolts(4);
  return mv / 8 * 2 / 1000.0f;
}
// Power source: 0 = battery, 1 = USB to a PC, 2 = USB charger.
// PC: the USB controller receives a SOF frame every ms from the host, also when no
// terminal program has the port open (bool(Serial) is only true with an open terminal and
// gave "battery" at 4.48 V, so the screen turned off on USB despite the setting).
// Charger without data: no SOF; recognized by the voltage (> 4.35 V only comes from
// the charging circuit, a full battery gives ~4.2 V). If the battery is full and charging has
// stopped, a plain charger is seen as battery.
static const char* usbText(int src) {
  return src == 1 ? "USB" : (src == 2 ? "charging" : "battery");
}
// Right after charging the battery is above 4.35 V for a while: therefore two
// measurements in a row are required (5 s apart), and the first 60 s after a PC is disconnected,
// a charger is not assumed (it gave a false "charging" on disconnect).
static int usbSource() {
  static uint32_t last_check = 0, last_frame = 0, last_v = 0, host_lost_ms = 0;
  static bool host = false, charger = false, high_before = false;
  const uint32_t now = millis();
  if (now - last_check >= 50) {  // the counter (11 bit, 1 kHz) must have moved
    const uint32_t f = USB_SERIAL_JTAG.fram_num.sof_frame_index;
    const bool h = f != last_frame;
    if (host && !h) host_lost_ms = now ? now : 1;
    host = h;
    last_frame = f;
    last_check = now;
  }
  if (!last_v || now - last_v >= 5000) {
    const bool high = batteryVolts() > 4.35f;
    const bool after_pc = host_lost_ms && now - host_lost_ms < 60000;
    charger = high && high_before && !after_pc;
    high_before = high;
    last_v = now;
  }
  if (host) charger = false;
  const int src = host ? 1 : (charger ? 2 : 0);
  static int logged = -1;
  if (src != logged) {  // changes are logged (also shown on the status screen)
    if (logged >= 0) dm::DLOG.printf("[POWER] power source now: %s\n", usbText(src));
    logged = src;
  }
  return src;
}
static bool usbConnected() { return usbSource() != 0; }

// ------------------------------------------------------------ WiFi, GPS, SOS
// Degrees x 1e7 -> "55.67612" (5 decimals, about 1 m).
static void fmtDeg(int32_t e7, char* out, size_t n) {
  const long a = e7 < 0 ? -long(e7) : long(e7);
  snprintf(out, n, "%s%ld.%05ld", e7 < 0 ? "-" : "", a / 10000000, (a % 10000000) / 100);
}

// Own position for an advert: only if sharing is turned on (or SOS is active).
// "approx." = rounded to 0.01 degree (about 1 km).
static bool positionFor(const char* share_key, double& lat, double& lon) {
  int32_t la, lo, alt;
  uint32_t age;
  if (!g_gps.lastPosition(la, lo, alt, age)) return false;
  const char* mode = g_sos ? "exact" : setting(share_key, "off");
  if (strcmp(mode, "exact") == 0) {
    lat = la / 1e7;
    lon = lo / 1e7;
    return true;
  }
  if (strcmp(mode, "approx.") == 0) {
    lat = double(int32_t(la / 100000)) / 100.0;
    lon = double(int32_t(lo / 100000)) / 100.0;
    return true;
  }
  return false;
}
static bool mcAdvertPosition(double& lat, double& lon) {
  return positionFor("meshcore_share_position", lat, lon);
}

// --- Automatic MeshCore adverts (the user's wish 15 Nov 2026) ---
// Local (zero hop: only direct neighbors, no relaying) every
// meshcore_advert_local_min (0 = off), and flood (the whole network) every
// meshcore_advert_flood_h (0 = off, otherwise at least 3 h). The first local one 1 min after
// boot, the first flood after 10 min (so frequent restarts do not flood the network).
// Position only after "Share position" (or SOS).
static uint32_t g_next_adv_local = 0, g_next_adv_flood = 0;
static void advertsReschedule() {
  const uint32_t now = millis();
  const long lm = g_store.getInt("meshcore_advert_local_min", 0);
  const long fh = g_store.getInt("meshcore_advert_flood_h", 12);
  g_next_adv_local = lm > 0 ? now + (now < 60000 ? 60000 : uint32_t(lm) * 60000u) : 0;
  g_next_adv_flood = fh >= 3 ? now + (now < 600000 ? 600000 : uint32_t(fh) * 3600000u) : 0;
}
static void advertsTick() {
  if (!g_mc_started || !g_ready || !g_mc_radio.txEnabled()) return;
  const uint32_t now = millis();
  if (g_next_adv_local && int32_t(now - g_next_adv_local) >= 0) {
    g_next_adv_local = now + uint32_t(g_store.getInt("meshcore_advert_local_min", 0)) * 60000u;
    dm::DLOG.dbgln("[MC] automatic local advert");
    g_mc_node.sendAdvertMode(false);
  }
  if (g_next_adv_flood && int32_t(now - g_next_adv_flood) >= 0) {
    g_next_adv_flood = now + uint32_t(g_store.getInt("meshcore_advert_flood_h", 12)) * 3600000u;
    dm::DLOG.dbgln("[MC] automatic flood advert");
    g_mc_node.sendAdvertMode(true);
  }
}

// --- Telemetry for other nodes (the user's wish 16 Nov 2026; as the MeshCore app) ---
// Mode 0 = no, 1 = only contacts with permission (flag bit), 2 = all/yes.
static uint8_t telemMode(const char* key) {
  const char* v = setting(key, "no");
  if (!strcmp(v, "all") || !strcmp(v, "yes")) return 2;
  if (!strcmp(v, "contacts")) return 1;
  return 0;
}
static uint8_t telemModesByte() {
  return uint8_t(telemMode("meshcore_telemetry") | (telemMode("meshcore_telemetry_pos") << 2) |
                 (telemMode("meshcore_telemetry_env") << 4));
}
static void setTelemModesByte(uint8_t m) {
  static const char* req[] = {"no", "contacts", "all"};
  static const char* dat[] = {"no", "contacts", "yes"};
  const uint8_t b = m & 3, l = (m >> 2) & 3, e = (m >> 4) & 3;
  g_store.set("meshcore_telemetry", req[b > 2 ? 0 : b]);
  g_store.set("meshcore_telemetry_pos", dat[l > 2 ? 0 : l]);
  g_store.set("meshcore_telemetry_env", dat[e > 2 ? 0 : e]);
  g_store.save();
  dm::DLOG.printf("[BLE] the app set telemetry: reply %s, position %s, environment %s%c", req[b > 2 ? 0 : b],
                  dat[l > 2 ? 0 : l], dat[e > 2 ? 0 : e], 10);
}
// Cayenne LPP (channel 1 = ourselves): battery and chip temperature; position with permission and
// a GPS fix, with the precision of "Share position" (approx. = rounded to about 1 km).
static uint8_t mcTelemetry(const ContactInfo& c, uint8_t inv_mask, uint8_t* out, uint8_t max) {
  const uint8_t cp = c.flags >> 1;  // bit 0 = favorite
  uint8_t perm = 0;
  const uint8_t mb = telemMode("meshcore_telemetry"), ml = telemMode("meshcore_telemetry_pos"),
                me = telemMode("meshcore_telemetry_env");
  if (mb == 2 || (mb == 1 && (cp & 1))) perm |= 1;
  if (ml == 2 || (ml == 1 && (cp & 2))) perm |= 2;
  if (me == 2 || (me == 1 && (cp & 4))) perm |= 4;
  perm &= uint8_t(~inv_mask);
  if (!(perm & 1) || max < 20) return 0;
  uint8_t i = 0;
  const uint16_t v100 = uint16_t(batteryVolts() * 100.0f);
  out[i++] = 1;
  out[i++] = 116;  // voltage, 0.01 V
  out[i++] = uint8_t(v100 >> 8);
  out[i++] = uint8_t(v100);
  const int16_t t10 = int16_t(temperatureRead() * 10.0f);
  out[i++] = 1;
  out[i++] = 103;  // temperature, 0.1 °C
  out[i++] = uint8_t(uint16_t(t10) >> 8);
  out[i++] = uint8_t(t10);
  int32_t la, lo, al;
  uint32_t age;
  if ((perm & 2) && g_gps.state() == Gps::State::Fix && g_gps.lastPosition(la, lo, al, age)) {
    const bool rough = !strcmp(setting("meshcore_share_position", "off"), "approx.");
    int32_t lat4 = la / 1000, lon4 = lo / 1000;  // 0.0001 degree
    if (rough) {
      lat4 = lat4 / 100 * 100;  // 0.01 degree ≈ 1 km
      lon4 = lon4 / 100 * 100;
    }
    const int32_t alt = rough ? 0 : al * 100;
    out[i++] = 1;
    out[i++] = 136;  // GPS
    for (int32_t v : {lat4, lon4, alt}) {
      out[i++] = uint8_t(v >> 16);
      out[i++] = uint8_t(v >> 8);
      out[i++] = uint8_t(v);
    }
  }
  return i;
}

// --- Hooks for the MeshCore app (BLE) ---
static uint16_t bleBattMv() { return uint16_t(batteryVolts() * 1000.0f); }
static void bleSetName(const char* name) {
  g_store.set("meshcore_name", name);
  g_store.save();
  dm::DLOG.printf("[BLE] name set by the app: %s\n", name);
}
static void bleSetShare(bool on) {
  g_store.set("meshcore_share_position", on ? "exact" : "off");
  g_store.save();
  dm::DLOG.printf("[BLE] the app set Share position (MeshCore): %s\n", on ? "exact" : "off");
}
static bool bleShareOn() { return strcmp(setting("meshcore_share_position", "off"), "off") != 0; }
static void bleRadio(uint32_t& freq_khz, uint32_t& bw_hz, uint8_t& sf, uint8_t& cr, int8_t& dbm) {
  const LoRaProfile p = meshcoreFromSettings();
  freq_khz = p.freq_hz / 1000;
  bw_hz = p.bw_hz;
  sf = p.sf;
  cr = p.cr;
  dbm = g_hal ? g_hal->txPower() : 0;
}
// The app chooses a radio. The same as now: nothing. Otherwise: a preset with those values, or
// "custom radio values", is saved, and the T-Deck restarts (the scheduler reads the radio at start).
static int bleSetRadio(uint32_t freq_khz, uint32_t bw_hz, uint8_t sf, uint8_t cr) {
  if (freq_khz < 150000 || freq_khz > 960000 || sf < 5 || sf > 12 || cr < 5 || cr > 8 || bw_hz < 7000 ||
      bw_hz > 500000)
    return -1;
  auto near = [](uint32_t a, uint32_t b, uint32_t tol) { return (a > b ? a - b : b - a) <= tol; };
  const LoRaProfile cur = meshcoreFromSettings();
  if (near(cur.freq_hz / 1000, freq_khz, 1) && near(cur.bw_hz, bw_hz, 100) && cur.sf == sf && cur.cr == cr) {
    dm::DLOG.println("[BLE] the app's radio is the same as the T-Deck's - OK");
    return 0;
  }
  const mc::PresetInfo* match = nullptr;
  for (size_t i = 0; i < mc::presetCount() && !match; ++i) {
    const mc::PresetInfo& p = mc::presetAt(i);
    if (near(p.freq_hz / 1000, freq_khz, 1) && near(p.bw_hz, bw_hz, 100) && p.sf == sf && p.cr == cr) match = &p;
  }
  if (match) {
    g_store.set("meshcore_preset", match->title);
    g_store.set("meshcore_custom", "");
  } else {
    char v[48];
    snprintf(v, sizeof(v), "%lu,%lu,%u,%u", (unsigned long)freq_khz * 1000ul, (unsigned long)bw_hz,
             unsigned(sf), unsigned(cr));
    g_store.set("meshcore_custom", v);
  }
  g_store.save();
  dm::DLOG.printf("[BLE] new MeshCore radio from the app saved (%s) - restarting in 3 s\n",
                  match ? match->title : "custom radio values");
  g_restart_at = millis() + 3000;
  return 1;
}

// The MeshCore app's CLI commands for WiFi (the same texts as MeshCore's companion with WiFi).
// The app may read the password: the T-Deck must actively be paired with the phone (PIN) first
// (the user's decision 16 Nov 2026). We can remember several networks: "wifi.ssid" is the
// connected network, otherwise the first saved one; "set wifi.pwd" connects and remembers at once.
static char g_cli_ssid[33] = "";  // from "set wifi.ssid", until the password comes

static int cliWifiIdx() {
  if (g_wifi.state() == WifiMgr::State::Connected) {
    const int i = g_wifi.findKnown(g_wifi.ssid());
    if (i >= 0) return i;
  }
  return g_wifi.knownCount() > 0 ? 0 : -1;
}

static bool bleCli(const char* cmd, char* reply, size_t n) {
  if (!strncmp(cmd, "set wifi.ssid ", 14)) {
    snprintf(g_cli_ssid, sizeof(g_cli_ssid), "%s", cmd + 14);
    snprintf(reply, n, "> wifi.ssid is now %s (set wifi.pwd too)", g_cli_ssid);
    dm::DLOG.printf("[BLE] the app set the WiFi network \"%s\"\n", g_cli_ssid);
    return true;
  }
  if (!strncmp(cmd, "set wifi.pwd ", 13)) {
    char ssid[33];
    const int i = cliWifiIdx();
    snprintf(ssid, sizeof(ssid), "%s", g_cli_ssid[0] ? g_cli_ssid : (i >= 0 ? g_wifi.known(i).ssid : ""));
    if (!ssid[0]) {
      snprintf(reply, n, "> set wifi.ssid first");
      return true;
    }
    const int k = g_wifi.findKnown(ssid);
    const bool hidden = k >= 0 && g_wifi.known(k).hidden;
    if (!g_wifi.enabled()) g_wifi.setEnabled(true, true);
    g_wifi.connect(ssid, cmd + 13, hidden, true);  // remembers the network encrypted on SD
    g_cli_ssid[0] = 0;
    snprintf(reply, n, "> wifi.pwd updated");
    dm::DLOG.printf("[BLE] the app set the password for \"%s\" - connecting\n", ssid);
    return true;
  }
  if (!strcmp(cmd, "get wifi.pwd")) {
    const int i = cliWifiIdx();
    snprintf(reply, n, "> %s", i >= 0 ? g_wifi.known(i).pass : "");
    dm::DLOG.println("[BLE] the app read the WiFi password");
    return true;
  }
  if (!strcmp(cmd, "get wifi.ssid")) {
    const int i = cliWifiIdx();
    snprintf(reply, n, "> %s", i >= 0 ? g_wifi.known(i).ssid : "(not set)");
    return true;
  }
  if (!strcmp(cmd, "set wifi.clear")) {
    // As MeshCore: forget the WiFi setup (all saved networks with us).
    while (g_wifi.knownCount() > 0) {
      char s[33];
      snprintf(s, sizeof(s), "%s", g_wifi.known(0).ssid);
      if (!g_wifi.forget(s)) break;
    }
    g_cli_ssid[0] = 0;
    snprintf(reply, n, "> wifi config cleared");
    dm::DLOG.println("[BLE] the app forgot all WiFi networks");
    return true;
  }
  if (!strncmp(cmd, "set wifi.enabled ", 17)) {
    const bool on = atoi(cmd + 17) != 0;
    g_wifi.setEnabled(on, true);
    snprintf(reply, n, "> wifi.enabled is now %d", on ? 1 : 0);
    return true;
  }
  if (!strcmp(cmd, "get wifi.enabled")) {
    snprintf(reply, n, "> %d", g_wifi.enabled() ? 1 : 0);
    return true;
  }
  if (!strcmp(cmd, "get wifi.status")) {
    snprintf(reply, n, "%s", g_wifi.state() == WifiMgr::State::Connected ? "> connected" : "> disconnected");
    return true;
  }
  if (!strcmp(cmd, "get wifi.ip")) {
    if (g_wifi.state() == WifiMgr::State::Connected) {
      char ip[24];
      g_wifi.ipText(ip, sizeof(ip));
      snprintf(reply, n, "> %s", ip);
    } else {
      snprintf(reply, n, "> (not connected)");
    }
    return true;
  }
  if (!strcmp(cmd, "get name")) {
    snprintf(reply, n, "> %s", g_mc_node.nodeName());
    return true;
  }
  if (!strcmp(cmd, "board")) {
    snprintf(reply, n, "LilyGo T-Deck Plus (DualMesh)");
    return true;
  }
  return false;
}

// GPS from the app's Position Settings (saved as gps_enabled, as in the T-Deck's menu).
static int bleGpsGet() { return g_gps.enabled() ? 1 : 0; }
static bool bleGpsPos(double& lat, double& lon, double& alt) {
  int32_t la, lo, al;
  uint32_t age;
  if (g_gps.state() != Gps::State::Fix || !g_gps.lastPosition(la, lo, al, age)) return false;
  lat = la / 1e7;
  lon = lo / 1e7;
  alt = al;
  return true;
}
static void bleGpsSet(bool on) {
  g_gps.setEnabled(on);
  g_store.setInt("gps_enabled", on ? 1 : 0);
  g_store.save();
  dm::DLOG.printf("[BLE] the app set GPS %s%c", on ? "on" : "off", 10);
}

static void bleSavePin(const char* v);
static uint32_t blePin();
static void bleSetPathHash(uint8_t bytes) {  // from the MeshCore app (path hash mode + 1)
  char v[4];
  snprintf(v, sizeof(v), "%u", unsigned(bytes));
  g_store.set("meshcore_path_hash", v);
  g_store.save();
  mcPathHashApply();
}

static void bleSetPin(uint32_t pin) {  // from the MeshCore app
  char v[12];
  snprintf(v, sizeof(v), "%06lu", (unsigned long)pin);
  bleSavePin(pin ? v : "-");
}

static void restartAfterImport(uint32_t delay_ms);
static bool resetFromMenu();
// The MeshCore app's statistics: our scheduler's numbers for the MeshCore group.
static void bleRadioStats(uint32_t& recv, uint32_t& sent, uint32_t& errors, int16_t& noise) {
  recv = sent = errors = 0;
  noise = g_hal ? g_hal->noiseFloorDbm(g_mc_freq_hz) : 0;  // the app's "Noise Floor"
  if (!g_sched || g_mc_profile < 0) return;
  const int g = g_sched->groupOfProfile(uint8_t(g_mc_profile));
  if (g < 0) return;
  const GroupStats& gs = g_sched->stats().g[g];
  recv = gs.rx_ok;
  errors = gs.rx_bad;
  sent = g_mc_node.getNumSentFlood() + g_mc_node.getNumSentDirect();
}
// Factory reset from the app = "Reset DualMesh" (only /dualmesh/ on SD) + restart.
static bool bleFactoryReset() {
  if (!resetFromMenu()) return false;
  restartAfterImport(1000);
  return true;
}
static void startBle() {
  McCompanion::Hooks h;
  h.batt_mv = bleBattMv;
  h.set_name = bleSetName;
  h.set_share = bleSetShare;
  h.share_on = bleShareOn;
  h.position = mcAdvertPosition;
  h.radio = bleRadio;
  h.set_pin = bleSetPin;
  h.set_path_hash = bleSetPathHash;
  h.set_radio = bleSetRadio;
  h.restart = restartAfterImport;
  h.run_cli = bleCli;
  h.gps_get = bleGpsGet;
  h.gps_set = bleGpsSet;
  h.gps_pos = bleGpsPos;
  h.radio_stats = bleRadioStats;
  h.factory_reset = bleFactoryReset;
  h.telem_modes = telemModesByte;
  h.set_telem_modes = setTelemModesByte;
  g_companion.begin(&g_mc_node, &g_ble, h);
  const uint32_t pin = blePin();
  char name[48];
  snprintf(name, sizeof(name), "MeshCore-%s", g_mc_node.nodeName());
  const uint32_t heap0 = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
  g_ble.begin(name, pin);
  dm::DLOG.printf("[BLE] internal RAM: %lu KB free before, %lu KB after\n", (unsigned long)(heap0 / 1024),
                  (unsigned long)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024));
}

// ---- The Meshtastic app over Bluetooth (net/mt_phone.*) ----------------------------------
static void mtAppInfo(dm::MtPhone::Info& in) {
  snprintf(in.long_name, sizeof(in.long_name), "%s", g_mc_started ? g_mc_node.nodeName() : setting("meshcore_name", ""));
  snprintf(in.short_name, sizeof(in.short_name), "%s", setting("meshtastic_short_name", ""));
  const mt::RegionInfo* r = mt::regionByName(setting("meshtastic_region", "EU_868"));
  const mt::PresetInfo* p = mt::presetByName(setting("meshtastic_preset", ""));
  if (!r) r = mt::region(mt::Region::EU_868);
  if (!p) p = mt::preset(r->default_preset);
  in.region = int(r->id);
  in.preset = int(p->id);
  in.slot = g_store.getInt("meshtastic_slot", 0);
  in.hop_limit = 3;
  in.tx_power = g_store.getInt("meshtastic_tx_power", 22);
  in.tx_enabled = g_store.getInt("meshtastic_tx", 1) != 0;
  in.relay = strcmp(setting("meshtastic_relay", "off"), "off") != 0;
  in.position_secs = uint32_t(g_store.getInt("meshtastic_position_min", 30)) * 60u;
  in.nodeinfo_secs = uint32_t(g_store.getInt("meshtastic_nodeinfo_h", 3)) * 3600u;
  in.ble_pin = blePin();
}
static void mtAppSetOwner(const char* long_name, const char* short_name) {
  if (long_name && *long_name) {
    g_store.set("meshcore_name", long_name);
    if (g_mc_started) g_mc_node.setName(long_name);
  }
  if (short_name && *short_name) g_store.set("meshtastic_short_name", short_name);
  g_store.save();
  mtConfigure();
  menuReload();
  dm::DLOG.printf("[BLE] Meshtastic app: name \"%s\" (%s)\n", long_name, short_name);
}
static bool mtAppSetLora(int region, int preset, int hop, int pwr, int txe) {
  bool restart = false;
  if (region >= 0) {
    const mt::RegionInfo* r = mt::region(mt::Region(region));
    if (!r || !r->listed) return false;
    if (strcmp(setting("meshtastic_region", ""), r->name)) g_store.set("meshtastic_region", r->name), restart = true;
  }
  if (preset >= 0) {
    const mt::PresetInfo* p = mt::preset(mt::Preset(preset));
    if (!p) return false;
    const char* pn = mt::presetEnumName(p->id);
    if (strcmp(setting("meshtastic_preset", ""), pn)) g_store.set("meshtastic_preset", pn), restart = true;
  }
  if (pwr > 0 && pwr != g_store.getInt("meshtastic_tx_power", 22)) {
    g_store.setInt("meshtastic_tx_power", pwr > 22 ? 22 : pwr);
    restart = true;
  }
  if (txe >= 0) g_store.setInt("meshtastic_tx", txe ? 1 : 0);
  (void)hop;  // hop_limit is fixed at 3 (as Meshtastic's default)
  g_store.save();
  mtConfigure();
  menuReload();
  dm::DLOG.printf("[BLE] Meshtastic app: radio%s\n", restart ? " changed - restarting" : " unchanged");
  if (restart) restartAfterImport(2000);
  return true;
}
static void mtAppSetTime(uint32_t t) { wallclock::set(t, wallclock::App); }
static size_t mtAppPop(uint8_t* buf, size_t cap) { return g_mt_phone.pop(buf, cap); }
static void startMtApp() {
  dm::MtPhone::Hooks h;
  h.info = mtAppInfo;
  h.set_owner = mtAppSetOwner;
  h.set_lora = mtAppSetLora;
  h.set_time = mtAppSetTime;
  h.reboot = restartAfterImport;
  h.batt_mv = bleBattMv;
  g_mt_phone.begin(&g_mt_node, &g_chan_scan, &g_mt_ble, h);
  char name[24];
  snprintf(name, sizeof(name), "DualMesh_%04lx", (unsigned long)(dm::mt_tx::nodeNum() & 0xFFFF));
  g_mt_ble.begin(name, blePin(), mtAppPop);
  g_ble_ui.setMtApp(&g_mt_ble, name, blePin());  // the Bluetooth screen shows the Meshtastic app
  g_mt_app = true;
}

static bool mtSend(const uint8_t* data, size_t len) {
  if (!g_mt_txq || !g_radio_task || g_mt_profile < 0 || len == 0 || len > 255) return false;
  MtTxFrame f;
  f.len = uint8_t(len);
  memcpy(f.data, data, len);
  if (xQueueSend(g_mt_txq, &f, 0) != pdTRUE) return false;
  xTaskNotify(g_radio_task, kMtTxNotifyBit, eSetBits);
  return true;
}

// One SOS round (or cancellation): text + position on both networks.
static void sosSend(bool cancel) {
  int32_t la = 0, lo = 0, alt = 0;
  uint32_t age = 0;
  const bool have = g_gps.lastPosition(la, lo, alt, age);
  char pos[80];
  if (have) {
    char a[16], b[16];
    fmtDeg(la, a, sizeof(a));
    fmtDeg(lo, b, sizeof(b));
    if (age > 120)
      snprintf(pos, sizeof(pos), "Last known pos %s,%s (%lu min old)", a, b, (unsigned long)(age / 60));
    else
      snprintf(pos, sizeof(pos), "Pos %s,%s", a, b);
  } else {
    snprintf(pos, sizeof(pos), "Position unknown (no GPS fix)");
  }
  char hm[8];
  wallclock::formatHm(wallclock::now(), hm, sizeof(hm));
  char mc_text[150], mt_text[180];
  if (cancel) {
    snprintf(mc_text, sizeof(mc_text), "SOS stopped.");
    snprintf(mt_text, sizeof(mt_text), "SOS from %s stopped.", g_mc_node.nodeName());
  } else {
    snprintf(mc_text, sizeof(mc_text), "SOS! Need help. %s at %s", pos, hm);
    // \a (BEL) makes Meshtastic apps/nodes with alert notification make a sound.
    snprintf(mt_text, sizeof(mt_text), "\aSOS from %s! Need help. %s at %s",
             g_mc_node.nodeName(), pos, hm);
  }
  // MeshCore: Public + advert with position.
  if (g_mc_started && g_mc_radio.txEnabled()) {
    const bool ok = g_mc_node.sendPublic(mc_text, true);
    if (!cancel && have) g_mc_node.sendAdvert();
    dm::DLOG.dbg("[SOS] MeshCore Public: %s (%s)\n", mc_text, ok ? "queued" : "ERROR");
  } else {
    dm::DLOG.println("[SOS] MeshCore: sending is OFF (meshcore_tx) - not sent");
  }
  // Meshtastic: primary channel (text + Position), hop_limit 7.
  if (g_chan_scan.mtChannelCount() > 0) {
    const MtChannel& ch = g_chan_scan.mtChannel(0);
    uint8_t buf[255];
    size_t n = mt_tx::buildText(ch, mt_text, 7, buf, sizeof(buf));
    const bool ok = n && mtSend(buf, n);
    if (!cancel && have) {
      n = mt_tx::buildPosition(ch, la, lo, alt, wallclock::now(), 32, 7, buf, sizeof(buf));
      if (n) mtSend(buf, n);
    }
    dm::DLOG.dbg("[SOS] Meshtastic %s (!%08lx): %s (%s)\n", ch.name, (unsigned long)mt_tx::nodeNum(),
                    mt_text + (cancel ? 0 : 1), ok ? "queued" : "ERROR");
    Msg m;  // show the sent text in the Meshtastic conversation
    m.rx_ms = millis();
    m.ts = wallclock::now();
    m.net = 2;
    m.kind = Msg::ChannelOut;
    m.status = ok ? Msg::Queued : Msg::Failed;
    snprintf(m.conv, sizeof(m.conv), "%s", ch.conv);
    snprintf(m.peer, sizeof(m.peer), "%s", ch.name);
    snprintf(m.text, sizeof(m.text), "%s", mt_text + (cancel ? 0 : 1));
    g_msgs.push(m);
  }
}

static bool sosActive() { return g_sos; }

// Current GPS position (fix within 10 s)?
static bool sosFreshFix() {
  int32_t la, lo, alt;
  uint32_t age;
  return g_gps.state() == Gps::State::Fix && g_gps.lastPosition(la, lo, alt, age) && age < 10;
}

// SOS started (by the user or after a restart): turn on the GPS and wait for a fix.
static void sosBegin() {
  g_sos_start_ms = millis();
  if (!g_gps.enabled()) {
    g_sos_gps_auto = true;
    g_gps.setEnabled(true);
    dm::DLOG.println("[SOS] the GPS was off - turned on for SOS");
  }
  g_sos_wait_fix = !sosFreshFix();
  if (g_sos_wait_fix) dm::DLOG.println("[SOS] waiting for a GPS fix before the first broadcast (at most 3 min)");
}

static void sosSet(bool on) {
  if (on == g_sos) return;
  g_sos = on;
  g_store.setInt("sos_active", on ? 1 : 0);
  g_store.save();
  if (on) {
    g_sos_next_ms = millis();
    g_sos_rounds = 0;
    dm::DLOG.println("[SOS] ACTIVATED by the user");
    sosBegin();
  } else {
    dm::DLOG.printf("[SOS] stopped by the user after %lu rounds\n", (unsigned long)g_sos_rounds);
    g_sos_wait_fix = false;
    // "SOS stopped" only if an SOS has actually been sent (otherwise it confuses others;
    // seen 15 Nov 2026: stopped while waiting for a GPS fix, but the stop message was sent).
    if (g_sos_rounds > 0) sosSend(true);
    else dm::DLOG.println("[SOS] no SOS was sent yet - no stop message");
    if (g_sos_gps_auto) {  // the GPS was off before SOS: turn it off again
      g_sos_gps_auto = false;
      g_gps.setEnabled(g_store.getInt("gps_enabled", 1) != 0);
    }
  }
}

static uint32_t sosPeriodMs() {
  long m = g_store.getInt("sos_interval_min", 5);
  if (m < 2) m = 2;
  if (m > 60) m = 60;
  return uint32_t(m) * 60000u;
}

static void sosTick() {
  if (!g_sos || !g_ready) return;
  if (g_sos_wait_fix) {
    if (sosFreshFix()) {
      dm::DLOG.printf("[SOS] GPS fix after %lu s - sending\n", (unsigned long)((millis() - g_sos_start_ms) / 1000));
    } else if (millis() - g_sos_start_ms >= kSosFixWaitMs) {
      dm::DLOG.println("[SOS] no GPS fix after 3 min - sending without a current position");
    } else {
      return;
    }
    g_sos_wait_fix = false;  // the first round: now (or after the calibration at restart)
  }
  if (int32_t(millis() - g_sos_next_ms) < 0) return;
  g_sos_next_ms = millis() + sosPeriodMs();
  ++g_sos_rounds;
  dm::DLOG.printf("[SOS] round %lu\n", (unsigned long)g_sos_rounds);
  sosSend(false);
}

static const char* sosStatusText() {
  static char t[48];
  if (!g_sos) return nullptr;
  if (g_sos_wait_fix) {
    const uint32_t s = (millis() - g_sos_start_ms) / 1000;
    snprintf(t, sizeof(t), "SOS: waiting for GPS fix (%lu:%02lu)", (unsigned long)(s / 60),
             (unsigned long)(s % 60));
    return t;
  }
  const int32_t left = int32_t(g_sos_next_ms - millis()) / 1000;
  snprintf(t, sizeof(t), "SOS ACTIVE: %lu rounds, next in %ld:%02ld", (unsigned long)g_sos_rounds,
           long(left > 0 ? left / 60 : 0), long(left > 0 ? left % 60 : 0));
  return t;
}

// ------------------------------------------------------------ screen
// Status as LVGL rows (Settings > Status): uptime/power and radio at the top, then
// scheduler, WiFi, GPS, a section per network (MeshCore first) and the node. The panel scrolls the list.
static void statusView(dm::PanelView& v) {
  using dm::PanelRow;
  const uint32_t now = millis();
  const uint32_t up = now / 1000;
  char logtxt[16];
  if (dm::DLOG.active()) snprintf(logtxt, sizeof(logtxt), "log %04d", dm::DLOG.fileNo());
  else snprintf(logtxt, sizeof(logtxt), "SD %.8s", g_spi_ok ? g_store.status() : "SPI ERROR");
  const float bat = batteryVolts();
  snprintf(v.status, sizeof(v.status), "Up %lu:%02lu:%02lu   %s   %.2f V %s", (unsigned long)(up / 3600),
           (unsigned long)(up / 60 % 60), (unsigned long)(up % 60), logtxt, bat, usbText(usbSource()));
  v.status_fg = (g_spi_ok && dm::DLOG.active() && bat >= 3.5f) ? color::White : color::Yellow;
  char hm[8];
  wallclock::formatHm(wallclock::now(), hm, sizeof(hm));
  if (wallclock::valid()) snprintf(v.status3, sizeof(v.status3), "%s", hm);

  const int st = g_boot.stage;
  if (st == 0 || st == 2) {
    snprintf(v.status2, sizeof(v.status2), "Radio: %s",
             st == 2 ? "ERROR at start" : (now > 8000 ? "not responding" : "starting ..."));
    return;
  }
  const bool sync_ok = g_boot.sync_mc == expectedSyncReg(mc::kSyncWord) &&
                       g_boot.sync_mt == expectedSyncReg(mt::kSyncWord);
  snprintf(v.status2, sizeof(v.status2), "Radio %s   sync %s   switch %lu us   %d dBm",
           g_boot.errors_after ? "ERROR" : "OK", sync_ok ? "OK" : "ERROR", (unsigned long)g_boot.retune_us,
           g_hal ? g_hal->txPower() : 0);

  if (g_sos) v.add(PanelRow::Header, color::Red, g_sos_wait_fix ? "SOS: waiting for GPS fix, then sending"
                                                                 : "SOS ACTIVE: hold trackball 5 s to stop");
  const Settle settle = (g_sched && st == 3) ? g_sched->settleState() : Settle::Calibrating;
  {
    char t[40];
    snprintf(t, sizeof(t), "%s%s%s", st == 3 ? "running" : (st == 4 ? "ERROR" : "starting ..."),
             st == 3 && settle != Settle::Stable ? ", " : "", st == 3 && settle != Settle::Stable ? settleText(settle) : "");
    v.add(PanelRow::Info, color::Gray, "Scheduler",
          st == 3 ? (settle == Settle::Stable ? color::Green : color::Yellow) : (st == 4 ? color::Red : color::Yellow),
          "%s", t);
  }
  if (g_wifi.state() == WifiMgr::State::Connected) v.info("WiFi", "%.30s", g_wifi.ssid());
  else v.add(PanelRow::Info, color::Gray, "WiFi", color::Gray, "%s", g_wifi.enabled() ? "not connected" : "off");
  const Gps::State gs = g_gps.state();
  if (gs == Gps::State::Fix) v.info("GPS", "%u satellites", g_gps.fix().sats);
  else v.add(PanelRow::Info, color::Gray, "GPS", color::Gray, "%s",
             gs == Gps::State::Off ? "off" : (gs == Gps::State::NoFix ? "searching" : "?"));
  if (!g_sched || st != 3) return;

  const SchedulerStats s = g_sched->stats();
  for (int n = 1; n >= 0; --n) {  // MeshCore always before Meshtastic (the user's principle)
    const char* name = n ? "MeshCore" : "Meshtastic";
    if (!(n ? g_mc_on : g_mt_on)) {
      char t[48];
      snprintf(t, sizeof(t), "%s: turned off (Settings)", name);
      v.add(PanelRow::Header, color::Dim, t);
      continue;
    }
    for (size_t g = 0; g < g_sched->groupCount() && g < 2; ++g) {
      const GroupPlan& p = g_sched->plan(g);
      if (((p.net_mask & netBit(NetId::MeshCore)) ? 1 : 0) != n) continue;
      const GroupStats& a = s.g[g];
      const LoRaProfile& r = p.rx;
      char t[48];
      snprintf(t, sizeof(t), "%s   %s", name, g_radio_desc[n]);
      v.add(PanelRow::Header, n ? color::LightBlue : color::Green, t);
      v.info("Radio", "%.3f MHz, BW %.1f, SF%u, CR4/%u", r.freq_hz / 1e6, r.bw_hz / 1000.0, r.sf, r.cr);
      const double noise = a.cads ? 100.0 * a.noise / a.cads : 0.0;
      v.add(PanelRow::Info, color::Gray, "Activity", noise > 0.5 ? color::Yellow : color::White,
            "CAD %lu, packets %lu, noise %.1f%%", (unsigned long)a.cads, (unsigned long)a.rx_ok, noise);
      if (g_last[n].t_ms) {
        const uint32_t ago = (now - g_last[n].t_ms) / 1000;
        char ta[12];
        if (ago < 120) snprintf(ta, sizeof(ta), "%lu s", (unsigned long)ago);
        else if (ago < 7200) snprintf(ta, sizeof(ta), "%lu min", (unsigned long)(ago / 60));
        else snprintf(ta, sizeof(ta), "%lu t", (unsigned long)(ago / 3600));
        v.info("Last heard", "%d dBm, %.1f dB, %s ago", g_last[n].rssi, g_last[n].snr_q4 / 4.0, ta);
      } else {
        v.add(PanelRow::Info, color::Gray, "Last heard", color::Gray, "no packets yet");
      }
    }
  }
  v.add(PanelRow::Header, color::Gold, "Node and sending");
  if (g_mc_started) {
    const McNodeStats& ms = g_mc_node.nodeStats();
    v.info("MeshCore-node", "%.20s", g_mc_node.nodeName());
    v.info("Contacts / messages", "%d / channel %lu, DM %lu", g_mc_node.contactCount(),
           (unsigned long)ms.channel_msgs, (unsigned long)ms.direct_msgs);
  }
  v.add(PanelRow::Info, color::Gray, "Sent / watchdog", s.watchdog ? color::Yellow : color::White, "%lu / %lu%s",
        (unsigned long)s.tx_ok, (unsigned long)s.watchdog, g_hourly_test ? " (test message on)" : "");
  v.add(PanelRow::Info, color::Gray, "Largest gap MT/MC", s.early_abort_active ? color::White : color::Yellow,
        "%.0f / %.0f ms", s.g[0].max_gap_us / 1000.0, s.g[1].max_gap_us / 1000.0);
}

// The bug report page (docs/rapport/) sends 'I' and reads the block between the markers.
// Only version, boot, uptime and crash addresses: nothing that needs scrubbing.
static void printReportHeader() {
  dm::diag::CrashSummary c;
  const bool crash = dm::crashinfo::read(c);
  char line[96], bt[400];
  dm::diag::formatCrashLine(c, line, sizeof(line));
  dm::diag::formatBacktrace(c, bt, sizeof(bt), true);
  dm::DLOG.printf("\n=== DMREPORT ===\nversion %s (%s)\nboard T-Deck Plus\nboot %s (%s)\n"
                  "uptime %lu s\ncrash %s\n",
                  DM_FW_VERSION, DM_GIT_REV, dm::crashinfo::resetCode(), resetReasonText(),
                  (unsigned long)(millis() / 1000), line);
  if (crash) {
    dm::DLOG.printf("backtrace %s\nelf %s (%s build)\n", bt, c.elf,
                    dm::crashinfo::fromOtherBuild(c) ? "OTHER" : "same");
  }
  dm::DLOG.printf("sd %s, logfile %s\n=== DMREPORT-END ===\n", dm::DLOG.active() ? "yes" : "no",
                  dm::DLOG.active() ? dm::DLOG.fileName() : "-");
}

// The settings in the debug log (wish 29 Nov 2026), so a bug report shows them without having to ask.
// Free text and secrets are never written: names, channel names, servers, user names, passwords, PINs,
// keys, the test message, conversation ids and file names only show as "(set)" or "(empty)". Positions
// and WiFi networks are not in settings.ini (the WiFi list is a separate encrypted file).
static bool settingIsPrivate(const char* k) {
  static const char* const kPrivate[] = {"meshcore_name", "meshtastic_short_name", "meshtastic_channel",
                                         "meshtastic_data_channel", "meshcore_test_text", "ntp_server",
                                         "mqtt_broker", "mqtt_root", "test_conv", "track_rec"};
  for (const char* p : kPrivate)
    if (!strcmp(k, p)) return true;
  const size_t n = strlen(k);
  auto ends = [&](const char* s) { const size_t m = strlen(s); return n >= m && !strcmp(k + n - m, s); };
  // Anything that looks like a secret or personal data by its name (also future settings).
  return ends("_pass") || ends("_pin") || ends("_key") || ends("_user") || ends("_token") || strstr(k, "name") ||
         strstr(k, "ssid") || strstr(k, "password");
}

static void logSettings(const char* why) {
  if (!dm::DLOG.debug()) return;
  dm::DLOG.dbg("[SETTINGS] %s (%u entries; private values hidden):\n", why, unsigned(g_store.count()));
  char line[170];
  size_t len = 0;
  for (size_t i = 0; i < g_store.count(); ++i) {
    const char* k = g_store.keyAt(i);
    const char* v = g_store.valueAt(i);
    char item[96];
    if (settingIsPrivate(k)) snprintf(item, sizeof(item), "%s=%s", k, *v ? "(set)" : "(empty)");
    else snprintf(item, sizeof(item), "%s=%.60s", k, v);
    const size_t il = strlen(item);
    if (len && len + 2 + il >= sizeof(line) - 16) {
      dm::DLOG.dbg("[SETTINGS] %s\n", line);
      len = 0;
    }
    len = dm::appendf(line, sizeof(line), len, "%s%s", len ? ", " : "", item);
  }
  if (len) dm::DLOG.dbg("[SETTINGS] %s\n", line);
}

// ------------------------------------------------------------ Arduino
static void startSdLog() {
  dm::DLOG.begin(g_store.mounted());
  // The version is in every log file, so the bug report page can find it in a log from the SD card.
  dm::DLOG.printf("[LOG] DualMesh %s (%s)\n", DM_FW_VERSION, DM_GIT_REV);
  dm::DLOG.printf("[LOG] debug log %s (Settings > System > Debug log)\n", dm::DLOG.debug() ? "on" : "off");
  if (dm::DLOG.active())
    dm::DLOG.printf("[LOG] logging to SD: %s (boot: %s)\n", dm::DLOG.fileName(),
                    resetReasonText());
  else
    dm::DLOG.println("[LOG] no SD card - logging only to USB");
}

// Settings that take effect at once (without a restart).
static AppUi::Settings uiSettingsFromStore() {
  AppUi::Settings us;
  us.sensitivity = uint8_t(g_store.getInt("trackball_sensitivity", 5));
  us.invert_x = g_store.getInt("trackball_invert_x", 0) != 0;
  us.invert_y = g_store.getInt("trackball_invert_y", 0) != 0;
  us.click_delay_ms = uint16_t(g_store.getInt("trackball_click_delay_ms", 150));
  us.deadzone = uint8_t(g_store.getInt("trackball_deadzone", 3));
  us.map_sensitivity = uint8_t(g_store.getInt("map_sensitivity", 5));
  us.kb_backlight = uint8_t(g_store.getInt("keyboard_backlight", 127));
  us.kb_backlight_timeout_s = uint16_t(g_store.getInt("keyboard_backlight_timeout_s", 10));
  us.screen_timeout_s = uint16_t(g_store.getInt("screen_timeout_s", 20));
  us.screen_timeout_on_usb = g_store.getInt("screen_timeout_usb", 0) != 0;
  us.screen_brightness = uint8_t(g_store.getInt("screen_brightness", 16));
  us.usb_connected = usbConnected;
  return us;
}

static Touch::Orientation touchFromStore() {
  Touch::Orientation to;
  to.swap_xy = g_store.getInt("touch_swap_xy", 1) != 0;
  to.invert_x = g_store.getInt("touch_invert_x", 0) != 0;
  to.invert_y = g_store.getInt("touch_invert_y", 1) != 0;
  return to;
}

// Called by the menu after Save: apply everything that can be applied without a restart.
// (g_store.get is used directly, so it also works without an SD card until a restart.)
// The name of our Meshtastic primary channel: the channel name, otherwise the preset name (e.g. "LongFast").
static const char* mtPrimaryName() {
  const char* ch = setting("meshtastic_channel", "");
  if (ch && *ch) return ch;
  const mt::PresetInfo* p = mt::presetByName(setting("meshtastic_preset", "LONG_FAST"));
  return p ? p->name : "LongFast";
}

// The test message: text and interval from settings.ini.
static void loadTestSettings() {
  const char* t = g_store.get("meshcore_test_text");
  snprintf(g_test_text, sizeof(g_test_text), "%s", t && *t ? t : kTestText);
  long min = g_store.getInt("meshcore_test_interval_min", 15);
  if (min < 2) min = 2;
  if (min > 1440) min = 1440;
  g_test_period_ms = uint32_t(min) * 60000u;
}

// Airtime (ms) of a MeshCore channel message "name: text" with the current radio:
// header + path_len + channel hash + 2 byte MAC + encrypted (time 4 + flags 1 + text),
// rounded up to whole AES blocks (16 bytes).
static uint32_t testAirtimeMs(const char* text, const char* name) {
  const size_t plain = 5 + strlen(name) + 2 + strlen(text);
  const size_t len = 2 + 1 + 2 + (plain + 15) / 16 * 16;
  const LoRaProfile p = meshcoreFromSettings();
  return (phy::airtimeUs(p, uint16_t(len > 255 ? 255 : len)) + 999) / 1000;
}

// The MeshCore channel's index for a conversation id (mcc_...), -1 = none.
static int mcChannelForConv(const char* conv) {
  if (!g_mc_started || strncmp(conv, "mcc_", 4)) return -1;
  for (int i = 0; i < 40; ++i) {
    ChannelDetails d;
    if (!g_mc_node.channelAt(i, d) || !d.name[0]) continue;
    char id[20];
    McNode::channelConvId(d.channel, id, sizeof(id));
    if (!strcmp(id, conv)) return i;
  }
  return -1;
}

// The Meshtastic channel's index for a conversation id (mtc_...), -1 = none.
static int mtChannelForConv(const char* conv) {
  if (strncmp(conv, "mtc_", 4)) return -1;
  for (int i = 0; i < g_chan_scan.mtChannelCount(); ++i)
    if (!strcmp(g_chan_scan.mtChannel(i).conv, conv)) return i;
  return -1;
}

// Private conversation: a DM, or a channel with its own secret key (not MeshCore's Public or
// #hashtag channels, not a Meshtastic channel with the default key or a 1-byte key).
static bool convIsPrivate(const char* conv) {
  if (!conv || !conv[0]) return false;
  if (!strncmp(conv, "mcd_", 4) || !strncmp(conv, "mtd_", 4)) return true;
  const int mc = mcChannelForConv(conv);
  if (mc > 0) {
    ChannelDetails d;
    return g_mc_node.channelAt(mc, d) && d.name[0] != '#';
  }
  const int mt = mtChannelForConv(conv);
  if (mt >= 0) {
    const dm::MtChannel& ch = g_chan_scan.mtChannel(mt);
    return ch.klen > 0 && strlen(ch.psk_b64) > 4;
  }
  return false;
}

// Send a text to a conversation from its id (used by the test message).
static bool sendToConv(const char* conv, const char* text) {
  const int mc = mcChannelForConv(conv);
  if (mc >= 0) return g_mc_radio.txEnabled() && g_mc_node.sendChannel(mc, text, true);
  if (!strncmp(conv, "mcd_", 4) && g_mc_started && strlen(conv) >= 16) {
    uint8_t pre[6];
    for (int b = 0; b < 6; ++b) {
      char hx[3] = {conv[4 + 2 * b], conv[5 + 2 * b], 0};
      pre[b] = uint8_t(strtoul(hx, nullptr, 16));
    }
    ContactInfo* c = g_mc_node.lookupContactByPubKey(pre, 6);
    return c && g_mc_radio.txEnabled() && g_mc_node.sendDirect(*c, text);
  }
  const int mt = mtChannelForConv(conv);
  if (mt >= 0) return g_mt_node.sendText(mt, text);
  if (!strncmp(conv, "mtd_", 4)) return g_mt_node.sendDm(uint32_t(strtoul(conv + 4, nullptr, 16)), text) > 0;
  return false;
}

// The gear menu: is the test message turned on in this conversation?
static bool testOnConv(const char* conv) { return g_hourly_test && conv && !strcmp(conv, g_test_conv); }

// Turn the test message on/off in a conversation. 1 = on, 0 = off, -1 = not allowed (not private).
static int testToggleConv(const char* conv) {
  if (testOnConv(conv)) {
    g_hourly_test = false;
    g_store.setInt("meshcore_hourly_test", 0);
    g_store.save();
    dm::DLOG.printf("[TEST] test message OFF (%s)\n", conv);
    return 0;
  }
  if (!convIsPrivate(conv)) {
    dm::DLOG.printf("[TEST] test message rejected in %s: only a DM or private channel\n", conv ? conv : "-");
    return -1;
  }
  snprintf(g_test_conv, sizeof(g_test_conv), "%s", conv);
  g_hourly_test = true;
  g_test_reply = false;
  g_next_test_ms = millis();  // the first one at once
  g_store.set("test_conv", g_test_conv);
  g_store.setInt("meshcore_hourly_test", 1);  // survives a restart
  g_store.save();
  dm::DLOG.printf("[TEST] test message ON in %s\n", g_test_conv);
  return 1;
}

// Check before Save: the test message may use at most 10 % airtime (EU 869.4-869.65 MHz).
static const char* onMenuCheck(const SettingsUi& ui) {
  static char note[48];
  const char* t = ui.edited("meshcore_test_text");
  const char* n = ui.edited("meshcore_name");
  const uint32_t air = testAirtimeMs(t && *t ? t : kTestText, n && *n ? n : g_mc_node.nodeName());
  const long min = strtol(ui.edited("meshcore_test_interval_min"), nullptr, 10);
  const uint32_t need_s = (10 * air + 999) / 1000;  // 10 % => period >= 10 x airtime
  if (min * 60 < long(need_s)) {
    snprintf(note, sizeof(note), "Test: at least %lu min (10%% airtime)",
             (unsigned long)((need_s + 59) / 60));
    return note;
  }
  // MeshCore recommends rare flood adverts (repeaters: at least 3 h): they fill the whole network.
  if (!strcmp(ui.edited("meshcore_enabled"), "0") && !strcmp(ui.edited("meshtastic_enabled"), "0"))
    return "At least one network must be turned on";
  const long fh = strtol(ui.edited("meshcore_advert_flood_h"), nullptr, 10);
  if (fh > 0 && fh < 3) return "Flood advert: off or at least 3 h";
  return nullptr;
}

// Actions from the settings menu (run right after two clicks).
static const char* onMenuAction(const char* key) {
  static char note[48];
  if (strcmp(key, ">advert_local") == 0 || strcmp(key, ">advert_flood") == 0) {
    if (!g_mc_started) return "MeshCore is not running";
    if (!g_mc_radio.txEnabled()) return "\"Allow send\" is off (MeshCore)";
    const bool flood = key[8] == 'f';
    double la, lo;
    const bool pos = mcAdvertPosition(la, lo);
    if (!g_mc_node.sendAdvertMode(flood)) return "Advert could not be sent";
    snprintf(note, sizeof(note), "%s advert sent (%s position)", flood ? "Flood" : "Local",
             pos ? "with" : "without");
    return note;
  }
  if (strcmp(key, "!clear_chat") == 0) {
    if (!g_msgs.openId()[0]) return "No open chat";
    g_msgs.clear(g_msgs.openId());
    snprintf(note, sizeof(note), "Cleared: %.30s", g_msgs.openTitle());
    return note;
  }
  if (strcmp(key, "!clear_channels") == 0) {
    const int n = g_msgs.clearPrefix("mcc_") + g_msgs.clearPrefix("mtc_");
    snprintf(note, sizeof(note), "All channel chats cleared (%d files)", n);
    return note;
  }
  if (strcmp(key, ">status") == 0) {
    g_ui.openStatus();
    return nullptr;
  }
  if (strcmp(key, ">wifi") == 0) {
    g_ui.openPanel(&g_wifi_ui);
    return nullptr;
  }
  if (strcmp(key, ">profile_export") == 0 || strcmp(key, ">profile_import") == 0) {
    if (key[9] == 'i') g_profile_ui.openImport();
    else g_profile_ui.openExport();
    g_ui.openPanel(&g_profile_ui);
    return nullptr;
  }
  if (strcmp(key, ">colors") == 0) {
    g_ui.openPanel(&g_colors_ui);
    return nullptr;
  }
  if (strcmp(key, ">telem_contacts") == 0) {
    g_ui.openPanel(&g_perms_ui);
    return nullptr;
  }
  if (strcmp(key, ">reset") == 0) {
    g_ui.openPanel(&g_reset_ui);
    return nullptr;
  }
  if (strcmp(key, ">nvs") == 0) {
    g_ui.openPanel(&g_nvs_ui);
    return nullptr;
  }
  if (strcmp(key, ">crypto") == 0) {
    g_ui.openPanel(&g_crypto_ui);
    return nullptr;
  }
  if (strcmp(key, ">gps") == 0) {
    g_ui.openPanel(&g_gps_ui);
    return nullptr;
  }
  if (strcmp(key, ">mqtt") == 0) {
    g_ui.openPanel(&g_mqtt_ui);
    return nullptr;
  }
  if (strcmp(key, ">about") == 0) {
    char mc[32] = "", mt[16] = "";
    if (g_mc_started) {
      const uint8_t* k = g_mc_node.selfPubKey();
      snprintf(mc, sizeof(mc), "%02x%02x%02x%02x%02x%02x...", k[0], k[1], k[2], k[3], k[4], k[5]);
    }
    if (g_mt_on) snprintf(mt, sizeof(mt), "!%08lx", (unsigned long)dm::mt_tx::nodeNum());
    g_about_ui.setIds(mc, mt);
    g_ui.openPanel(&g_about_ui);
    return nullptr;
  }
  if (strcmp(key, ">report") == 0) {
    g_ui.openPanel(&g_report_ui);
    return nullptr;
  }
  if (strcmp(key, ">dl_keyboards") == 0 || strcmp(key, ">dl_lang") == 0 || strcmp(key, ">dl_maps") == 0 ||
      strcmp(key, ">ota") == 0) {
    if (WiFi.status() != WL_CONNECTED) return "Needs WiFi (Settings > WiFi)";
    if (key[1] == 'o') g_ui.openPanel(&g_ota_ui);
    else if (key[4] == 'k') g_ui.openPanel(&g_dl_kbd);
    else if (key[4] == 'l') g_ui.openPanel(&g_dl_lang);
    else g_ui.openPanel(&g_dl_maps);
    return nullptr;
  }
  if (strcmp(key, ">ble") == 0) {
    g_ui.openPanel(&g_ble_ui);
    return nullptr;
  }
  if (strcmp(key, "!usb_disk") == 0) {
    if (g_store.state() == SdState::NoCard) return "No SD card";
    enterUsbDisk("the menu");  // does not return
  }
  if (strcmp(key, "!okapi_fetch") == 0) {  // geocaches from Opencaching around us
    double lat = g_map.centerLat(), lon = g_map.centerLon();
    int32_t la, lo, al;
    uint32_t age;
    if (g_gps.lastPosition(la, lo, al, age) && age < 600) lat = la / 1e7, lon = lo / 1e7;
    const int radius = int(g_store.getInt("okapi_radius_km", 10));
    if (dm::okapi::start(setting("okapi_site", "www.opencaching.de"), setting("okapi_key", ""), lat, lon, radius)) {
      return "Fetching caches from Opencaching ...";
    }
    dm::okapi::poll(note, sizeof(note));  // the error (missing key/WiFi)
    return note;
  }
  if (strcmp(key, "!clear_log") == 0) {
    const int n = dm::DLOG.clearAll();
    if (n < 0) return "No SD card: no log to clear";
    dm::DLOG.printf("[LOG] the log was cleared from the menu (%d files deleted), new file %s\n", n,
                    dm::DLOG.fileName());
    snprintf(note, sizeof(note), "Log cleared: %d files deleted", n);
    return note;
  }
  return "Unknown action";
}

// ---------- MQTT bridge (phase 6) ----------
static constexpr const char* kMqttFile = "/sd/dualmesh/mqtt.txt";  // SECRET: the broker's password

static void mqttLoadPass(char* out, size_t n) {
  out[0] = 0;
  FILE* f = dm::sdcrypt::openRead(kMqttFile);
  if (!f) return;
  char line[200];
  while (fgets(line, sizeof(line), f)) {
    line[strcspn(line, "\r\n")] = 0;
    if (!strncmp(line, "pass=", 5)) snprintf(out, n, "%s", line + 5);
  }
  dm::sdcrypt::closeRead(f);
}

// ---------- Bluetooth PIN (secret, /sd/dualmesh/ble.txt) ----------
static constexpr const char* kBleFile = "/sd/dualmesh/ble.txt";

static uint32_t blePin() {
  uint32_t pin = 123456;
  if (FILE* f = dm::sdcrypt::openRead(kBleFile)) {
    char line[48];
    while (fgets(line, sizeof(line), f))
      if (!strncmp(line, "pin=", 4) && atol(line + 4) > 0) pin = uint32_t(atol(line + 4));
    dm::sdcrypt::closeRead(f);
  }
  return pin;
}

// "" = keep, "-" = default (delete), otherwise exactly 6 digits.
static void bleSavePin(const char* v) {
  if (!v[0]) return;
  const bool del = !strcmp(v, "-");
  if (!del && (strlen(v) != 6 || strspn(v, "0123456789") != 6)) {
    dm::DLOG.println("[BLE] PIN not saved: must be 6 digits");
    return;
  }
  FILE* f = dm::sdcrypt::openWrite();
  if (!f) return;
  fprintf(f, "; DualMesh Bluetooth (SECRET)\n");
  if (!del) fprintf(f, "pin=%s\n", v);
  const bool ok = dm::sdcrypt::commit(f, kBleFile);
  dm::DLOG.printf("[BLE] PIN %s (%s, applies after a restart)\n", del ? "reset" : "saved encrypted",
                  ok ? "OK" : "ERROR");
}

// Older firmware had the PIN in settings.ini: move it to the encrypted file, and
// overwrite the old copy (settings.bak), so it cannot be read on the card.
static void bleMigratePin() {
  const char* old = setting("ble_pin", "");
  if (!old[0] || !g_store.mounted() || dm::sdcrypt::locked()) return;
  char v[12];
  snprintf(v, sizeof(v), "%s", old);
  bleSavePin(v);
  g_store.set("ble_pin", "");
  g_store.save();
  dm::sdcrypt::shred("/sd/dualmesh/settings.bak");
  dm::DLOG.println("[BLE] PIN moved from settings.ini to an encrypted file");
}

// Secret settings from Settings/the monitor: saved encrypted (never in settings.ini).
static void mqttSecret(const char* key, const char* value) {
  if (!strcmp(key, "ble_pin")) {
    bleSavePin(value);
    return;
  }
  if (strcmp(key, "mqtt_pass") != 0) return;
  if (!g_store.mounted()) {
    dm::DLOG.println("[MQTT] no SD card: the password cannot be saved");
    return;
  }
  const bool del = !strcmp(value, "-");
  FILE* f = dm::sdcrypt::openWrite();
  if (!f) return;
  fprintf(f, "; DualMesh MQTT (SECRET)\n");
  if (!del) fprintf(f, "pass=%s\n", value);
  const bool ok = dm::sdcrypt::commit(f, kMqttFile);
  dm::DLOG.printf("[MQTT] password %s (%s)\n", del ? "deleted" : "saved encrypted", ok ? "OK" : "ERROR");
}

static void mqttApply() {
  dm::MqttBridge::Config c;
  c.enabled = g_store.getInt("mqtt_enabled", 0) != 0;
  snprintf(c.uri, sizeof(c.uri), "%s", setting("mqtt_broker", ""));
  snprintf(c.user, sizeof(c.user), "%s", setting("mqtt_user", ""));
  mqttLoadPass(c.pass, sizeof(c.pass));
  snprintf(c.root, sizeof(c.root), "%s", setting("mqtt_root", ""));
  c.tx_allowed = g_store.getInt("mqtt_tx", 0) != 0;
  long sm = g_store.getInt("mqtt_status_min", 5);
  c.status_min = uint16_t(sm < 0 ? 0 : (sm > 1440 ? 1440 : sm));
  g_mqtt.configure(c);
}

// <root>/status: name, power, GPS fix, networks and (only if allowed) position.
static void mqttStatus(char* out, size_t n) {
  char name[96];
  dm::MqttBridge::jsonEscape(g_mc_started ? g_mc_node.nodeName() : setting("meshcore_name", ""), name,
                             sizeof(name));
  int k = snprintf(out, n,
                   "\"name\":\"%s\",\"batt_v\":%.2f,\"usb\":%s,\"gps_fix\":%s,\"meshcore\":%s,"
                   "\"meshtastic\":%s",
                   name, batteryVolts(), usbConnected() ? "true" : "false",
                   g_gps.state() == Gps::State::Fix ? "true" : "false", g_mc_on ? "true" : "false",
                   g_mt_on ? "true" : "false");
  double lat, lon;
  if (k > 0 && size_t(k) < n && g_gps.state() == Gps::State::Fix && positionFor("mqtt_share_position", lat, lon))
    snprintf(out + k, n - k, ",\"lat\":%.5f,\"lon\":%.5f", lat, lon);
}

static int hexVal(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

// Sending from MQTT (only when "Allow send from MQTT" is on; the bridge limits the pace).
static bool mqttTx(const char* net, bool dm, const char* target, const char* text, char* err, size_t en) {
  auto fail = [&](const char* m) {
    snprintf(err, en, "%s", m);
    return false;
  };
  if (!strcmp(net, "meshcore")) {
    if (!g_mc_started) return fail("MeshCore is turned off");
    if (!g_mc_radio.txEnabled()) return fail("MeshCore: sending is off");
    if (!dm) {
      const int n = g_mc_node.channelCount();
      for (int i = 0; i < n; ++i) {
        ChannelDetails cd;
        if (!g_mc_node.channelAt(i, cd) || !cd.name[0]) continue;
        if (!strcasecmp(cd.name, target) || (cd.name[0] == '#' && !strcasecmp(cd.name + 1, target)))
          return g_mc_node.sendChannel(i, text) ? true : fail("could not be queued");
      }
      return fail("unknown MeshCore channel");
    }
    // Recipient: hex prefix of the public key (at least 4 hex) or the contact's name.
    ContactInfo* c = nullptr;
    const size_t hl = strlen(target);
    bool hex = hl >= 4 && hl <= 64 && hl % 2 == 0;
    for (size_t i = 0; hex && i < hl; ++i) hex = hexVal(target[i]) >= 0;
    if (hex) {
      uint8_t pk[32];
      for (size_t i = 0; i < hl / 2; ++i) pk[i] = uint8_t(hexVal(target[2 * i]) * 16 + hexVal(target[2 * i + 1]));
      c = g_mc_node.lookupContactByPubKey(pk, int(hl / 2));
    }
    if (!c) {
      ContactInfo ci;
      // All slots: getNumContacts() subtracts MeshCore's 8 anonymous slots, but
      // getContactByIdx() counts them (the last 8 contacts were otherwise never found).
      for (int i = 0; i < g_mc_node.getTotalContactSlots(); ++i)
        if (g_mc_node.getContactByIdx(uint32_t(i), ci) && ci.name[0] && !strcasecmp(ci.name, target)) {
          c = g_mc_node.lookupContactByPubKey(ci.id.pub_key, PUB_KEY_SIZE);
          break;
        }
    }
    if (!c) return fail("unknown MeshCore contact");
    return g_mc_node.sendDirect(*c, text) ? true : fail("could not be queued");
  }
  if (!g_mt_on) return fail("Meshtastic is turned off");
  if (dm) {  // Meshtastic DM: !nodeid (hex) or the node's name (long/short)
    uint32_t num = 0;
    const char* t = target[0] == '!' ? target + 1 : target;
    char* e = nullptr;
    if (strlen(t) == 8) num = uint32_t(strtoul(t, &e, 16));
    if (!num || (e && *e)) {
      num = 0;
      for (int i = 0; i < g_mt_node.count() && !num; ++i) {
        const dm::MtNodeEntry& n = g_mt_node.at(i);
        if (!strcasecmp(n.long_name, target) || !strcasecmp(n.short_name, target)) num = n.num;
      }
    }
    if (!num) return fail("unknown Meshtastic node");
    const int r = g_mt_node.sendDm(num, text);
    if (r < 0) return fail("the node's key is not known yet (NodeInfo requested)");
    return r > 0 ? true : fail("could not be queued (or sending is off)");
  }
  for (int i = 0; i < g_chan_scan.mtChannelCount(); ++i) {
    const MtChannel& ch = g_chan_scan.mtChannel(i);
    if (strcasecmp(ch.name, target) != 0) continue;
    (void)ch;
    return g_mt_node.sendText(i, text) ? true : fail("could not be queued (or sending is off)");
  }
  return fail("unknown Meshtastic channel");
}

// Meshtastic: own position after "Share position" (SOS = exact). precision 32 = exact,
// 15 = approx. (about 1 km, like MeshCore's "approx.").
static bool mtPosition(int32_t& la, int32_t& lo, int32_t& alt, uint32_t& prec) {
  uint32_t age;
  if (!g_gps.lastPosition(la, lo, alt, age)) return false;
  const char* mode = g_sos ? "exact" : setting("meshtastic_share_position", "off");
  if (!strcmp(mode, "exact")) prec = 32;
  else if (!strcmp(mode, "approx.")) prec = 15;
  else return false;
  return true;
}

// Meshtastic telemetry: 101 = power supply; otherwise a simple LiPo curve 3.3-4.2 V.
static bool mtBattery(uint8_t& level, float& volts) {
  volts = batteryVolts();
  if (usbConnected()) {
    level = 101;
  } else {
    const float p = (volts - 3.3f) / (4.2f - 3.3f) * 100.0f;
    level = uint8_t(p < 0 ? 0 : p > 100 ? 100 : p);
  }
  return volts > 1.0f;
}

static void mtConfigure() {
  dm::MtNode::Config c;
  c.tx = g_mt_on && g_store.getInt("meshtastic_tx", 1) != 0;
  snprintf(c.long_name, sizeof(c.long_name), "%s",
           g_mc_started ? g_mc_node.nodeName() : setting("meshcore_name", ""));
  snprintf(c.short_name, sizeof(c.short_name), "%s", setting("meshtastic_short_name", ""));
  c.nodeinfo_h = uint16_t(g_store.getInt("meshtastic_nodeinfo_h", 3));
  c.position_min = uint16_t(g_store.getInt("meshtastic_position_min", 30));
  const char* rl = setting("meshtastic_relay", "off");
  c.relay = !strcmp(rl, "all") ? 2 : !strcmp(rl, "own channels") ? 1 : 0;
  c.telemetry_min = uint16_t(g_store.getInt("meshtastic_telemetry_min", 0));
  snprintf(c.data_channel, sizeof(c.data_channel), "%s", setting("meshtastic_data_channel", ""));
  // Slot = (2 + 0.5) symbols CAD + 7.6 ms propagation/turnaround (docs/meshtastic_protokol.md 9).
  const LoRaProfile mtp = meshtasticFromSettings();
  const float tsym_ms = float(1u << mtp.sf) * 1000.0f / float(mtp.bw_hz ? mtp.bw_hz : 250000);
  c.slot_ms = uint16_t(2.5f * tsym_ms + 7.6f + 0.5f);
  c.battery = mtBattery;
  c.send = mtSend;
  c.position = mtPosition;
  g_mt_node.configure(c);
}

static void menuReload() { g_menu.load(); }

static void onMenuSaved(bool restart) {
  mtConfigure();
  g_ui.applySettings(uiSettingsFromStore());
  g_msgs.setDayLimits(g_store.getInt("msgs_days_channel", 0), g_store.getInt("msgs_days_dm", 0));
  g_track.setFilter(int(g_store.getInt("track_interval_s", 5)), int(g_store.getInt("track_min_m", 10)));
  advertsReschedule();
  if (dm::DLOG.debug() != (g_store.getInt("debug_log", 0) != 0)) {
    dm::DLOG.setDebug(g_store.getInt("debug_log", 0) != 0);
    dm::DLOG.printf("[LOG] debug log %s\n", dm::DLOG.debug() ? "on" : "off");
    logSettings("debug log turned on");  // (only with the debug log on)
  } else {
    logSettings("saved in the menu");  // (only with the debug log on)
  }
  g_wifi.applySettings();
  g_wifi.setEnabled(g_store.getInt("wifi_enabled", 0) != 0, false);
  mqttApply();
  g_gps.setTimeSync(g_store.getInt("gps_time", 1) != 0);
  g_gps.setEnabled(g_store.getInt("gps_enabled", 1) != 0);
  loadTestSettings();
  g_msgs.setLimits(g_store.getInt("msgs_per_channel", 200), g_store.getInt("msgs_per_dm", 200));
  g_msgs.setDayLimits(g_store.getInt("msgs_days_channel", 0), g_store.getInt("msgs_days_dm", 0));
  keymapApply();
  if (g_touch.present()) g_touch.begin(touchFromStore());
  if (g_mc_started) {
    g_mc_radio.setTxEnabled(g_store.getInt("meshcore_tx", 1) != 0);
    char before[32];
    snprintf(before, sizeof(before), "%s", g_mc_node.nodeName());
    mcPathHashApply();
    const char* nm = g_store.get("meshcore_name");
    g_mc_node.setName(nm ? nm : "");
    if (strcmp(before, g_mc_node.nodeName()) != 0) {
      const bool adv = g_mc_radio.txEnabled() && g_mc_node.sendAdvert();
      dm::DLOG.printf("[MC] node name now \"%s\", advert %s\n", g_mc_node.nodeName(),
                      adv ? "queued" : "not sent");
    }
  }
  if (restart) g_restart_at = millis() + 2000;  // radio settings are read at boot
}

// Everything that uses the secret SD files (MeshCore identity and channels, Meshtastic
// channels, WiFi passwords). Run in setup(), or after the passphrase is typed when the SD
// encryption is in passphrase mode (see storage/sd_crypt.h).
static bool g_nets_started = false;
// The map's dots: own GPS position first (only on our own screen), then MeshCore contacts
// and Meshtastic nodes with a known position, in the contact color.
static int mapMarkers(dm::MapMarker* out, int max) {
  int n = 0;
  int32_t la, lo, al;
  uint32_t age;
  if (n < max && g_gps.lastPosition(la, lo, al, age)) {
    out[n] = dm::MapMarker{};
    out[n].lat = la / 1e7;
    out[n].lon = lo / 1e7;
    out[n].kind = 0;
    const dm::GpsFix& fx = g_gps.fix();  // heading only when moving (over 2 km/h) and with a fresh fix
    if (fx.valid && age <= 5 && fx.speed_kmh_x10 >= 20) out[n].heading = int16_t(fx.course_x10 / 10);
    ++n;
  }
  for (int i = 0; i < g_map_points.count() && n < max; ++i) {  // shared locations (orange)
    const dm::MapPoint& p = g_map_points.at(i);
    out[n] = dm::MapMarker{};
    out[n].lat = p.lat;
    out[n].lon = p.lon;
    out[n].kind = 3;
    out[n].color = p.kind == 1 ? 0xF81F : 0xFD20;  // waypoint magenta, shared location orange
    snprintf(out[n].label, sizeof(out[n].label), "%.19s", p.label);
    ++n;
  }
  if (g_mc_started) {
    static ContactInfo* list = nullptr;
    constexpr int kMax = 64;
    if (!list) list = static_cast<ContactInfo*>(heap_caps_calloc(kMax, sizeof(ContactInfo), MALLOC_CAP_SPIRAM));
    const int k = list ? g_mc_node.contactsSnapshot(list, kMax) : 0;
    for (int i = 0; i < k && n < max; ++i) {
      const ContactInfo& c = list[i];
      if (!c.gps_lat && !c.gps_lon) continue;
      out[n] = dm::MapMarker{};
      out[n].lat = c.gps_lat / 1e6;
      out[n].lon = c.gps_lon / 1e6;
      out[n].kind = 1;
      out[n].color = dm::ccolor::rgb(dm::ccolor::forKey(c.id.pub_key));
      snprintf(out[n].label, sizeof(out[n].label), "%.19s", c.name);
      ++n;
    }
  }
  for (int i = 0; i < g_mt_node.count() && n < max; ++i) {
    const dm::MtNodeEntry& e = g_mt_node.at(i);
    if (!e.has_pos || (!e.lat_e7 && !e.lon_e7)) continue;
    out[n] = dm::MapMarker{};
    out[n].lat = e.lat_e7 / 1e7;
    out[n].lon = e.lon_e7 / 1e7;
    out[n].kind = 2;
    uint8_t k6[6];  // the same color as in the Contact tab
    for (int b = 0; b < 6; ++b) k6[b] = uint8_t(e.num >> (8 * (b % 4))) ^ uint8_t(b * 37);
    out[n].color = dm::ccolor::rgb(dm::ccolor::autoFor(k6));
    char nm[40];
    g_mt_node.nameOf(e.num, nm, sizeof(nm));
    snprintf(out[n].label, sizeof(out[n].label), "%.19s", nm);
    ++n;
  }
  return n;
}

static void startNets() {
  bleMigratePin();
  if (g_nets_started) return;
  g_nets_started = true;
  if (g_ready && g_mc_on) {
    g_mc_node.start(g_store.mounted(), setting("meshcore_name", ""));
    g_mc_started = true;
    mcPathHashApply();
    dm::DLOG.printf("[MC] node \"%s\", identity %s, transmit %s\n", g_mc_node.nodeName(),
                  g_mc_node.identityNote(), g_mc_radio.txEnabled() ? "ON" : "OFF (receive only)");
  }
  g_chan_scan.begin(g_store.mounted(), mtPrimaryName(), &g_msgs);
  g_mt_node.begin(&g_chan_scan, &g_msgs, g_store.mounted());
  // The test message is remembered on SD (so it keeps running after off/on without a PC), but only for a DM
  // or private channel; an old setup without a conversation (before: #Public) is turned off.
  loadTestSettings();
  snprintf(g_test_conv, sizeof(g_test_conv), "%s", setting("test_conv", ""));
  if (g_store.getInt("meshcore_hourly_test", 0) != 0) {
    if (g_test_conv[0] && convIsPrivate(g_test_conv)) {
      g_hourly_test = true;
      g_next_test_ms = millis() + 60000;  // only when the calibration is done
      dm::DLOG.printf("[TEST] test message: ON in %s (from settings.ini), the first in 1 min\n", g_test_conv);
    } else {
      g_store.setInt("meshcore_hourly_test", 0);
      g_store.save();
      dm::DLOG.println("[TEST] test message turned OFF: only in a DM or private channel (choose with the gear)");
    }
  }
  g_ui.setMtNode(&g_mt_node);
  g_map.scan(g_store.mounted());  // map packs in /dualmesh/maps/
  g_map_points.load(g_store.mounted());
  // Meshtastic waypoints on our channels become dots on the map (expired/deleted = gone).
  g_mt_node.setWaypointFn([](const dm::MtNode::Waypoint& w) {
    const uint32_t now = dm::wallclock::now();
    if (w.expire && now && w.expire < now) g_map_points.removeWaypoint(w.id);
    else g_map_points.upsertWaypoint(w.id, w.lat, w.lon, w.name);
  });
  // Tracks: a recording that was running before the restart continues (the name is in track_rec).
  g_track.setFilter(int(g_store.getInt("track_interval_s", 5)), int(g_store.getInt("track_min_m", 10)));
  g_track.begin(g_store.mounted(), setting("track_rec", ""), [](const char* name) {
    g_store.set("track_rec", name);
    g_store.save();
  });
  g_tracks_ui.begin(&g_track, [](const char* name) {
    if (!g_track.show(name)) return;
    double la0, lo0, la1, lo1;
    if (g_track.shown().bounds(la0, lo0, la1, lo1)) g_ui.showOnMap((la0 + la1) / 2, (lo0 + lo1) / 2);
  });
  g_ui.setMap(&g_map, mapMarkers, &g_map_points, &g_track);
  g_ui.setTracksPanel(&g_tracks_ui);
  g_maps_ui.begin(&g_map, [](int i) {
    g_map.goToPack(i);
    g_ui.showOnMap(g_map.centerLat(), g_map.centerLon());
  });
  g_ui.setMapsPanel(&g_maps_ui);
  // Download from GitHub: after installation/deletion layouts, languages or map packs are reloaded.
  auto dlChanged = [](dm::DownloadsUi::Kind k, const char* id, bool installed) {
    if (k == dm::DownloadsUi::Kind::Keyboards) {
      // A downloaded layout is used at once: added to "Extra characters" unless it is the language's own.
      if (installed && strcmp(id, dm::lang::activeId()) != 0) {
        char cur[96];
        snprintf(cur, sizeof(cur), "%s", setting("keyboard_extra", ""));
        bool have = false;
        char tmp[96];
        snprintf(tmp, sizeof(tmp), "%s", cur);
        for (char* t = strtok(tmp, ", "); t; t = strtok(nullptr, ", ")) have |= !strcmp(t, id);
        if (!have && strlen(cur) + strlen(id) + 2 < sizeof(cur)) {
          if (cur[0]) strcat(cur, ",");
          strcat(cur, id);
          g_store.set("keyboard_extra", cur);
          g_store.save();
        }
      }
      keymapApply();
      dm::DLOG.printf("[DL] keyboard layout %s %s; active: %s\n", id, installed ? "installed" : "deleted",
                      g_km.loadedSummary());
    } else if (k == dm::DownloadsUi::Kind::Languages) {
      dm::lang::begin(g_store.mounted());  // chosen under Settings > System > Language
      dm::DLOG.printf("[DL] language %s %s\n", id, installed ? "installed" : "deleted");
    } else {
      g_map.scan(g_store.mounted());
      dm::DLOG.printf("[DL] map pack %s %s\n", id, installed ? "installed" : "deleted");
    }
  };
  g_dl_kbd.begin(dm::DownloadsUi::Kind::Keyboards, dlChanged, dm::KeyMap::hasBuiltin);
  g_dl_lang.begin(dm::DownloadsUi::Kind::Languages, dlChanged, dm::lang::hasBuiltin);
  g_dl_maps.begin(dm::DownloadsUi::Kind::Maps, dlChanged);
  g_ota_ui.begin(dm::nvstool::launcher().found, []() { g_restart_at = millis() + 3000; },
                 []() {  // the firmware is saved on SD: restart into the launcher
                   g_restart_launcher = true;
                   g_restart_at = millis() + 500;
                 });
  // Power save: the CPU runs at 80 MHz while the screen is off (radio, SPI and WiFi cope fine
  // with that; APB is 80 MHz regardless), and 240 MHz when the UI draws.
  g_ui.setPowerFn([](bool screen_on) {
    if (!g_store.getInt("cpu_eco", 1)) return;
    const uint32_t mhz = (screen_on || g_sos) ? 240 : 80;  // SOS: always full speed
    if (getCpuFrequencyMhz() == mhz) return;
    setCpuFrequencyMhz(mhz);
    dm::DLOG.dbg("[POWER] CPU %lu MHz (screen %s)\n", (unsigned long)getCpuFrequencyMhz(),
                    screen_on ? "on" : "off");
  });
  // The Home screen's status line: battery in % (a rough LiPo curve from the voltage), 101 = on USB.
  g_ui.setBatteryFn([]() -> int {
    if (usbSource() != 0) return 101;
    const float v = batteryVolts();
    if (v < 2.5f) return -1;  // no battery measurement
    const int pct = int((v - 3.30f) * 100.0f / (4.15f - 3.30f) + 0.5f);
    return pct < 0 ? 0 : pct > 100 ? 100 : pct;
  });
  {  // geocaches (GPX files on SD)
    const uint32_t t0 = millis();
    g_caches.load(g_store.mounted());
    dm::DLOG.printf("[CACHE] loaded in %lu ms\n", (unsigned long)(millis() - t0));
  }
  g_caches_ui.begin(
      &g_caches,
      [](double& lat, double& lon) {  // GPS position, otherwise the map's center
        int32_t la, lo, al;
        uint32_t age;
        if (g_gps.lastPosition(la, lo, al, age) && age < 120) {
          lat = la / 1e7, lon = lo / 1e7;
          return true;
        }
        lat = g_map.centerLat(), lon = g_map.centerLon();
        return false;
      },
      [](double lat, double lon) { g_ui.showOnMap(lat, lon); },
      []() { return onMenuAction("!okapi_fetch"); });
  g_ui.setCaches(&g_caches, &g_caches_ui);
  mtConfigure();
  g_chan_ui.begin(&g_chan_scan, g_mc_started ? &g_mc_node : nullptr, &g_msgs,
                  AppUi::openChannelCb, &g_ui);
  g_chan_ui.setNets(g_mc_on, g_mt_on);
  g_chan_ui.setRemovedFn(AppUi::channelRemovedCb);
  g_ui.setChannelsUi(&g_chan_ui);
  g_ui.setChannelScan(&g_chan_scan);
  g_mc_node.setPositionFn(mcAdvertPosition);
  g_mc_node.setTelemetryFn(mcTelemetry);
  g_wifi.begin(&g_store);
  g_mqtt.begin(mqttTx, mqttStatus);
  g_mqtt_ui.begin(&g_mqtt);
  mqttApply();
  g_msgs.setPushHook([](const dm::Msg& m) {
    g_mqtt.onMessage(m);
    // The test message stops when someone else writes in the test conversation.
    if (g_hourly_test && (m.kind == dm::Msg::ChannelIn || m.kind == dm::Msg::DirectIn) && !strcmp(m.conv, g_test_conv))
      g_test_reply = true;
  });
  // Bluetooth for one app at a time: the MeshCore app or the Meshtastic app (Settings > Bluetooth).
  const bool ble_wanted = g_store.getInt("ble_enabled", 0) != 0;
  const bool mt_app = !strcmp(setting("ble_app", "MeshCore"), "Meshtastic");
  const bool ble_on = ble_wanted && !mt_app && g_mc_started;
  if (ble_on) startBle();
  if (ble_wanted && mt_app && g_mt_on) startMtApp();
  dm::DLOG.printf("[BLE] bluetooth %s, app %s\n", ble_wanted ? "on" : "off", setting("ble_app", "MeshCore"));
  g_ble_ui.begin(&g_ble, &g_companion, ble_on);
  g_ble_ui.setWanted(ble_wanted, mt_app ? "Meshtastic" : "MeshCore");
  advertsReschedule();
}

static void onCryptoUnlocked() {
  startNets();
  mqttApply();  // the password's file could only be read now
}
static bool resetFromMenu() {
  dm::DLOG.flush(true);
  const bool ok = g_store.resetDualMesh();
  for (auto& p : g_saved_peak) p = 0;
  return ok;
}
// After a profile import: restart at once (so nothing in RAM overwrites the new files).
// After an export (delay > 0) the new identity is made at boot.
static void restartAfterImport(uint32_t delay_ms) {
  if (delay_ms) {
    g_restart_at = millis() + delay_ms;
    return;
  }
  dm::DLOG.println("[PROFILE] profile changed - restarting");
  dm::DLOG.flush(true);
  delay(100);
  esp_restart();
}
static void restartSoon(const char* why) {
  dm::DLOG.printf("[NVS] %s - restarting in 2 s\n", why);
  g_restart_at = millis() + 2000;
}
static void onCryptoMode(sdcrypt::Mode m) {
  g_store.set("sd_crypto", sdcrypt::modeName(m));
  g_store.save();
}

static const char* tlsBusyReason();  // below (one TLS connection at a time)

void setup() {
  Serial.begin(115200);
  pinMode(pin::POWER_ON, OUTPUT);
  digitalWrite(pin::POWER_ON, HIGH);
  pinMode(pin::TFT_CS, OUTPUT);
  digitalWrite(pin::TFT_CS, HIGH);
  pinMode(pin::SD_CS, OUTPUT);
  digitalWrite(pin::SD_CS, HIGH);
  pinMode(pin::RADIO_CS, OUTPUT);  // otherwise the radio may answer on MISO during SD init
  digitalWrite(pin::RADIO_CS, HIGH);
  delay(50);

  spi_bus_config_t bus = {};
  bus.mosi_io_num = pin::MOSI;
  bus.miso_io_num = pin::MISO;
  bus.sclk_io_num = pin::SCK;
  bus.quadwp_io_num = -1;
  bus.quadhd_io_num = -1;
  bus.max_transfer_sz = 16384;
  const esp_err_t err = spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO);
  g_spi_ok = err == ESP_OK;

  // The screen and the boot logo first (the user's DualMesh logo in full screen until
  // the UI draws) - before the wait for the USB terminal, so the screen is not black.
  if (g_spi_ok) {
    g_disp_ok = g_disp.begin();
    if (g_disp_ok) {
      g_disp.pushRect565(0, 0, DUALMESH_SPLASH_W - 1, DUALMESH_SPLASH_H - 1, dualmesh_splash,
                         size_t(DUALMESH_SPLASH_W) * DUALMESH_SPLASH_H);
      g_splash_ms = millis();
    }
  }

  // Storage mode (SD card as USB drive): ordered before the restart. Nothing else is started, so only
  // the PC writes to the card; the T-Deck restarts normally when the drive is ejected.
  if (dm::usbdisk::takeRequest() && g_spi_ok)
    dm::usbdisk::run(SPI2_HOST, pin::SD_CS, 20000, g_disp_ok ? &g_disp : nullptr, 0 /* trackball-klik */);

  // Give a USB terminal up to 3 s to open, so the boot log can be read.
  const uint32_t t0 = millis();
  while (!Serial && millis() - t0 < 3000) delay(10);
  delay(200);
  dm::DLOG.println("\n=== DualMesh ===");
  dm::DLOG.printf("[HW] SPI bus init: %s\n", g_spi_ok ? "OK" : esp_err_to_name(err));
  dm::DLOG.printf("[HW] Screen init: %s\n", g_disp_ok ? "OK" : "ERROR");
  if (g_splash_ms) dm::DLOG.dbg("[UI] boot logo shown at %lu ms uptime\n", (unsigned long)g_splash_ms);

  // The SD card before the radio task: the settings must be read before the radio starts.
  if (g_spi_ok) {
    const uint32_t t0 = millis();
    const SdState sd = g_store.begin(SPI2_HOST, pin::SD_CS);
    if (sd == SdState::Ready) {
      const bool had = g_store.load();
      // Default = the most common in Denmark (15 Nov 2026):
      //  Meshtastic: EU_868 + LongFast (Meshtastic's region table: Denmark = EU_868;
      //    the Danish guide zyberdata.dk/meshtastic-denmark points to LongFast).
      //  MeshCore: "EU/UK (Narrow)" 869.618 MHz / 62.5 kHz / SF8 / CR8 (meshguide.dk,
      //    meshview.dk, brugtgrej.dk/meshcore).
      defaultSetting("meshtastic_region", "EU_868");
      defaultSetting("meshtastic_preset", "LONG_FAST");
      defaultSetting("meshtastic_channel", "");
      defaultSetting("meshtastic_slot", "0");
      defaultSetting("meshcore_preset", "EU/UK (Narrow)");
      defaultSetting("meshcore_custom", "");
      defaultSetting("meshcore_name", "");
      defaultSetting("meshtastic_short_name", "");
      defaultSetting("trackball_deadzone", "3");
      defaultSetting("meshcore_test_text", "");
      defaultSetting("meshcore_test_interval_min", "15");
      defaultSetting("meshcore_tx", "1");
      defaultSetting("quick_1", "OK");  // the chat's quick replies (12 Dec 2026)
      defaultSetting("quick_2", "On my way");
      defaultSetting("quick_3", "Where are you?");
      defaultSetting("quick_4", "");
      defaultSetting("quick_5", "");
      defaultSetting("quick_position", "1");
      defaultSetting("trackball_sensitivity", "5");
      defaultSetting("trackball_invert_x", "0");
      defaultSetting("trackball_invert_y", "0");
      defaultSetting("trackball_click_delay_ms", "150");
      defaultSetting("keyboard_extra", "");
      defaultSetting("keyboard_raw_mode", "1");
      defaultSetting("keyboard_backlight", "127");
      defaultSetting("keyboard_backlight_timeout_s", "10");
      defaultSetting("screen_timeout_s", "20");
      defaultSetting("screen_timeout_usb", "0");
      defaultSetting("screen_brightness", "16");
      defaultSetting("msgs_per_channel", "200");
      defaultSetting("msgs_per_dm", "200");
      defaultSetting("touch_swap_xy", "1");
      defaultSetting("touch_invert_x", "0");
      defaultSetting("touch_invert_y", "1");
      // POSIX time zone for showing message times (default: Denmark, CET/CEST).
      defaultSetting("timezone", "CET-1CEST,M3.5.0,M10.5.0/3");
      defaultSetting("wifi_enabled", "0");
      defaultSetting("wifi_ntp", "1");
      defaultSetting("ntp_server", "");
      defaultSetting("gps_enabled", "1");
      defaultSetting("gps_time", "1");
      defaultSetting("meshcore_share_position", "off");
      defaultSetting("meshtastic_share_position", "off");
      defaultSetting("meshtastic_tx", "1");
      defaultSetting("meshtastic_position_min", "30");
      defaultSetting("meshtastic_nodeinfo_h", "3");
      defaultSetting("meshtastic_relay", "off");
      defaultSetting("meshtastic_tx_power", "22");
      defaultSetting("meshcore_tx_power", "22");
      defaultSetting("meshtastic_telemetry_min", "0");
      defaultSetting("sos_interval_min", "5");
      defaultSetting("language", "English");  // default: English (wish 22 Nov 2026)
      defaultSetting("track_interval_s", "5");
      defaultSetting("map_sensitivity", "5");
      defaultSetting("cpu_eco", "1");
      defaultSetting("debug_log", "0");  // release: minimal log (Settings > System > Debug log)
      defaultSetting("gps_eco", "1");
      defaultSetting("track_min_m", "10");
      defaultSetting("ble_enabled", "0");
      defaultSetting("sd_crypto", "chip-id");
      defaultSetting("meshcore_advert_local_min", "0");
      defaultSetting("meshcore_enabled", "1");
      defaultSetting("meshcore_telemetry", "no");
      defaultSetting("meshcore_telemetry_pos", "no");
      defaultSetting("meshcore_telemetry_env", "no");
      defaultSetting("meshtastic_enabled", "1");
      defaultSetting("meshcore_advert_flood_h", "12");
      defaultSetting("msgs_days_channel", "0");
      defaultSetting("msgs_days_dm", "0");
      g_store.save();
      dm::DLOG.setDebug(g_store.getInt("debug_log", 0) != 0);
      dm::DLOG.printf("[SD] mounted%s, settings %s (%lu ms)\n",
                    g_store.autoFormatted() ? " (an empty card was formatted as FAT)" : "",
                    had ? "loaded" : "not found - starting with defaults",
                    (unsigned long)(millis() - t0));
    } else if (sd == SdState::Unsupported) {
      dm::DLOG.printf("[SD] the card has the file system '%s', which DualMesh cannot use. Settings "
                    "are not saved.\n[SD] Press F in the monitor to format the card as FAT "
                    "(ERASES EVERYTHING on the card).\n", g_store.foundFs());
      if (*g_store.diag()) dm::DLOG.printf("[SD] diagnosis: %s\n", g_store.diag());
    } else {
      dm::DLOG.printf("[SD] %s (%s) - settings are not saved\n", g_store.status(),
                    esp_err_to_name(g_store.lastError()));
    }
  }
  startSdLog();
  logSettings("at boot");  // (only with the debug log on)
  dm::crashinfo::logAtBoot(dm::DLOG);  // [CRASH] summary if the previous run crashed
  {  // Which app partition do we run from (OTA writes to the other one)? Approve it (rollback, if enabled).
    const esp_partition_t* run = esp_ota_get_running_partition();
    esp_ota_mark_app_valid_cancel_rollback();
    dm::DLOG.printf("[OTA] running from %s%s\n", run ? run->label : "?",
                    dm::nvstool::launcher().found ? " (launcher found: updates are saved on SD)" : "");
  }
  {
    const char* tz = setting("timezone", "");
    setenv("TZ", *tz ? tz : "CET-1CEST,M3.5.0,M10.5.0/3", 1);
    tzset();
  }

  g_mc_on = g_store.getInt("meshcore_enabled", 1) != 0;
  g_mt_on = g_store.getInt("meshtastic_enabled", 1) != 0;
  if (!g_mc_on && !g_mt_on) {  // at least one network (the menu does not allow it, but settings.ini can be edited by hand)
    g_mc_on = g_mt_on = true;
    dm::DLOG.println("[RADIO] both networks were turned off in settings.ini - turning both on");
  }
  g_log = xQueueCreate(16, sizeof(LogPkt));
  g_mt_txq = xQueueCreate(4, sizeof(MtTxFrame));
  wallclock::setRtc(&g_mc_rtc);
  xTaskCreatePinnedToCore(radioTask, "radio", 8192, nullptr, configMAX_PRIORITIES - 2,
                          nullptr, 0);
  const uint32_t t1 = millis();
  while (!g_ready && millis() - t1 < 5000) delay(10);
  printPlan();
  {
    sdcrypt::Mode cm = sdcrypt::Chip;  // default: chip-id (nothing irreversible, no passphrase)
    sdcrypt::modeFromName(setting("sd_crypto", "chip-id"), cm);
    if (g_store.mounted()) sdcrypt::init(cm);
  }
  if (g_store.mounted()) loadMcPresetsFromSd();  // before the radio and the menu look up presets
  g_msgs.begin(100);
  g_msgs.setSd(g_store.mounted());
  g_msgs.scanSd();  // the Chats list: each conversation's last message
  g_msgs.setLimits(g_store.getInt("msgs_per_channel", 200), g_store.getInt("msgs_per_dm", 200));
  g_msgs.setDayLimits(g_store.getInt("msgs_days_channel", 0), g_store.getInt("msgs_days_dm", 0));
  g_mc_node.setStore(&g_msgs);
  dm::DLOG.println("Keys: s = statistics, p = plan, h = help");

  // UI: keyboard + trackball + screen.
  g_tb.begin();
  const bool kb = g_kb.begin(18, 8, 0x55, g_store.getInt("keyboard_raw_mode", 1) != 0);
  dm::DLOG.printf("[UI] keyboard %s, trackball ready\n", kb ? "found (I2C 0x55)" : "NOT found yet");
  const AppUi::Settings us = uiSettingsFromStore();
  g_kb.setBacklight(0);  // off until there is activity
  dm::lang::begin(g_store.mounted());  // the UI language (before anything is drawn)
  dm::tlsgate::setCheck(tlsBusyReason);  // one TLS connection at a time
  dm::lang::apply(setting("language", "English"));
  keymapApply();  // the special characters follow the language
  const bool touch = g_touch.begin(touchFromStore());
  dm::DLOG.printf("[UI] keyboard layouts: %s; touch %s\n", g_km.loadedSummary(),
                touch ? "found (GT911)" : "NOT found");
  if (g_disp_ok)
    g_ui.begin(&g_disp, &g_mc_node, &g_mc_radio, &g_msgs, &g_kb, &g_tb, statusView, us, &g_km,
               touch ? &g_touch : nullptr);
  // The logo for at least 5 s: visible in videos about the firmware, but no longer than it
  // does not bother anyone (the user's wish 16 Nov 2026).
  if (g_splash_ms) g_ui.holdSplashUntil(g_splash_ms + 5000);
  g_menu.begin(&g_store, onMenuSaved, onMenuAction, onMenuCheck);
  g_menu.setSecretFn(mqttSecret);
  g_ui.setSettingsUi(&g_menu);
  g_gps.begin(g_store.getInt("gps_enabled", 1) != 0, g_store.getInt("gps_time", 1) != 0);
  g_gps_ui.begin(&g_gps, &g_store, sosStatusText);
  g_ui.setSos(sosActive, sosSet);
  {
    dm::AppUi::TestFns tf;  // the test message is turned on/off from the gear menu
    tf.on = testOnConv;
    tf.toggle = testToggleConv;
    tf.priv = convIsPrivate;
    g_ui.setTestFns(tf);
  }
  g_wifi_ui.begin(&g_wifi);
  g_crypto_ui.begin(onCryptoUnlocked, onCryptoMode);
  g_nvs_ui.begin(restartSoon);
  g_colors_ui.begin(&g_mc_node);
  g_reset_ui.begin(&g_store, resetFromMenu, restartAfterImport);
  g_perms_ui.begin(&g_mc_node);
  g_report_ui.begin("T-Deck Plus", resetReasonText());
  dm::ccolor::load(g_store.mounted());
  g_profile_ui.begin(&g_store, restartAfterImport);
  {
    const dm::nvstool::Launcher& l = dm::nvstool::launcher();
    dm::DLOG.printf("[NVS] running from partition %s; launcher: %s\n", l.running, l.found ? l.name : "none");
  }
  if (g_store.mounted() && sdcrypt::locked() && sdcrypt::mode() == sdcrypt::Code) {
    dm::DLOG.println("[CRYPTO] SD data is locked with a passphrase - MeshCore and WiFi start after unlocking");
    if (g_disp_ok) g_ui.openPanel(&g_crypto_ui);
  } else {
    startNets();
  }
  dm::DLOG.printf("[MEM] internal RAM free %lu KB (largest block %lu KB), PSRAM free %lu KB%c",
                  (unsigned long)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
                  (unsigned long)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024),
                  (unsigned long)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024), 10);
  {  // Internal NVS: read only (Bluetooth stores pairing keys there)
    nvs_stats_t st;
    if (nvs_get_stats(nullptr, &st) == ESP_OK)
      dm::DLOG.printf("[NVS] internal NVS: %u of %u entries used, %u free, %u namespaces%c",
                      unsigned(st.used_entries), unsigned(st.total_entries), unsigned(st.free_entries),
                      unsigned(st.namespace_count), 10);
  }
  if (g_store.getInt("sos_active", 0) != 0) {  // SOS was active before the restart: continue
    g_sos = true;
    g_sos_next_ms = millis() + 60000;  // after the calibration
    dm::DLOG.println("[SOS] was active before the restart - continuing in 1 min");
    sosBegin();
  }
}

// Check for new firmware (wish 24 Nov 2026): when WiFi is connected (also right after boot),
// releases/latest/download/version.txt is fetched; if the version is newer than this one, a popup is shown.
// Otherwise nothing happens. Once per boot (+ every 24 hours if the T-Deck runs long); a
// failed download is retried after 10 min. Waits if another download is running.
// One TLS connection at a time (net/tls_gate.h): a new download or Opencaching fetch waits while another
// one runs, while MQTT is in a TLS handshake, or for 15 s after a phone app connects over Bluetooth
// (pairing and the app's first burst of traffic). Measured 29 Nov 2026: one TLS handshake costs ~16 KB of
// internal RAM.
static uint32_t g_ble_connect_ms = 0;
static const char* tlsBusyReason() {
  if (dm::dl::busy()) return "a download is running";
  if (dm::okapi::busy()) return "Opencaching fetch is running";
  if (g_mqtt.tlsHandshake()) return "MQTT is connecting (TLS)";
  if (g_ble_connect_ms && millis() - g_ble_connect_ms < 15000) return "a phone app is connecting";
  return nullptr;
}
static void bleConnectTick() {
  static bool mc_was = false, mt_was = false;
  const bool mc = g_ble.started() && g_ble.connected();
  const bool mt = g_mt_app && g_mt_ble.connected();
  if ((mc && !mc_was) || (mt && !mt_was)) g_ble_connect_ms = millis() | 1;
  mc_was = mc;
  mt_was = mt;
}

static void updateCheckTick() {
  static bool pending = false;
  static uint32_t next_ms = 0, connected_ms = 0;
  if (pending) {
    char m[80];
    const dm::dl::State s = dm::dl::poll(m, sizeof(m));
    if (s != dm::dl::State::Done && s != dm::dl::State::Failed) return;
    pending = false;
    char ver[24] = "";
    if (s == dm::dl::State::Done) {
      const char* t = std::strstr(dm::dl::text(), "version ");
      if (t) sscanf(t + 8, "%23s", ver);
    }
    if (!ver[0]) {
      dm::DLOG.printf("[OTA] update check failed (%s) - retrying in 10 min\n", m);
      next_ms = millis() + 10 * 60 * 1000UL;
      return;
    }
    next_ms = millis() + 24 * 3600 * 1000UL;
    if (dm::OtaUi::cmp(ver, DM_FW_VERSION) > 0) {
      dm::DLOG.printf("[OTA] new firmware on GitHub: %s (this one %s)\n", ver, DM_FW_VERSION);
      g_ui.showUpdateNotice(ver, []() { g_ui.openPanel(&g_ota_ui); });
    } else {
      dm::DLOG.printf("[OTA] the firmware is the newest (%s)\n", ver);
    }
    return;
  }
  if (WiFi.status() != WL_CONNECTED) {
    connected_ms = 0;
    return;
  }
  const uint32_t now = millis();
  if (!connected_ms) connected_ms = now;
  if (now - connected_ms < 15000) return;  // let the connection (NTP, MQTT) settle first
  if (next_ms && int32_t(now - next_ms) < 0) return;
  if (tlsBusyReason()) return;  // wait (checked again in the next loop) instead of failing
  char url[160];
  snprintf(url, sizeof(url), "%sversion.txt", dm::dl::kLatest);
  if (dm::dl::startText(url)) {
    pending = true;
  } else {
    next_ms = now + 10 * 60 * 1000UL;
  }
}

void loop() {
  static uint32_t last = millis();
  {  // Opencaching: a finished download -> load the caches again and show the message
    char m[64];
    const dm::okapi::State st = dm::okapi::poll(m, sizeof(m));
    if (st == dm::okapi::State::Done || st == dm::okapi::State::Failed) {
      if (st == dm::okapi::State::Done) g_caches.load(g_store.mounted());
      g_ui.notify(m);
      dm::DLOG.printf("[OKAPI] %s\n", m);
    }
  }
  {  // GPS power save: sleep when nothing has used the GPS for 60 s (screen off, no track,
     // no position sharing, no SOS, the clock set); woken at once when something needs it.
    static uint32_t gps_ms = 0, unused_since = 0;
    const uint32_t now = millis();
    // SOS has priority over everything (requirement 22 Nov 2026): no GPS sleep and full CPU speed during SOS.
    if (g_sos && getCpuFrequencyMhz() != 240) {
      setCpuFrequencyMhz(240);
      dm::DLOG.dbgln("[POWER] CPU 240 MHz (SOS)");
    }
    if (g_sos && g_gps.sleeping()) g_gps.setSleep(false);
    if (now - gps_ms >= 1000 && g_gps.enabled()) {
      gps_ms = now;
      auto shared = [](const char* k) { return strcmp(setting(k, "off"), "off") != 0; };
      const bool wanted = g_sos || !g_store.getInt("gps_eco", 1) || !g_ui.screenIsOff() || g_track.recording() ||
                          shared("meshcore_share_position") || shared("meshtastic_share_position") ||
                          shared("mqtt_share_position") || (g_store.getInt("gps_time", 1) && !dm::wallclock::valid());
      if (wanted) {
        unused_since = 0;
        if (g_gps.sleeping()) g_gps.setSleep(false);
      } else if (!unused_since) {
        unused_since = now ? now : 1;
      } else if (!g_gps.sleeping() && now - unused_since >= 60000) {
        g_gps.setSleep(true);
      }
    }
  }
  {  // tracks: one GPS position per second for the recording (it filters on time and distance itself)
    static uint32_t trk_ms = 0;
    const uint32_t now = millis();
    if (g_track.recording() && now - trk_ms >= 1000) {
      trk_ms = now;
      int32_t la, lo, al;
      uint32_t age;
      const bool fix = g_gps.lastPosition(la, lo, al, age) && age <= 3;
      g_track.tick(fix, la / 1e7, lo / 1e7, al, uint32_t(time(nullptr)), now);
    }
  }
  LogPkt l;
  while (g_log && xQueueReceive(g_log, &l, 0) == pdTRUE) printPacket(l);
  if (Serial.available()) {
    const int c = Serial.read();
    // Passphrase mode: until the passphrase is typed on the T-Deck, USB can only show statistics and
    // help (no log files, settings, reset or formatting).
    const bool usb_locked = dm::sdcrypt::mode() == dm::sdcrypt::Code && dm::sdcrypt::locked() &&
                            c != 's' && c != 'p' && c != 'h' && c != '\r' && c != '\n';
    if (usb_locked) {
      static uint32_t told = 0;
      if (!told || millis() - told > 5000) {
        told = millis() ? millis() : 1;
        dm::DLOG.println("[CRYPTO] the monitor is locked until the passphrase is typed on the T-Deck");
      }
    } else if (handleConfirm(c)) {
      // part of a confirmation (YES/FORMAT)
    } else if (c == 'W' || c == 'w') {
      // Test waypoint (a made-up point: the City Hall Square in Copenhagen) ONLY on the private channel DMtest
      // (never the public primary); w deletes it again (same id, expired).
      static uint32_t last_id = 0;
      int ch = -1;
      for (int i = 0; i < g_chan_scan.mtChannelCount(); ++i)
        if (!strcasecmp(g_chan_scan.mtChannel(i).name, "DMtest")) ch = i;
      if (c == 'w' && !last_id) ch = -1;  // nothing to delete
      uint32_t id = c == 'w' ? last_id : 0;
      const bool ok = ch >= 0 && g_mt_node.sendWaypoint(ch, 55.67567, 12.56756, "DualMesh test-wp", "test from the monitor",
                                                        id, c == 'w' ? 1u : 0u);
      if (ok && c == 'W') last_id = id;
      if (ok && c == 'w') last_id = 0;
      dm::DLOG.printf("[MT] test waypoint %s %s (id %lu)\n", c == 'w' ? "deletion" : "", ok ? "sent" : "NOT sent (DMtest?)",
                      (unsigned long)id);
    } else if (c == 'G') {  // test of downloading from GitHub (catalog + version.txt), result in the log
      g_dl_test = 1;
      char url[160];
      snprintf(url, sizeof(url), "%skeyboards/index.txt", dm::dl::kRaw);
      if (!dm::dl::startText(url)) {
        g_dl_test = 0;
        dm::DLOG.println("[DL] test: could not start (WiFi? another download?)");
      }
    } else if (c == 'J') {  // saved tracks (as the list in the map's menu)
      static char names[40][28];
      const int n = g_track.list(names, 40);
      for (int i = 0; i < n; ++i) dm::DLOG.printf("[TRACK]   %s\n", names[i]);
    } else if (c == 's' || c == 'p') {  // asked for in the monitor: printed also with the debug log off
      const bool dbg = dm::DLOG.debug();
      dm::DLOG.setDebug(true);
      if (c == 's') printStats();
      else printPlan();
      dm::DLOG.setDebug(dbg);
    }
    else if (c == 'l') listPresets();
    else if (c == 'm') printMeshCore();
    else if (c == 'a' && g_mc_started) {
      const bool ok = g_mc_radio.txEnabled() && g_mc_node.sendAdvert();
      dm::DLOG.printf("[MC] advert (position after \"Share position\") %s\n", ok ? "queued" : "NOT sent (sending OFF?)");
    } else if (c == 'c' && g_mc_started) {
      if (g_mc_radio.txEnabled()) askConfirm(Confirm::PublicText);
      else dm::DLOG.println("[MC] sending is OFF (meshcore_tx=0)");
    }
    else if (c == 'T') {
      if (g_hourly_test || g_test_conv[0]) testToggleConv(g_test_conv);
      else dm::DLOG.println("[TEST] no conversation chosen: turn the test message on with the gear in a DM or private channel");
    }
    else if (c == 'D') dm::DLOG.dumpToSerial();
    else if (c == 'd') dm::DLOG.dumpToSerial(3);  // only the 3 newest (the bug report page)
    else if (c == 'I') printReportHeader();       // the bug report page: version, boot, crash
    else if (c == 'k') g_chan_scan.dump();
    else if (c == 'M') g_msgs.selfTest();
    else if (c == 'X') g_mt_node.selfTest();  // Meshtastic decoding (constructed packets)
    else if (c == 'P') {  // profile self-test: export, read back, delete the test file (does not import)
      char path[96], err[48];
      dm::profile_io::Info info;
      const bool e = dm::profile_io::exportTo(&g_store, "selvtest123", path, sizeof(path), err, sizeof(err));
      const bool r = e && dm::profile_io::peek(path, "selvtest123", info, err, sizeof(err));
      const bool w = e && !dm::profile_io::peek(path, "wrong-password", info, err, sizeof(err));
      if (e && r) dm::profile_io::peek(path, "selvtest123", info, err, sizeof(err));
      dm::sdcrypt::pbkdfSelfTest();
      dm::DLOG.printf("[PROFILE] self-test: export %s, read %s, wrong password rejected %s; name \"%s\", "
                      "identity %s, %d files, %d WiFi\n", e ? "OK" : "ERROR", r ? "OK" : "ERROR",
                      w ? "OK" : "ERROR", info.name, info.identity ? "yes" : "no", info.files, info.wifi);
      if (e) remove(path);
    }
    else if (c == 'N' && g_mc_started) askConfirm(Confirm::NodeName);
    else if (c == 'C') askConfirm(Confirm::AddChannel);
    else if (c == '=') askConfirm(Confirm::SetSetting);
    else if (c == 'L') {
      dm::DLOG.flush(true);
      dm::DLOG.printf("[LOG] %s: %lu bytes written, %lu dropped\n",
                    dm::DLOG.active() ? dm::DLOG.fileName() : "(no SD)",
                    (unsigned long)dm::DLOG.writtenBytes(), (unsigned long)dm::DLOG.droppedBytes());
    }
    else if (c == 'R') askConfirm(Confirm::ResetDualMesh);
    else if (c == 'F') askConfirm(Confirm::FormatSd);
    else if (c == 'U' && g_store.state() != SdState::NoCard) askConfirm(Confirm::UsbDisk);
    else if (c == 'h')
      dm::DLOG.println("s = statistics, p = plan, l = regions/presets, m = MeshCore status, "
                     "a = send MeshCore advert, N = change node name, = = set a setting (key=value), k = our Meshtastic channels, "
                     "M = message store self-test, c = write to #Public, T = test message on/off in the last chosen conversation (chosen with the gear in a DM/private channel), "
                     "L = write the log to SD now, D = send SD logs (tools/fetch_logs.py), R = reset DualMesh data, "
                     "F = format the SD card, U = SD card as USB drive (restart), I = report header, d = send the 3 newest SD logs (the bug report page), "
                     "G = test downloading from GitHub (catalog + version.txt), J = saved tracks, W/w = test waypoint on DMtest");
  }
  static uint32_t tx_logged = 0;
  if (g_tx_done_count != tx_logged) {
    tx_logged = g_tx_done_count;
    const SchedulerStats& st = g_sched->stats();
    dm::DLOG.dbg("[TX] transmission done (tag %lu), total %lu, total airtime %.0f ms\n",
                  (unsigned long)g_tx_done_tag, (unsigned long)st.tx_ok, st.tx_time_us / 1000.0);
  }
  if (g_mc_started) {
    g_mc_rtc.tick();
    g_mc_node.loop();
    if (g_ble.started()) g_companion.loop();
    g_mc_node.saveContactsIfDirty();
  }
  // The test message: stop as soon as someone else has written in the conversation; otherwise send at a fixed interval.
  if (g_test_reply) {
    g_test_reply = false;
    if (g_hourly_test) {
      g_hourly_test = false;
      g_store.setInt("meshcore_hourly_test", 0);
      g_store.save();
      dm::DLOG.printf("[TEST] answer received in %s - the test message is STOPPED\n", g_test_conv);
    }
  }
  if (g_hourly_test && g_test_conv[0] && int32_t(millis() - g_next_test_ms) >= 0) {
    // Never over 10 % airtime: the period is at least 10 x the message's airtime (and at least 2 min).
    const uint32_t air = testAirtimeMs(g_test_text, g_mc_started ? g_mc_node.nodeName() : "DualMesh");
    const uint32_t period = g_test_period_ms > 10 * air ? g_test_period_ms : 10 * air;
    g_next_test_ms = millis() + period;
    const bool ok = sendToConv(g_test_conv, g_test_text);  // shown in Chat (answers make sense)
    dm::DLOG.dbg("[TEST] test message to %s \"%s\" %s (next in %lu s)\n", g_test_conv, g_test_text,
                    ok ? "queued" : "ERROR", (unsigned long)(period / 1000));
  }
  // The keyboard's ESP32-C3 starts slower than us: retry during the first 15 s.
  static uint32_t kb_retry = 0;
  if (!g_kb.present() && millis() < 15000 && millis() - kb_retry > 2000) {
    kb_retry = millis();
    if (g_kb.begin(18, 8, 0x55, g_store.getInt("keyboard_raw_mode", 1) != 0))
      dm::DLOG.println("[UI] keyboard found (I2C 0x55)");
  }
  saveDetPeaksIfChanged();
  static uint32_t seen_cal = 0;
  if (g_sched && g_sched->stats().calibrations != seen_cal) {
    seen_cal = g_sched->stats().calibrations;
    printPlan();
  }
  if (millis() - last >= 10000) {
    last = millis();
    printStats();
  }
  g_wifi.tick();
  g_mqtt.tick(g_wifi.state() == WifiMgr::State::Connected);
  g_mt_node.tick(millis());
  if (g_mt_app) {
    g_mt_phone.loop();
    g_mt_ble.loop();
  }
  g_gps.tick();
  advertsTick();
  sosTick();
  static uint32_t mt_tx_logged = 0;
  if (g_mt_tx_done != mt_tx_logged) {
    mt_tx_logged = g_mt_tx_done;
    dm::DLOG.dbg("[MT] packet sent (%lu in all)\n", (unsigned long)mt_tx_logged);
  }
  if (g_disp_ok) g_ui.tick();  // draws only what changed
  dm::DLOG.flush();             // at most every 30 s (or at 16 KB)
  if (g_dl_test) {  // monitor G
    char m[80];
    const dm::dl::State s = dm::dl::poll(m, sizeof(m));
    if (s == dm::dl::State::Done || s == dm::dl::State::Failed) {
      const char* t = dm::dl::text();
      dm::DLOG.printf("[DL] test %d: %s, %u characters: %.120s\n", g_dl_test, m, unsigned(strlen(t)), t);
      if (g_dl_test == 1) {
        char url[160];
        snprintf(url, sizeof(url), "%sversion.txt", dm::dl::kLatest);
        g_dl_test = dm::dl::startText(url) ? 2 : 0;
      } else {
        g_dl_test = 0;
      }
    }
  }
  g_dl_kbd.tick();
  g_dl_lang.tick();
  g_dl_maps.tick();
  g_ota_ui.tick();
  bleConnectTick();
  updateCheckTick();
  if (g_restart_at && int32_t(millis() - g_restart_at) >= 0) {
    if (g_restart_launcher) {
      // The launcher only starts at power-on and after deep sleep; a software restart goes
      // straight back to DualMesh. Half a second of deep sleep gives the launcher (the partitions
      // are not touched), so the saved firmware can be installed.
      dm::DLOG.println("[OTA] restarting via deep sleep, so the launcher starts");
      dm::DLOG.flush(true);
      delay(50);
      esp_sleep_enable_timer_wakeup(500000);
      esp_deep_sleep_start();
    }
    dm::DLOG.println("[MENU] restarting (radio settings, import or firmware update)");
    dm::DLOG.flush(true);
    delay(50);
    esp_restart();
  }
  delay(5);
}
