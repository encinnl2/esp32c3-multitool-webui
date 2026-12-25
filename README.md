# ESP32-C3 SuperMini MultiTool (Web UI)

Standalone ESP32-C3 SuperMini firmware with a built-in, self-hosted web control panel. No serial console or companion app is needed: the radio loads its own Wi-Fi AP and serves the dashboard at `http://192.168.4.1/`. All Wi-Fi modes (and BLE advertising) run at the maximum transmit power supported by the chip (20 dBm).

## Features

- **Wi-Fi scan** — SSID, BSSID, channel, RSSI and security type (up to 40 results).
- **Deauth** — targeted 802.11 deauthentication against the selected AP, including sniffed client MACs.
- **Deauth All** — channel-hopping deauth across channels 1–13 using a promiscuous sniffer to find APs and clients.
- **Beacon Spam** — random or user-supplied SSID list, randomised BSSIDs, channel-hopping 802.11 beacon injection.
- **Captive Portal** — open AP with wildcard DNS hijack and a sign-in page; submitted logins are shown in the control panel.
- **Evil Twin** — clones the selected AP's SSID on its channel as an open AP with the captive portal, optionally deauthing clients from the real AP.
- **BLE Spam** — rotating random BLE advertising addresses with Apple proximity/action, Google Fast Pair, Samsung watch, Microsoft Swift Pair and Flipper-style payloads.
- **Wi-Fi repeater (NAT)** — AP+STA mode with lwIP NAPT: joins an upstream 2.4 GHz network and shares it through the local AP with its own DHCP server and upstream DNS. Optional custom local SSID/password, timed or until stopped.
- **Maximum TX power** — every Wi-Fi mode (AP, attacks, portal, evil twin, home link, repeater) requests 20 dBm (`WIFI_POWER_20dBm`), the top of the ESP-IDF 5.5 mapping table for ESP32-C3; BLE spam advertises at 20 dBm.
- **Wi-Fi OTA update** — upload an app-only `.bin` from the browser; it is written to the inactive OTA slot and the device reboots.
- **Home Wi-Fi link** — optional AP+STA mode so the control panel and OTA are also reachable from your router's LAN.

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
esptool.py --chip esp32c3 --baud 460800 write_flash 0x0 esp32c3_multitool_1.1.0_merged.bin
```

If the USB serial port does not appear, hold **BOOT**, tap **RST**, then release **BOOT** to enter download mode. The firmware is built with USB CDC on boot enabled, so the serial console appears on the native USB port at 115200 baud after flashing.

## First boot and web UI

1. Connect your phone or computer to the Wi-Fi AP:
   - SSID: `C3-MultiTool`
   - Password: `multitool123`
2. Open <http://192.168.4.1/>.
3. Everything is controlled from the dashboard: scan, select an AP row, then start the desired action. The banner at the top shows the active mode and a **STOP / RESTORE AP** button.

### Modes and timing

- **Duration** is in seconds (`0` = no timer). Timed Wi-Fi attacks restore the normal `C3-MultiTool` AP when the timer expires.
- **Deauth (single AP):** the control AP moves to the target's channel but keeps the SSID `C3-MultiTool` / `multitool123`, so you can reconnect and stop it manually while it runs.
- **Deauth All / Beacon Spam:** these hop channels 1–13. The AP hops with the radio, so the browser cannot stay reliably connected. Use a positive duration (e.g. 30–120 s); the normal AP returns automatically. Duration `0` runs until you send `stop` over serial or power-cycle.
- **Captive Portal:** restarts the softAP as an open network with your chosen SSID (default `Free WiFi`, channel 1). Visitors get the sign-in page at `/` (and via captive-portal probes). Your control panel stays at **`/admin`**, protected by HTTP Basic auth (`admin` / `c3admin`). Captured entries are stored in RAM only (max 20) and appear in the **Captured Credentials** card.
- **Evil Twin:** clones the selected AP's SSID and channel as an open AP, starts the wildcard DNS captive portal at `/`, and optionally deauths the real AP's clients to push them onto the clone. Admin panel: **`/admin`** (`admin` / `c3admin`).
- **BLE Spam:** keeps the normal AP online while advertising rotating BLE payloads. Choose a preset and duration, or set duration `0` and press **Stop**. The 2.4 GHz radio is shared with Wi-Fi, so web requests are slower while BLE spam runs.
- **OTA Firmware Update:** upload the **app-only** `.bin` (not the merged 4 MB image). The progress bar shows upload state; the device reboots when flashing completes. If you are in portal/evil-twin mode, log in at `/admin` first.
- **Home Wi-Fi (AP + STA):** joins your router while keeping `C3-MultiTool` online; the status bar shows the router IP to use for the UI/OTA. **Unlink / back to AP only** disconnects STA. Stopping an attack also returns to AP-only mode.
- **Wi-Fi Repeater (NAT):** select an AP in the scan table (or type an SSID), enter the upstream password (empty for open networks), optionally set a separate local AP SSID/password and a duration (`0` = until Stop), then press **Start Repeater**. The firmware switches to AP+STA, keeps the local AP on `192.168.4.1`, enables lwIP NAPT once the upstream link gets an IP, and advertises the upstream DNS server to DHCP clients. Selecting a row in the scan table pins that AP's BSSID; a typed SSID uses the strongest scanned AP with that name when available. By default the local AP copies the upstream SSID/password (including a 64-hex-digit raw PSK), so your devices can use the same credentials as the original network; setting a separate local SSID/password gives the repeater its own name. The page at `192.168.4.1` / banner shows upstream IP, local AP name, NAT state, DHCP DNS and client count. If the local SSID changes, reconnect to it and open `http://192.168.4.1/` to stop. **Stop / Restore AP** (or `/api/stop`) disables NAPT, leaves STA mode and restores `C3-MultiTool`.
- **Signal strength:** all Wi-Fi modes call `WiFi.setTxPower(WIFI_POWER_20dBm)`, raising the previous 8.5 dBm (idle/portal/evil) and 15 dBm (attacks) settings to 20 dBm, the maximum accepted by ESP-IDF 5.5 on ESP32-C3. The dashboard header shows the active TX power (`tx 20.0 dBm`). Use a stable 5 V USB supply rated for at least 500 mA, since TX peaks at 20 dBm are the highest current draw of the chip.

