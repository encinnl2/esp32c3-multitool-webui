# ESP32-C3 SuperMini MultiTool (Web UI)

Standalone ESP32-C3 SuperMini firmware with a built-in, self-hosted web control panel. No serial console or companion app is needed: the radio loads its own Wi-Fi AP and serves the dashboard at `http://192.168.4.1/`. Wi-Fi modes run at 15 dBm TX power (normal level, avoiding brown-outs on small SuperMini boards); BLE advertising requests 20 dBm.

## Features

- **Wi-Fi scan** — SSID, BSSID, channel, RSSI and security type (up to 40 results).
- **Deauth** — targeted 802.11 deauthentication and disassociation against the selected AP, including sniffed client MACs. Raw management frames are permitted by weakening the precompiled `ieee80211_raw_frame_sanity_check` symbol in `libnet80211.a` at build time and supplying a strong override in `app.cpp`.
- **Deauth All** — channel-hopping deauth/disassociation across channels 1–13 using a promiscuous sniffer to find APs and clients.
- **Beacon Spam** — random or user-supplied SSID list, randomised BSSIDs, channel-hopping 802.11 beacon injection.
- **Captive Portal** — open AP with wildcard DNS hijack and a sign-in page; submitted logins are shown in the control panel.
- **Evil Twin** — clones the selected AP's SSID on its channel as an open AP with the captive portal, optionally deauthing clients from the real AP.
- **BLE Spam** — one persistent NimBLE advertising session per run with rotating random BLE addresses, non-connectable/non-discoverable legacy advertising, and Apple proximity/action, Google Fast Pair, Samsung watch, Microsoft Swift Pair and Flipper-style payloads.
- **Wi-Fi jammer** — fixed-channel flood (channels 1–13) of deauth/disassociation frames against sniffed APs/clients plus randomised beacon frames at 15 dBm. The control AP stays online on the jammed channel with the configured control credentials so you can reconnect and stop it.
- **BLE jammer** — persistent NimBLE session flooding 31-byte random manufacturer-specific advertisements at 20 dBm while the softAP remains online.
- **Wi-Fi repeater (NAT)** — AP+STA mode with lwIP NAPT: joins an upstream 2.4 GHz network and shares it through the local AP with its own DHCP server and upstream DNS. Requires a scanned upstream AP/BSSID so the upstream association can be pinned; resynchronises DHCP DNS when the upstream DNS changes. Optional custom local SSID/password, timed or until stopped.
- **Persistent control AP settings** — control AP SSID (1–32 characters) and password (empty = open, 8–63 characters = WPA2) stored in flash NVS. Applied to the idle control AP, active attacks, home Wi-Fi link and jammer modes; portal/evil-twin/repeater keep their own local AP while active and the saved control credentials apply when they stop or fall back.
- **Transmit power** — every Wi-Fi mode (AP, attacks, portal, evil twin, home link, repeater, jammers) requests 15 dBm (`WIFI_POWER_15dBm`). Earlier builds used 20 dBm, but that can brown out small C3 SuperMini boards and make the control AP disappear, so v1.2.0 stays at a normal level. BLE spam and the BLE jammer request 20 dBm.
- **Wi-Fi OTA update** — upload an app-only `.bin` from the browser; it is written to the inactive OTA slot and the device reboots.
- **Home Wi-Fi link** — optional AP+STA mode so the control panel and OTA are also reachable from your router's LAN, using the saved control AP credentials.

## Hardware

- ESP32-C3 SuperMini (4 MB flash, 400 KB SRAM, 2.4 GHz Wi-Fi + BLE 5, native USB CDC).
- Arduino ESP32 core **3.3.4**, NimBLE-Arduino **2.3.8**, partition scheme `min_spiffs` (two OTA app slots, ~1.875 MB each).
- 5 V via USB-C; the board's GPIO8 LED is left unused.

## Flash a prebuilt image

Download the assets from the [`latest` release](../../releases/tag/latest):

- `esp32c3_multitool_<version>_merged.bin` — complete 4 MB flash image (bootloader, partitions, OTA data, app). Flash at `0x0`.
- `esp32c3_multitool_<version>_app.bin` — app-only image for browser OTA or flashing at `0x10000`.

Full-image flash with esptool:

```bash
esptool.py --chip esp32c3 --baud 460800 write_flash 0x0 esp32c3_multitool_1.2.0_merged.bin
```

If the USB serial port does not appear, hold **BOOT**, tap **RST**, then release **BOOT** to enter download mode. The firmware is built with USB CDC on boot enabled, so the serial console appears on the native USB port at 115200 baud after flashing.

## First boot and web UI

1. Connect your phone or computer to the Wi-Fi AP:
   - SSID: `C3-MultiTool` (default; changeable in **Control AP Settings**)
   - Password: `multitool123` (default; WPA2)
