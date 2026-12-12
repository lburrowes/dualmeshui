# Changelog

What is added, changed and fixed in each DualMesh firmware release. The newest version is at the
top. A release is only built when its version has a section here (`tools/release.py check`).

## [0.1.12] - unreleased

### Fixed
- MeshCore DMs: when your newest DM to a contact gets no receipt, the chat shows why it usually
  happens (the other node does not have you as a contact, or has an old key, so it cannot read the
  DM and stays silent) and a **Send advert** button that sends a flood advert in one tap.
- Meshtastic DMs: a message that another node was heard repeating, but whose receipt (ACK) never
  came back, now shows "sent to mesh" instead of "FAILED", as the Meshtastic app does. The debug log
  says `SENT TO MESH (relayed, but no ACK)`. Only a DM that nobody was heard repeating after
  3 attempts is FAILED.

### Added
- Home: the new start screen with six large tiles (Channels, Contacts, Map, Radio, SOS, Settings),
  a status line (time, MeshCore/Meshtastic on or off, battery) and unread counts on the tiles. Tap a
  tile, press its key (C N M R S), or move the trackball and click.
- Quick replies in the chat ("OK", "On my way", "Where?" and your GPS position): one tap sends.
  A Send button next to the input.
- Alt+H goes Home from anywhere.
- A bottom bar on the main screens: Chats, Contacts, Home, Map, Settings, with unread badges. Tap
  to switch; with the trackball, up from the top of a list reaches the bar and left/right switches.
- Chats: every channel and DM in one list, newest first, with the last message, its time, the
  network tag and unread count. One tap opens the conversation; drag the list with a finger. The
  last row, "Manage channels", opens the channel page (add, join, scan, hide).
- Home is now a dashboard: MeshCore and Meshtastic cards (on/off, nodes heard; a tap opens their
  settings), the newest message (a tap opens it), GPS (a tap opens the map) and SOS. Keys: C Chats,
  N Contacts, M Map, S Settings.
- Quick replies are your own: Settings > Messages > Quick reply 1-5 (empty = not shown) and
  "Position button". The row scrolls sideways with a finger when they do not fit.
- The chat list on the T-Deck is filled from the SD card at start (the last message of each
  conversation), so Chats and Home show the history right after a restart.

### Changed
- The main screens (Home, Chats, Contacts, Map, the Settings home) have a thin 22 px status bar
  (screen name or a short note, MC, MT, GPS, battery, time) instead of the header; a conversation, a
  settings page or a subscreen keeps the header with its back button. Back from a chat goes to the
  list it was opened from (Chats, Contacts or Channels).
- The map's buttons are 40 px (four fit between the two bars).
- Touch first: the 22 px tab bar is replaced by a 36 px header with a back button (list → Home,
  chat → list, a subscreen → where it was opened from) and the screen's title; tapping the title of a
  chat opens the channel's/contact's menu (was the title line).
- Contacts and Channels have tall rows with a blue MC / amber MT tag, and one tap opens the chat
  (before: one tap selected, a second opened). The selection bar is only shown while the trackball
  is used.
- The map's buttons are larger (44 px); the OpenStreetMap credit moved to the bottom left.
- Backspace on the map goes Home (was the tab bar); left from the first tab with the trackball goes
  Home. Settings shows 6 rows (the header is taller).
- A full-screen QR code (Bug report) closes with a tap.
- Settings, touch first: it opens on a category home with MeshCore and Meshtastic as two cards (on/off,
  preset or region, power, send/position at a glance) and the other groups as tiles. Each group has its own
  page with real controls: switches for on/off, - / + steppers for numbers, buttons for 2-3 choices, a
  picker page for long lists (presets, regions, languages; type to filter), and text fields. Settings that
  need a restart have a ↻ mark. Changes collect in a Save / Cancel bar at the bottom. The header's back
  button and Backspace go one level back; the trackball moves through the same pages.
- Home's Radio tile opens Settings with the two networks on top (Status is a tile there).

## [0.1.11] - 2026-12-07

### Added
- Settings > MeshCore > "Path hash size" (auto/1/2/3): bytes per repeater in the path of what we send
  as flood. auto = the MeshCore preset's value, otherwise 1.

### Fixed
- The path hash size chosen in the MeshCore app (or by its preset) was accepted but ignored: every
  flood was sent with 1-byte hashes. Now the app's choice is saved, used at once for all floods
  (messages, adverts, ACKs, requests), and reported back to the app.

### Supporters
- James Osborn – thank you for the donation and support!

## [0.1.10] - 2026-12-05

### Added
- Alt + letter types a symbol in every language, like AltGr on a PC: Alt+E €, Alt+L £, Alt+Y ¥,
  Alt+C ©, Alt+R ®, Alt+T ™, Alt+D °, Alt+S §, Alt+M µ, Alt+X ×, Alt+P ±; the bar shows the key's
  other symbols (e.g. Alt+E: € ¢ £ ¥). On an older keyboard in character mode (Alt cannot be read)
  the symbols are in the letter's bar instead (e: € ¢ £ ¥).

### Changed
- The special characters on letters now follow the screen language: Danish gives å æ ø, English gives
  none, so no Danish bar pops up in English. The setting "Keyboard layouts" is replaced by "Extra
  characters" (empty by default) for another language's characters, e.g. `de` or `latin`.

### Fixed
- Typed text was run through the screen translation: in Danish a single typed "E" showed as "Ø" (east)
  until the next letter. The input line and typed setting values (names) are now shown as typed.