### Serial fallback (115200 baud)

The web UI is the primary interface, but a minimal serial console is available:

```
help | status | scan | stop | creds | reboot
```

## HTTP API

All POST endpoints accept `application/x-www-form-urlencoded` and return JSON (`{"ok":true}` or `{"ok":false,"error":"..."}`). In portal/evil-twin mode every `/admin`, `/api/*` and `/update` request requires Basic auth (`admin` / `c3admin`).

| Method | Path | Parameters | Purpose |
| --- | --- | --- | --- |
| GET | `/` | — | Dashboard in idle/attack modes; captive portal page in portal/evil-twin modes |
| GET | `/admin` | Basic auth in portal modes | Dashboard always |
| GET | `/api/status` | — | Mode, uptime, heap, AP/STA info, counters, timer |
| GET | `/api/aps` | — | Last scan results |
| POST | `/api/scan` | — | Schedule a blocking Wi-Fi scan |
| POST | `/api/deauth` | `idx`, `duration` | Deauth selected scan result |
| POST | `/api/deauthall` | `duration` | Channel-hopping deauth on channels 1–13 |
| POST | `/api/beacon` | `duration`, `ssids` (newline-separated, optional) | Beacon spam |
| POST | `/api/ble` | `preset=all\|apple\|google\|samsung\|microsoft\|flipper`, `duration` | BLE spam |
| POST | `/api/portal` | `ssid`, `ch`, `duration` | Captive portal |
| POST | `/api/evil` | `idx` (or `ssid` + `ch`), `deauth=0\|1`, `duration` | Evil twin |
| POST | `/api/stop` | — | Stop current activity and restore idle AP |
| POST | `/api/wifi` | `ssid`, `pass` | Link router in AP+STA mode |
| POST | `/api/repeater` | `ssid`, `pass`, `apssid` (optional), `appass` (optional), `duration` (default 0), `bssid` (optional) | Start NAT repeater (AP+STA + NAPT); local AP defaults to upstream SSID/password; `bssid` pins a scanned upstream AP |
| POST | `/api/unlink` | — | Disconnect STA and restore AP-only mode |
| POST | `/api/reboot` | — | Reboot the device |
| GET | `/api/creds` | — | Captured portal entries |
| POST | `/api/creds/clear` | — | Clear captured entries |
| POST | `/capture` | `email` (or `username`), `password` | Portal form submission |
| POST | `/update` | multipart field `firmware` | OTA upload of app-only `.bin` |