2. Open <http://192.168.4.1/>.
3. Everything is controlled from the dashboard: scan, select an AP row, then start the desired action. The banner at the top shows the active mode and a **STOP / RESTORE AP** button.

The control AP credentials can be changed persistently from the **Control AP Settings** card or `POST /api/apsettings`. Changing the SSID or password disconnects current clients; reconnect with the new credentials and open `http://192.168.4.1/` again. Saved credentials live in the `multitool` NVS namespace and survive reboot and OTA updates.

### Modes and timing

- **Duration** is in seconds (`0` = no timer). Timed Wi-Fi attacks restore the saved control AP on channel 1 when the timer expires.
- **Deauth (single AP):** the control AP moves to the target's channel but keeps the configured control SSID/password, so you can reconnect and stop it manually while it runs.
- **Deauth All / Beacon Spam:** these hop channels 1–13. The AP hops with the radio, so the browser cannot stay reliably connected. Use a positive duration (e.g. 30–120 s); the saved control AP returns automatically. Duration `0` runs until you send `stop` over serial or power-cycle.
- **Captive Portal:** restarts the softAP as an open network with your chosen SSID (default `Free WiFi`, channel 1). Visitors get the sign-in page at `/` (and via captive-portal probes). Your control panel stays at **`/admin`**, protected by HTTP Basic auth (`admin` / `c3admin`). Captured entries are stored in RAM only (max 20) and appear in the **Captured Credentials** card. The portal's open AP is independent of the saved control AP settings.
- **Evil Twin:** clones the selected AP's SSID and channel as an open AP, starts the wildcard DNS captive portal at `/`, and optionally deauths the real AP's clients to push them onto the clone. Admin panel: **`/admin`** (`admin` / `c3admin`).
- **BLE Spam:** keeps the control AP online while advertising rotating BLE payloads from one persistent NimBLE session. Choose a preset and duration, or set duration `0` and press **Stop**. A burst starts about every 150 ms and each random static address is regenerated. The 2.4 GHz radio is shared with Wi-Fi, so web requests are slower while BLE spam runs.
- **Wi-Fi Jammer:** pick a channel (1–13) and duration (default 30 s, `0` = until Stop). The jammer runs on a fixed channel, keeps the control AP up on that channel with the saved control SSID/password, and floods deauth/disassociation frames against sniffed APs/clients plus random beacon frames. To stop it early, reconnect to the control AP on the jammed channel and press **Stop** (or wait for the timer to restore the idle AP on channel 1).
- **BLE Jammer:** floods non-connectable 31-byte random manufacturer advertisements while the softAP stays online. Use a duration (default 60 s, `0` = until Stop) or press **Stop**. BLE and Wi-Fi share the radio, so the dashboard responds more slowly while it runs. Timed expiry stops BLE and leaves the idle AP in place.
- **Control AP Settings:** SSID (1–32 characters) and password (leave empty for an open AP, or 8–63 characters for WPA2). Settings are validated, written to NVS and applied after ~350 ms; the password is never returned by the API or UI. Changes made while portal/evil-twin/repeater is active are stored and applied when the control AP is restored.
- **OTA Firmware Update:** upload the **app-only** `.bin` (not the merged 4 MB image). The progress bar shows upload state; the device reboots when flashing completes. If you are in portal/evil-twin mode, log in at `/admin` first.
- **Home Wi-Fi (AP + STA):** joins your router while keeping the control AP (with its saved SSID/password) online; the status bar shows the router IP to use for the UI/OTA. **Unlink / back to AP only** disconnects STA. Stopping an attack also returns to AP-only mode.
- **Wi-Fi Repeater (NAT):** run a scan first and select an upstream AP in the scan table; its BSSID and channel are recorded and pinned so the STA cannot associate with the local softAP. Typing an SSID manually only works if it matches a scanned result (the strongest matching AP is used); otherwise the request is rejected with HTTP 400. Enter the upstream password (empty for open networks, or 64 hex digits for a raw PSK), optionally set a separate local AP SSID/password and a duration (`0` = until Stop), then press **Start Repeater**. The firmware switches to AP+STA, keeps the local AP on `192.168.4.1`, waits for the AP-start event before enabling lwIP NAPT, and advertises the upstream DNS server to DHCP clients, resynchronising DHCP DNS whenever the upstream DNS changes. By default the local AP copies the upstream SSID/password (including a 64-hex-digit raw PSK), so your devices can use the same credentials as the original network; setting a separate local SSID/password gives the repeater its own name. The page at `192.168.4.1` / banner shows upstream IP, local AP name, NAT state, DHCP DNS and client count. If the local SSID changes, reconnect to it and open `http://192.168.4.1/` to stop. **Stop / Restore AP** (or `/api/stop`) disables NAPT, leaves STA mode and restores the saved control AP; failure to start or a missing upstream BSSID also restores the saved control AP.
- **Signal strength:** all Wi-Fi modes call `WiFi.setTxPower(WIFI_POWER_15dBm)` (normal TX power). 20 dBm can brown out small boards such as the C3 SuperMini and make the softAP disappear, so the firmware stays at 15 dBm. The dashboard header shows the active TX power (`tx 15.0 dBm`). The control AP watchdog checks mode/SSID/IP every few seconds in idle AP mode and restarts the AP if it goes missing. BLE advertising still requests 20 dBm during BLE spam and BLE jammer runs. Use a stable 5 V USB supply rated for at least 500 mA.