- A tab with unread messages (e.g. "Channel*") was shown in English even when the screen language is
  Danish; it switched to "Kanal" only after the messages were read.

## [0.1.9] - 2026-11-30

### Changed
- The firmware file now says what it is: its built-in app name is "DualMesh" with the firmware
  version (before, like every Arduino app, "arduino-lib-builder"). Tools such as esptool and
  launchers can use it to recognize a DualMesh update.

### Fixed
- Hardening (found by a Semgrep scan): the MQTT bridge's JSON and log lines built in parts can no
  longer write past their buffer, even with texts and names far longer than real ones; the MQTT
  buffer is also larger. No real message was long enough to hit it.

## [0.1.8] - 2026-11-29

### Added
- Settings > System > "Debug log": a detailed log for troubleshooting (statistics every 10 s, every
  received packet, message texts and positions) and a list of the settings. Private settings (names,
  channel names, servers, passwords, PINs, keys) are never written to the log.

### Changed
- The log is minimal by default: boot information, events, errors and a status line every 10 minutes.
  Message texts and positions are only logged with the debug log on.
- Downloads (map packs, languages, firmware updates, Opencaching) wait while another secure connection
  is being set up, so two at once can no longer run the memory low.
- English is now the firmware's source language: all screen texts, log lines and the serial
  monitor are English, and Danish is a built-in translation (Settings > System > Language).
  Saved settings with Danish values (for example "præcis") are converted automatically.
- Serial monitor confirmation words are now YES, STORAGE and FORMAT.
- The firmware is about 69 KB smaller (unused parts of the graphics library are left out), so it
  fits in the app partition again when installed under a launcher.
- Bug reports use the new "Bug report" issue template; the report page reads logs from both
  this and older firmware.

### Fixed
- The map only used two or three map packs at a time; the rest were silently skipped, so moving
  from one pack's area into the next could show an empty map. The map now knows every pack on
  the SD card (up to 4096) and opens the ones that cover what is on screen (up to four at a
  time), so a whole country in many packs works as one map.

## [0.1.7] - 2026-11-28

### Fixed
- Keyboard typed garbage on some T-Deck Plus units: one key press gave a string of wrong
  characters (for example "b" gave "W SZGCF"), so a WiFi password could not be typed. The
  keyboard firmware on these units does not support the raw mode DualMesh uses; DualMesh now
  detects this on the first key press and switches to character mode by itself. (#1, #3)

### Changed
- The language setting is called "Language" (and "Sprog" in Danish) instead of
  "Sprog / Language"; it follows the chosen language like all other settings.

## [0.1.6] - 2026-11-24

### Fixed
- Under the T-Deck Launcher, *Restart now* after a firmware update was saved on the SD card
  started DualMesh again instead of the Launcher. It now restarts into the Launcher, so the new
  firmware can be installed right away.

## [0.1.5] - 2026-11-24

### Added
- Map packs for the whole world: *Get map packs* now opens a catalog in layers
  (continent > country > packs). New countries appear as they are made, starting with the
  countries closest to Denmark.
- Partially downloaded map packs can be deleted: click a pack marked "% downloaded" in
  *Get map packs* and choose *Resume download* or *Delete from SD card*. *Map packs* on the
  map also lists partial files, so you can delete those that are no longer in the catalog.
- Update notice: when WiFi connects (also right after start-up), DualMesh checks GitHub for a
  newer firmware. If there is one, a pop-up offers *Update now* (opens *Update firmware*) or
  *Later*. If you already have the newest, nothing is shown. Checked once per start and every
  24 hours.

### Changed
- The map catalog is read from `maps/catalog.txt`. Firmware before 0.1.5 keeps using the old
  single list (`maps/index.txt`), which is no longer extended.

## [0.1.4] - 2026-11-23

### Fixed
- Map pack names: a pack could be shown with escape codes instead of letters (for example
  "FÃ¦r..."). The name now comes from the file name, so it matches the catalog.

## [0.1.3] - 2026-11-23

### Fixed
- Boot loop when Bluetooth was turned on with a long node name (more than 17 characters). The
  Bluetooth name is now shortened to fit the advertisement.

### Added
- The release includes `dualmesh-licenses.zip` with the license texts of everything built into
  the firmware.

## [0.1.2] - 2026-11-23

### Added
- Runs under bmorcelli's T-Deck Launcher, which is now detected. *Update firmware* then saves the
  new firmware on the SD card (checked with SHA-256), shows how to install it from the launcher and
  has a *Restart now* button.

### Changed
- The confirmation words follow the language setting (RESET, ERASE ALL, USE EFUSE); the Danish
  words still work.
- *Reset DualMesh* keeps your map packs.
- The *SD as USB drive* screen follows the language setting.

### Fixed
- Values on the right of sub-screens were cut off (for example the satellite line in GPS status).
- Numbers on the *SD as USB drive* screen were shown in Danish.

## [0.1.1] - 2026-11-23

### Fixed
- Downloads from GitHub (firmware updates, keyboard layouts, languages, map packs) failed because
  of the certificate chain and too little internal RAM. 0.1.0 cannot update itself: install 0.1.1
  or newer with the flash page.

## [0.1.0] - 2026-11-23

### Added
- First release: MeshCore and Meshtastic on one SX1262 radio with a time-sharing scheduler,
  channels, direct messages, contacts, maps with GPS, the MeshCore and Meshtastic apps over
  Bluetooth, MQTT bridge, SOS, encrypted storage on the SD card, firmware update over WiFi and
  downloads from GitHub.
