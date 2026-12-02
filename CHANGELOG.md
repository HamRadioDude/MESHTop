# Changelog

Updates keep your settings: flash the UPDATE file at 0x10000 without erasing. A new panel needs the FULL file at 0x0.

## 3.1.32, and 4.0.0-alpha8 for the ESP32-P4 panels (test builds)
Emoji in colour, to read and to send.
- **Emoji in messages are shown.** Until now they were left out: "On my way" with a thumbs up read "On my
  way", and a reply that was only a thumbs up was an empty bubble. Now 1,414 emoji are drawn in colour on every
  screen: MESH chats, CHATTER, FEED, alerts, the map and the lists. Chats saved before this update show theirs too.
- **Emoji in names are shown** instead of being left out (3.1.29 dropped them to get rid of the boxes).
  **Show emoji in names** on the settings page, under DISPLAY, switches back to plain names.
- **Send emoji.** The message box has an **Emoji** button above the keyboard: four pages of thirty (faces and
  hands; hearts and signs; radio, gear and places; weather, food and animals). **abc** goes back to the letters.
- **The length limit counts what the radio counts.** It was 140 characters, but the mesh counts bytes and an
  emoji is 4 or more. The message box now shows how much room is left and doesn't add an emoji that no longer
  fits. A message that is too long is never cut through the middle of an emoji.
- One backspace removes a whole emoji, including the hidden mark some of them carry.
- **What looks different from a phone:** combined emoji show as their parts. A flag shows as its two letters,
  a skin tone as the plain yellow version, a family as separate faces. Characters that are neither Latin
  letters nor emoji are still left out.
- The pictures are Google's Noto Color Emoji (SIL Open Font License 1.1, see `licenses/NotoColorEmoji-OFL.txt`),
  scaled to two sizes and stored in 16 colours each by the new `tools/make_emoji.py`. They add 0.8 MB to the
  firmware and are read straight from flash, so they take next to no memory.
- **No more boxes on FEED's second line,** in alert text or on the watch chips of the Find screen (places the
  3.1.29 clean-up had missed).
- Fixed: after the day/night theme switched, an open chat jumped back to the oldest message shown.
- Fixed: the "Found in N s" line under Find a route lost its last character or two.
- For developers: 26 new simulator checks (88 in all), now also clean at the P4's 1024 x 600. Symo's Linux
  build will need `src/ui/emoji_font.cpp` and `src/ui/emoji_data.c` added to its file list.
- `CREDITS.md` now names the people who have contributed, not only the projects MESHtop builds on.

## 3.1.31, and 4.0.0-alpha7 for the ESP32-P4 panels (test builds)
- **Florida Mesh added to the CoreScope server list** on the settings page (`https://analyzer.mc.flmesh.us`).
  Checked: it answers the same way as the other servers, with 62 observers from Key West to Pensacola.

## 3.1.30, and 4.0.0-alpha6 for the ESP32-P4 panels (test builds)
Privacy for saved chats. Chats saved to the memory card are plain text, private channels and direct messages
included, and until now anyone on the same Wi-Fi could read them on the settings page.
- **The settings page's Messages view asks for a PIN.** The 6-digit PIN is made at first start and shown on
  the panel: MESH > My radio > Saved chats > Show PIN. A browser that has entered it stays unlocked until the
  panel restarts. Five wrong tries lock the page for five minutes.
- **Keep one chat off the card.** Open the chat and tap the card button at the top: "Don't save this chat".
  The button is amber while a chat isn't being saved. Works for channels and direct messages.
- **Delete saved history** from the panel: one chat ("Delete its history" in the same menu) or everything
  (MESH > My radio > Saved chats > Delete all saved chats). It is removed from the card and from the screen.
- The Messages page and the panel now say plainly that saved chats are not encrypted.

## 3.1.29, and 4.0.0-alpha5 for the ESP32-P4 panels (test builds)
- **Names with emoji no longer show empty boxes.** Node, contact, channel and chat names now go through the
  same clean-up as message text: characters the panel's font can't draw are dropped, and the spaces they leave
  are tidied. A name made only of emoji shows the start of the node's ID instead of nothing. This changes only
  what is shown: stored names, search and channel matching are untouched. Reported by Symo.

## 4.0.0-alpha4 for the ESP32-P4 panels (test build)
- From the first full log of a real panel: the ESP32-C6 came with firmware too old to report a version or
  to do Bluetooth, and the panel crashed when the link to the C6 ran out of internal memory.