### Serial fallback (115200 baud)

The web UI is the primary interface, but a minimal serial console is available:

```
help | status | scan | stop | creds | reboot
```

`status` reports the active mode, AP SSID, scan/BLE/deauth/beacon counters, configured control AP security and jammer counters.

## HTTP API

All POST endpoints accept `application/x-www-form-urlencoded` and return JSON (`{"ok":true}` or `{"ok":false,"error":"..."}`). In portal/evil-twin mode every `/admin`, `/api/*` and `/update` request requires Basic auth (`admin` / `c3admin`, realm `MultiTool Admin`).

| Method | Path | Parameters | Purpose |
| --- | --- | --- | --- |
| GET | `/` | — | Dashboard in idle/attack modes; captive portal page in portal/evil-twin modes |
| GET | `/admin` | Basic auth in portal modes | Dashboard always |
| GET | `/api/status` | — | Mode, uptime, heap, AP/STA info, control AP settings state, repeater/jammer/BLE state, counters, timer |
| GET | `/api/aps` | — | Last scan results |
| POST | `/api/scan` | — | Schedule a blocking Wi-Fi scan |
| POST | `/api/deauth` | `idx`, `duration` | Deauth selected scan result |
| POST | `/api/deauthall` | `duration` | Channel-hopping deauth on channels 1–13 |
| POST | `/api/beacon` | `duration`, `ssids` (newline-separated, optional) | Beacon spam |
| POST | `/api/ble` | `preset=all\|apple\|google\|samsung\|microsoft\|flipper`, `duration` | BLE spam |
| POST | `/api/portal` | `ssid`, `ch`, `duration` | Captive portal |
| POST | `/api/evil` | `idx` (or `ssid` + `ch`), `deauth=0\|1`, `duration` | Evil twin |
| POST | `/api/stop` | — | Stop current activity (including pending jammer/repeater) and restore saved control AP |
| POST | `/api/apsettings` | `ssid` (1–32 chars), `pass` (empty = open, or 8–63 chars = WPA2) | Persist control AP credentials and apply them |
| POST | `/api/jammer/wifi` | `ch` (1–13, default 1), `duration` (default 30; 0 = until Stop) | Start Wi-Fi jammer |
| POST | `/api/jammer/ble` | `duration` (default 60; 0 = until Stop) | Start BLE jammer |
| POST | `/api/wifi` | `ssid`, `pass` | Link router in AP+STA mode |
| POST | `/api/repeater` | `ssid`, `pass`, `apssid` (optional), `appass` (optional), `duration` (default 0), `bssid` (optional; must be scanned/derived if omitted) | Start NAT repeater (AP+STA + NAPT); local AP defaults to upstream SSID/password; upstream BSSID is pinned and required |
| POST | `/api/unlink` | — | Disconnect STA and restore AP-only mode |
| POST | `/api/reboot` | — | Reboot the device |
| GET | `/api/creds` | — | Captured portal entries |
| POST | `/api/creds/clear` | — | Clear captured entries |
| POST | `/capture` | `email` (or `username`), `password` | Portal form submission |
| POST | `/update` | multipart field `firmware` | OTA upload of app-only `.bin` |

`/api/status` includes `apSsid`/`apSecured` (currently running softAP) and `ctrlSsid`/`ctrlSecured` (persisted control AP settings), plus `jammerWifi`, `jammerBle`, `jammerChannel`, `jammerFrames`, `jammerBursts` and `jammerError`.

Captive-portal probe paths (`/generate_204`, `/hotspot-detect.html`, `/connecttest.txt`, `/ncsi.txt`, etc.) redirect to the portal while portal/evil-twin mode is active.

## Build from source

### Patch the ESP32-C3 Wi-Fi library

ESP-IDF 5.5 rejects raw deauth/disassociation/beacon frames in `esp_wifi_80211_tx()` through `ieee80211_raw_frame_sanity_check` inside the precompiled `libnet80211.a`. The firmware supplies a strong override that returns 0, but the archive's symbol must be weakened first so the linker prefers the override. Run this after installing the ESP32 core and again after reinstalling/upgrading it (the CI workflow does this automatically):