Captive-portal probe paths (`/generate_204`, `/hotspot-detect.html`, `/connecttest.txt`, `/ncsi.txt`, etc.) redirect to the portal while portal/evil-twin mode is active.

## Build from source

### Arduino IDE

1. Install **esp32** by Espressif Systems **3.3.4** in Boards Manager.
2. Install **NimBLE-Arduino 2.3.8** in Library Manager.
3. Open `esp32c3_multitool/esp32c3_multitool.ino`.
4. Board settings: **ESP32C3 Dev Module**, **USB CDC On Boot: Enabled**, **Flash Size: 4MB**, **Partition Scheme: Minimal SPIFFS**.
5. Build and upload.

### arduino-cli

```bash
arduino-cli config init --overwrite
arduino-cli config add board_manager.additional_urls https://espressif.github.io/arduino-esp32/package_esp32_index.json
arduino-cli core update-index
arduino-cli core install esp32:esp32@3.3.4
arduino-cli lib install "NimBLE-Arduino@2.3.8"
arduino-cli compile \
  --fqbn "esp32:esp32:esp32c3:FlashSize=4M,PartitionScheme=min_spiffs,CDCOnBoot=cdc" \
  --output-dir build esp32c3_multitool
```

The GitHub Actions workflow (`.github/workflows/build.yml`) compiles every push to `main`, merges the 4 MB image, checks the app fits the OTA slot, uploads a build artifact, and refreshes the `latest` release.

## Repo layout

```
.github/workflows/build.yml         CI build, merged image, rolling release
esp32c3_multitool/
  esp32c3_multitool.ino             Arduino entry point
  app.h / app.cpp                   Radio state machine, sniffer, deauth, beacon, portal, BLE, repeater/NAT, OTA, HTTP server
  web_assets.h                      Embedded dashboard and captive portal page
```

## Limitations

- ESP32-C3 is a single-band 2.4 GHz, single-radio chip. Channel-hopping attacks (Deauth All, Beacon Spam) and scans interrupt AP connectivity; BLE and Wi-Fi share airtime.
- Repeater mode is limited by the single radio: the local AP and upstream STA must share the upstream's channel, so real-world throughput is roughly halved, and upstream must be a 2.4 GHz network. The local AP subnet is `192.168.4.0/24`, so an upstream router using that same subnet cannot be repeated without changing one side. Clients that connect before the upstream link is up may keep the fallback DNS (`1.1.1.1`) until they renew their DHCP lease; reconnect if DNS does not work on a restricted network. The repeater config is RAM-only (lost on reboot).
- Deauth/evil-twin effectiveness depends on client and AP support (WPA3/PMF and some patched clients ignore forged deauth frames).
- Captured credentials and scan results live in RAM and are lost on reboot.
- 5 GHz networks are not supported.
- Maximum RF power is 20 dBm for Wi-Fi and BLE (ESP-IDF cap on ESP32-C3); actual radiated range depends on the antenna, enclosure and regulatory limits in your region.

Built for security testing on networks you own or are authorized to assess.