- **STATUS has an "Update the Wi-Fi chip" button** when the C6's firmware is older than this build expects. It
  downloads Espressif's matching firmware (checked against the certificate list, unlike the stock updater),
  hands it to the C6 and restarts. The C6 keeps its old firmware unless the whole file arrives and passes its check.
- Bluetooth stays off while the C6 can't do it, instead of retrying for ever ("HCI wait for ack returned 19").
- The screen's drawing buffer moved to PSRAM, which gives the C6 link about 80 KB more internal memory.
- The card is tried three times at start-up.
- A long log line no longer holds up the screen (it took 344 ms).

## 4.0.0-alpha3 for the ESP32-P4 panels (test build)
- Confirmed on a real panel with alpha2: the screen, touch and Wi-Fi through the ESP32-C6 work.
- Includes the Welcome screen fix from 3.1.28.

## 3.1.28 (test build)
- **Fixed the Welcome screen staying up after joining Wi-Fi.** On a new panel, picking your network from the
  list on the screen connected fine but left the Welcome screen showing "Connected to ..." until a restart.
  The panel now moves on by itself. (Joining through the phone hotspot page was not affected.)
- No other change for the CrowPanel 7" (ESP32-S3). Under the hood, the screen size and the card's file system
  are now build settings, for the ESP32-P4 panels.

## 4.0.0-alpha2 for the ESP32-P4 panels (test build)
- First result from a real panel (V1.1, chip before revision 3): alpha1 starts and shows a picture, with lines
  and glitches across it.
- Fixed the likely cause: what was drawn stayed partly in the CPU's cache, and the screen hardware reads the
  frame buffer straight from memory. Each drawn strip is now pushed out of the cache.

## 4.0.0-alpha1 for the ESP32-P4 panels (first test build, untested on hardware)
- **New panel: Elecrow CrowPanel Advanced 7" with the ESP32-P4** (1024 x 600; the 9" and 10.1" share its wiring).
  Hardware V1.1 and V1.2. Two files, for the two generations of the P4 chip (before revision 3, and 3 or later).
- New for it: MIPI-DSI screen driver (EK79007), GT911 touch, backlight, the card on SDMMC, and Wi-Fi and Bluetooth
  through the panel's ESP32-C6 (ESP-Hosted). Every start-up step is logged.
- Screens are laid out for the bigger display: the screen size is now a build setting, and MAP, FEED, CHATTER,
  MY NODES, MESH, STATUS and the set-up screen use the extra room. The map keeps up to 40 tiles in memory.
- Known limits of this first build: cards must be FAT32 (no exFAT yet); no sound; nothing has run on a real
  panel yet.
- The ESP32-S3 panel's firmware is unchanged by this (3.1.27).

## Unreleased
- **MESHtop on Linux and Raspberry Pi** (new build target, in `linux/`; see `linux/README.md`), contributed by
  Symo: the panel's own code in a desktop window, or full screen at boot on a Raspberry Pi with an HDMI or DSI
  touch screen. Your companion radio connects by USB (companion USB firmware). Nothing changes for the panel.
  It was written against 3.1.4 and needs updating to build with this source (see the pull request).

## 3.1.27 (test build)
- **Fixed map tiles going black one at a time and coming back** (new in 3.1.26). When PSRAM was under 800 KB
  the cache let go of its least-used tile even if the map was showing it; the map read it from the card again,
  memory dipped again, and so on. Now only tiles the map isn't showing are let go. Tiles on screen are only
  taken when memory is really low (under 400 KB), where the panel would otherwise crash.

## 3.1.26 (test build, replaced by 3.1.27)
- **Fixed a crash when opening a long chat** (seen in 3.1.24: "LoadProhibited" after thousands of failed
  allocations). PSRAM was down to 160 KB, and drawing a 100-message chat needed more than that.
  - 3.1.18's tile decoder kept a second 263 KB work buffer for good, and up to two spare 128 KB tile buffers.
    The decoder now works in one buffer, and spares are only kept while PSRAM is comfortable. About 500 KB back.
  - The map's tile cache is now trimmed once a second when PSRAM is low. Before, it was only trimmed when a
    new tile arrived, and below 400 KB none does, so 16 tiles (2 MB) stayed put while memory ran out. Under
    400 KB free it now drops to 4 tiles and says so in the log.
- **Chats are much lighter.** MESH > Chats shows the latest 40 messages of a chat instead of 100, and only
  redraws rows that changed. Opening or updating a long chat froze the screen for about 0.6 s each time.