```bash
OBJCOPY=$(find "$HOME/.arduino15/packages/esp32/tools/esp-rv32" -type f -path '*/bin/riscv32-esp-elf-objcopy' | head -n1)
NM=$(find "$HOME/.arduino15/packages/esp32/tools/esp-rv32" -type f -path '*/bin/riscv32-esp-elf-nm' | head -n1)
for lib in "$HOME/.arduino15/packages/esp32"/tools/esp32-arduino-libs/*/esp32c3/lib/libnet80211.a; do
  test -f "$lib" || continue
  "$OBJCOPY" --weaken-symbol=ieee80211_raw_frame_sanity_check "$lib" "$lib.tmp"
  mv "$lib.tmp" "$lib"
  "$NM" -A "$lib" | grep -E ' W ieee80211_raw_frame_sanity_check$' >/dev/null
done
```

The symbol should report `W` (weak) in `riscv32-esp-elf-nm -A`; otherwise the linker fails with a duplicate definition of `ieee80211_raw_frame_sanity_check`.

### Arduino IDE

1. Install **esp32** by Espressif Systems **3.3.4** in Boards Manager.
2. Install **NimBLE-Arduino 2.3.8** in Library Manager.
3. Run the `libnet80211.a` patch above for your user account.
4. Open `esp32c3_multitool/esp32c3_multitool.ino`.
5. Board settings: **ESP32C3 Dev Module**, **USB CDC On Boot: Enabled**, **Flash Size: 4MB**, **Partition Scheme: Minimal SPIFFS**.
6. Build and upload.

### arduino-cli

```bash
arduino-cli config init --overwrite
arduino-cli config add board_manager.additional_urls https://espressif.github.io/arduino-esp32/package_esp32_index.json
arduino-cli core update-index
arduino-cli core install esp32:esp32@3.3.4
arduino-cli lib install "NimBLE-Arduino@2.3.8"
# run the libnet80211.a patch above before compiling
arduino-cli compile \
  --fqbn "esp32:esp32:esp32c3:FlashSize=4M,PartitionScheme=min_spiffs,CDCOnBoot=cdc" \
  --output-dir build esp32c3_multitool
```

The GitHub Actions workflow (`.github/workflows/build.yml`) weakens and verifies `ieee80211_raw_frame_sanity_check` in the ESP32-C3 archive, compiles every push to `main`, merges the 4 MB image, checks the app fits the OTA slot, uploads a build artifact, and refreshes the `latest` release.

## Repo layout

```
.github/workflows/build.yml         CI lib patch, build, merged image, rolling release
esp32c3_multitool/
  esp32c3_multitool.ino             Arduino entry point
  app.h / app.cpp                   Radio state machine, sniffer, deauth, beacon, portal, BLE spam/jammer, Wi-Fi jammer, repeater/NAT, control AP prefs, OTA, HTTP server
  web_assets.h                      Embedded dashboard and captive portal page
```

## Limitations

- ESP32-C3 is a single-band 2.4 GHz, single-radio chip. Channel-hopping attacks (Deauth All, Beacon Spam) and scans interrupt AP connectivity; BLE spam, BLE jammer and Wi-Fi share airtime.
- The Wi-Fi jammer is fixed to one configured channel per run; stop it by reconnecting to the control AP on that channel (with the saved control credentials) or let the timer restore channel 1. Jammer/deauth effectiveness depends on client and AP support (WPA3/PMF and some patched clients ignore forged management frames). Only use jamming and deauth on networks you own or are authorized to test.
- Control AP SSID/password persist in NVS; clearing/erasing flash (or NVS) resets them to `C3-MultiTool` / `multitool123`. The password is write-only via the UI/API. Portal, evil-twin and repeater run their own local AP settings while active.
- Repeater mode is limited by the single radio: the local AP and upstream STA must share the upstream's channel, so real-world throughput is roughly halved, and upstream must be a 2.4 GHz network. The local AP subnet is `192.168.4.0/24`, so an upstream router using that same subnet cannot be repeated without changing one side. Clients that connect before the upstream link is up may keep the fallback DNS (`1.1.1.1`) until they renew their DHCP lease; reconnect if DNS does not work on a restricted network. The repeater config is RAM-only (lost on reboot) and requires a scanned upstream BSSID; scan results are RAM-only, so scan again after a reboot.
- BLE spam and the BLE jammer depend on nearby devices accepting non-connectable legacy advertisements; Wi-Fi and BLE share the 2.4 GHz radio, so the web UI may be sluggish while they run.
- Captured credentials and scan results live in RAM and are lost on reboot.
- 5 GHz networks are not supported.
- Wi-Fi TX power is set to 15 dBm (`WIFI_POWER_15dBm`) and BLE advertising requests 20 dBm (ESP-IDF cap on ESP32-C3); actual radiated range depends on the antenna, enclosure and regulatory limits in your region.

Built for security testing on networks you own or are authorized to assess.