- Reading back through a chat no longer jumps to the bottom on every refresh, only when a message arrives or
  you send one.
- **New: join a channel from CHATTER.** With your radio connected, a channel in CHATTER that isn't on your radio
  shows "Join on radio" (Public and #names). Joining only talks to your radio; nothing is sent to CoreScope.

## 3.1.25 (test build)
- **New: search in MESH > People.** Tap Search and type part of a name, or the start of an ID. It searches
  within the filter you've picked (All, People, Repeaters, Rooms, Favorites). While a search is on, the button
  shows it; tap it again to clear.

## 3.1.24 (test build)
- Measurement only, no change in behaviour. The `[mem]` line now names the slowest part of the screen loop
  since the last line (network events, radio data, drawing the screen...) and counts failed memory allocations
  since boot with the size and place of the latest. One line pasted at any time tells the story; the log window
  needn't stay open all night.

## 3.1.23 (test build)
- **New: path hash size.** MESH > My radio has a "Path hash size" card: 1, 2 or 3 bytes per repeater in the
  path of what your radio sends. It shows the radio's current value and only appears when the radio's firmware
  has the setting (MeshCore 1.14+). Repeaters older than 1.14 silently drop 2 and 3 byte packets, so use what
  your local mesh uses. The setting is saved on the radio.

## 3.1.22 (test build, not released)
- The end of the 3.1.17-3.1.21 batch: everything from those builds, checked together. No new changes.
- Still to do: split `ui_radio.cpp` by screen. Spreading the map redraw over frames waits for 3.1.17's
  timings from your panel.

## 3.1.21 (test build)
- No change in behaviour: tidy-ups.
- The network code is split by job: `net.cpp` (Wi-Fi, CoreScope, live feed) and `net_card.cpp` (memory card,
  map tiles, card worker), with what they share in `net_int.h`.
- Old "ScopeThing" names in comments, the simulator and the web User-Agent link now say MESHtop. Storage names
  (`scopething` settings, the card's `/scopething` folder) are unchanged, so updates keep everything.
- The settings web page's rule is written down: its handlers run inside other network calls, so they must stay
  quick and hand work to the network task.
- New radio-side tests (`sim/test_radio.cpp`) run the radio code against a pretend MeshCore radio, and every build
  now also runs the map tile tests.

## 3.1.20 (test build)
- **No more duplicate channels.** Found while looking into the two #nwburbs entries:
  - Joining checked for the exact same name. Now it checks the channel's key, so a channel the phone app saved as
    "#NWBurbs" is recognised as #nwburbs. Opening the same private channel link twice is caught too.
  - If the radio's "OK" got lost over Bluetooth, the radio had saved the channel while the panel thought it
    failed, and trying again took a second slot. Now the panel reads the slot back after every channel change,
    whatever the reply, and won't start another change until that's done.
- A slot that turns out empty no longer leaves its chat behind.
- If a channel is already on your radio twice, the panel says so once, and Channels marks the extra copy
  "Duplicate of slot N: remove one". Until you remove it, repeats of what you send are counted in either copy.
- "Popular near you" no longer offers a channel you've joined under different capitals.

## 3.1.19 (test build)
- **Tiles can't be held back for good any more.** If tile downloads wait 3 minutes for internal memory, the panel
  closes its idle CoreScope connection to free some, and logs that it did. In 3.1.16 the tiles never came back.
- The settings page's chat view can't crash the panel by reading a big log file when memory is short.
- All memory and timing limits are in one file (`src/device/limits.h`), each with why it has its value.
- The two TLS memory lines in `platformio.ini` turned out to change nothing (the code already put TLS buffers in
  PSRAM). They stay, with a note, because removing them rebuilds the framework for no gain.

## 3.1.18 (test build)
- **Good map tiles are no longer deleted.** Decoding a PNG tile needed up to ~800 KB of PSRAM in big pieces.
  After a long run PSRAM is broken into smaller pieces, so decodes failed with over 1 MB free, and the panel took
  that as a damaged file and deleted tiles from `maps/osm`. A new tile decoder uses the chip's built-in inflate
  and work areas taken once and kept, so it needs no new memory per tile, and it says exactly why a decode
  failed. Only a file that is really cut short or garbled is ever deleted. Pixels match the old decoder exactly
  on every map pack tile tested.
- **Fixed internal memory draining, which made secure connections fail** (`esp-aes: Failed to allocate memory`).
  When PSRAM couldn't fit a request, the screen library quietly used internal RAM instead, the RAM Wi-Fi,
  Bluetooth and TLS need. Now only small requests (up to 1 KB) may do that.
- Map tile picture buffers (128 KB each) are reused instead of handed back and taken again, which kept breaking
  PSRAM into pieces.
- If the decoder is ever short of memory, the log says how big the largest free piece of PSRAM is.
- The screen loop runs above the background tasks, so the screen stays smooth while tiles decode and data
  downloads.
- A node list refresh redraws the map once when it finishes, not once per page.

## 3.1.17 (test build)
- Measurement only: the `[mem]` line adds the lowest PSRAM free, tiles held, chat messages, radio frames lost,
  and the longest map redraw and screen loop. Any failed memory allocation is logged with its size and where.
- Skipped-tile messages are summed up once a minute instead of one line per tile.

## 3.1.16 (test build)
- **Map tiles download again with your radio connected.** Tile downloads waited whenever internal memory was
  under 50 KB, but with Bluetooth up the panel normally has about 37 KB, so tiles not already on the card never
  came. Since 3.1.14 secure connections keep their buffers in PSRAM and need far less, so the limit is now 20 KB.

## 3.1.15 (test build)
- **Maps no longer stop loading after many hours.** 3.1.14 held tiles back whenever PSRAM dropped below 640 KB,
  but after a day the panel normally sits around 550-700 KB free, so the map stopped filling in. Tiles now wait
  only below 400 KB, which still leaves the decoder the room it needs.
- **The hourly node refresh works again after a long run.** It downloads 100 nodes a page (about 100 KB) instead of
  250: after many hours PSRAM is too fragmented to find the 256 KB block a big page needed, and every refresh failed.
- **CHATTER uses a fixed amount of memory.** It kept up to 80 messages for every channel CoreScope reports, which
  slowly filled PSRAM over a day. Now 40 per channel and about 800 in all, trimming the quietest channels first;
  the channel that's active right now always keeps its messages.
- The `[mem]` log line also shows the lowest PSRAM, tiles cached and chat messages kept.

## 3.1.14 (test build)
- **Fixed a crash when memory ran low** (seen in 3.1.12 after a while on the map with the radio connected): reading
  a map tile from the card into memory that wasn't there stopped the panel. Tile reads, downloads and decoding now
  check memory first and simply wait (the map asks again a minute later).
- **The map's tile cache gives memory back:** it holds up to 16 decoded tiles (2 MB); when PSRAM runs low it now
  lets the least-used ones go, keeping a screenful.
- **Decoding tiles uses one shared buffer, one at a time**, instead of the card worker and the network task each
  taking their own at once (up to ~1 MB together).
- **More internal memory for Wi-Fi and Bluetooth:** secure connections keep their buffers in PSRAM. They used to take tens of KB of internal RAM each; with Bluetooth up it fell to 736 bytes
  ("esp-aes: Failed to allocate memory").
- **Joining a channel can't overwrite another one.** Each time the radio (re)connects, the panel reads your radio's
  channel list again, slot by slot. Joining during that read (from "Popular near you", say) could put the new
  channel into a slot that only looked free, and the list looked like your other channels had gone. Adding
  channels now waits until the whole list is read, and "Popular near you" only shows after that, so it no
  longer offers channels you've already joined.
- Self-healing of damaged cached tiles (from 3.1.13) only deletes a file that really is damaged, never one that
  failed for lack of memory.

## 3.1.13 (test build, replaced by 3.1.14: don't use)
- Could delete good cached tiles when memory was low (a decode that failed for lack of memory looked like a
  damaged file). Fixed in 3.1.14.
- **Damaged map tiles fix themselves.** A tile in the panel's own download cache (`maps/osm`) that was left
  half-written by a crash or restart used to show as a blurry patch for good. Now, while online, the panel deletes
  the damaged copy and downloads it again. Map packs and WadaMesh's `tiles` folder are never deleted.
- **No more half-written tiles:** downloaded tiles are saved under a temporary name and renamed once complete.
- **Smoother packet lines:** each line gathers speed and settles into where it was heard (eased), instead of
  moving at one steady speed.

## 3.1.12
- **Fixed freezes when the map downloads tiles from the internet** (an area your card has no map pack for).
  The panel kept the tile download's secure connection open, so a CoreScope request (opening CHATTER, say) plus
  the live feed made three at once, and internal memory ran out (Wi-Fi and Bluetooth need it). Now the tile
  connection closes before each CoreScope request, and tile downloads wait while memory is low (the map shows
  a stretched tile there and tries again a minute later).

## 3.1.11
- **Map packs for anywhere, with two questions.** New `make-my-map-pack` scripts (Windows, Mac, Linux) in the map
  pack maker ask where (a city, zip code or "lat, lon") and how many miles, show the size, then make the pack,
  named after the place. No coordinates or command line needed. (Map pack maker 1.1.)
- **Faster with big regional CoreScope servers.** The panel keeps nodes within your radius plus 25 miles (was 100),
  so a server like CascadiaMesh's (4,000+ nodes) leaves far fewer on the panel: quicker map redraws and more free
  memory. My Nodes are still kept wherever they are.

## 3.1.10
- **Radio only, no Wi-Fi needed.** The welcome screen has a **Use without Wi-Fi (radio only)** button: it closes
  the Wi-Fi setup and takes you to MESH to pair your radio. A panel in radio only mode with no Wi-Fi set up starts
  straight into the map, with no setup hotspot and no restarts every 5 minutes. A saved network that isn't there
  is retried quietly in the background.
- **Wi-Fi button on STATUS**: join a network on the screen at any time (it used to be first start only).
- **The clock comes from your radio** when there's no internet time, so times and "gone silent" alerts are right
  off-grid. Internet time still takes over when Wi-Fi is up.
- **The map centres itself offline**: on an area typed as "lat, lon", or else on your radio's own position.
- **The settings page answers while a node list is loading**: the panel serves it between pieces of the download,
  instead of after the whole list (without the separate task that caused the flashing in 3.1.6).

## 3.1.9 (test build)
- Test for the screen flashing since 3.1.6: downloads no longer check how much PSRAM is free before growing their
  buffer. That check walks all of PSRAM and competes with the display. The buffer now simply tries to grow, and
  still skips a reply it has no room for instead of crashing. Otherwise as 3.1.8.

## 3.1.8 (test build)
- Test for the screen flashing in 3.1.6 and 3.1.7: the settings page is served by the network task again, as in
  3.1.5, instead of its own task. Everything else is as in 3.1.7. (The page can be slow again while a node list
  is loading.)

## 3.1.7
- **Fixed the screen flashing and shaking in 3.1.6.** The settings page's new task ran on the same processor core
  as Wi-Fi and Bluetooth, and building pages there competed with the display for memory. It now runs beside the
  rest of the panel's network work, as the screen needs.

## 3.1.6
- **Fixed a crash with big regional CoreScope servers.** Switching servers kept the old server's nodes and piled
  the new ones on top, and a large node list could run the panel out of memory and restart it. Now switching
  servers starts fresh, the panel keeps only nodes within your radius plus a margin (and your My Nodes, wherever
  they are), downloads the list in smaller pages, and skips a reply it has no memory for instead of crashing.
  Changing your area or radius fetches the list again for the new area.
- **The settings page answers quickly** even while the panel is downloading a node list or map tiles: it now
  runs on its own.
- **Pick your CoreScope server from a list** on the settings page: Chicagoland Mesh, CascadiaMesh (Pacific
  Northwest), MSP Mesh (Minneapolis-St. Paul), MeshCore CZ (Czech Republic) and EastMesh (East Coast Australia).
  Choose "Not listed: enter it here" to type any other CoreScope address. A server you already set is kept.
- **The map falls back to your radio when CoreScope can't be reached.** With "CoreScope and my radio" as the data
  source, if CoreScope hasn't been live for 2 minutes (no Wi-Fi, no CoreScope in your area, server down) and
  your radio is connected, the map shows your radio's contacts and the packets it hears, and My Nodes uses what
  your radio knows. The map's corner and the status say so, and it switches back by itself once CoreScope is
  live again. Nothing from your radio is sent to CoreScope.

## 3.1.5
- **No more long CONNECTING spells when CoreScope has a hiccup.** Once an hour the panel refreshes its node list;
  it used to show CONNECTING for the whole refresh even though the live feed was still up, and if the server
  answered with an error it retried non-stop, several times a minute. Now the hourly refresh happens quietly in the
  background (the top bar stays LIVE while the feed is up), keeps the node list it has if it fails, and backs off:
  5, 10, 20, then every 30 minutes. Failures at start back off too: 30 s, 1, 2, 4, then every 5 minutes.
- Plain status words: "CoreScope server not answering (502)" instead of "Server: server error 502", and the log no
  longer adds a misleading "tls: UNKNOWN ERROR CODE" when the server did answer.

## 3.1.4
- **Chats saved on the SD card** (setting: "Keep my chats on the SD card", on by default). Messages you send and
  receive through your radio are kept in `/scopething/chats/`, one file per radio, and put back after a restart
  or update.
- **Messages page** on the settings web page (`/messages`): read the panel's saved chats from your phone's browser.
- **"Leave messages for my phone"** (setting, off by default): the panel no longer collects messages from your
  radio's inbox, so the MeshCore phone app still gets them. MESHtop shows channel messages from what your radio
  hears instead. Direct messages only reach the phone app in this mode, and messages sent from MESHtop never appear
  in the phone app (MeshCore has no way to share that).

## 3.1.3
- **The map no longer goes blank (just a grid) while the panel says CONNECTING.** Map tiles shared one worker
  with the CoreScope downloads, so while the panel was stuck reaching CoreScope, even tiles already on the SD card
  had to wait. The card now has its own worker: tiles on the card always load straight away, and only tiles the
  card doesn't have wait for the internet.
- With a CARTO key set, night mode now still uses your SD card map packs (it used to skip them).

## 3.1.2
- **Your radio's battery on the top bar**: a battery icon and percentage while your companion radio is connected
  (red below 20%). It's worked out from the battery voltage the radio reports every 2 minutes, so treat it as a
  guide; it reads high while charging.
- **Bluetooth link to the companion radio no longer backs up.** When the radio sent data faster than the panel
  took it, the Bluetooth stack ran out of receive buffers ("Failed to allocate buffer, retrying" in the log) and
  stalled. The panel now waits at most 5 ms for room (was 50 ms), holds 256 pending frames (was 64), empties the
  queue in ~10 ms slices instead of 16 frames at a time, and has more Bluetooth buffers (40 for incoming data, was 24; 32 general, was 12).
- Log: `[mem]` lines end with `radio frames lost` (should stay 0); the map tile log starts again after a
  day/night switch.
- README: install steps list more than one web flasher.

## 3.1.1
- Fixed a restart loop on a panel with no saved Wi-Fi (every full install): the setup hotspot was stopped for a
  radio check and only started again if a network had been saved.

## 3.1.0
- **Repeater neighbours**: the repeaters a repeater hears directly, with signal, as a list and on the map.
- **Remote admin**: send owner commands to your repeater and see the answers (after logging in).
- **Find a route**: a fresh route to anyone, there and back, shown on the map.
- **Stretched tiles**: where a map tile isn't available (offline, or past a map pack's top zoom), the next lower
  zoom is enlarged instead of a blank square.
- STATUS › Dimming: dim at night, always, or never.

## 3.0.7
- Map tiles drawn correctly again (3.0.6 showed static and coloured lines: PNG rows read at the wrong width, JPEG
  colours swapped). Tiles appear before they're saved to the card. The tile tests compare every pixel.

## 3.0.6
- **Offline maps on a microSD card** (FAT32 or exFAT), in the same places WadaMesh reads: map packs
  (`/maps/<name>/<name>.pmtiles`, PNG or JPEG), `/maps/osm`, and WadaMesh's `/tiles`. Downloaded tiles are saved
  in `/maps/osm`. STATUS › Map card shows free space, packs and tiles saved.
- New **map pack maker** for your computer (`tools/mappack`).
- Tap your own message that wasn't delivered: Send again, or Copy.

## 3.0.5
- **Data source choice**: CoreScope and your radio, CoreScope only, or your radio only. Radio only never contacts
  CoreScope (enforced at build time by `tools/privacy_check.py`).

## 3.0.4
- No screensaver: when left alone the panel goes back to the map and dims at night. The map's live traffic panel
  folds down to one line.

## 3.0.1 – 3.0.3
- Wi-Fi reconnects paced after a drop, with reasons in plain words.
- Trace route names the right repeater when two share a code, shows progress, and stays live while open.

## 3.0
- Renamed **MESHtop** (from the ScopeThing panel). Routes and traces drawn on the map, "Who can hear me?", radio
  health.

## 2.1.x (ScopeThing panel)
- 2.1.0 added the MESH tab (a MeshCore companion on the panel: chats, people, channels, my radio, setup guide).
- Later 2.1 releases: "heard by N repeaters", trace route, message routes, channel mute, Bluetooth PIN change,
  correct hop counts, and many display, memory and Wi-Fi stability fixes for the CrowPanel.
