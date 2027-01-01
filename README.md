# BOX-3 dashboard with ESP RainMaker

## Connect an existing BOX-3 to RainMaker

The dashboard reuses saved Wi-Fi. On an unclaimed board, first install the one-time registration image described below. **RainMaker online** indicates a cloud connection, not ownership by your account. Weather, markets and optional voice do not require a RainMaker login.

The **Cloud** tab shows Wi-Fi and RainMaker separately. To verify remote control, adjust brightness in RainMaker Home. **Cloud command received** confirms the device received a cloud write, then shows how many minutes ago it arrived. This history resets at startup. No commands since startup does not mean you need to pair again.

1. **Different networks, phone nearby:** Sign in to ESP RainMaker Home and enable Bluetooth. On the BOX-3 choose **Cloud > Pair BLE** after RainMaker connects. The device restarts in a three-minute pairing mode with voice and Wi-Fi paused. In Home, add a device and scan the displayed QR code or select the displayed BLE device and enter its code. Choose [Skip Wi-Fi](https://github.com/espressif/esp-rainmaker-home/blob/HEAD/src/features/provision/hooks/useSkipWifiProvisioningOffer.ts) if offered. If your app insists on new Wi-Fi credentials, cancel rather than using Wi-Fi setup. Tap **Done** on the BOX-3 after linking, or let the timer expire. The device reboots with saved Wi-Fi. Only secure session and RainMaker endpoints are available during BLE pairing, not network configuration.
2. **Alternatively, on the same local network:** Use [Home](https://github.com/espressif/esp-rainmaker-home/blob/HEAD/test/tests/02_provisioning/04_on_network/on_network.feature) or [Classic for Android](https://github.com/espressif/esp-rainmaker-android/blob/master/app/src/main/java/com/espressif/ui/activities/OnNetworkDiscoveryActivity.java) with mDNS and TCP port 8080 available. Tap **Cloud > On Network** on the BOX-3. In the app use **Add Device > On Network**, choose the BOX-3 under **Discover Devices** and enter the proof of possession shown on its screen. Tap **Stop pairing** to close the window early.
3. After linking, use **Dashboard** from other networks. Change **Brightness** (5-100%), **Volume** (voice builds only), and the **Upper** and **Lower** market selections. **City** uses the first Open-Meteo search result; use the touchscreen for ambiguous names. Failed searches retain the saved location. **Indoor** shows the latest temperature and relative humidity from an attached AHT30 dock, reported at most once per minute.

The clock syncs over SNTP. RainMaker's Time service defaults to `Asia/Kolkata` if there is no saved time zone. Change it in device settings; market hours still follow their exchanges.

The cloud receives the city label, dashboard settings and indoor readings. Voice authentication and audio use the separate voice relay, not RainMaker. The device stores RainMaker credentials in `fctry` at `0x910000`. Keep local build settings, device images and backups private.

## Markets

The ESP32-S3-BOX-3 fetches Nasdaq-100 (`^NDX`) and Nifty 50 (`^NSEI`) directly from Yahoo Finance's public chart endpoint over HTTPS. No Mac service, Home Assistant instance, or market-data key is needed at runtime. Each index shows its name, latest price, and change from the previous official close, colored green when up and red when down, plus a small five-minute chart. During trading hours the chart shows today's session, labeled LIVE (delayed). When the market is closed, it shows the most recent session, labeled CLOSED with that session's date. Quotes can be delayed. The endpoint is unofficial and has no availability guarantee.

## Build and configure

On Windows PowerShell, set `$env:PYTHONUTF8 = "1"` before building so the ESP-SR model packer can print its progress.

If updating an existing `sdkconfig`, enable `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE`, the 18 and 36 px Montserrat fonts in LVGL and set `CONFIG_WS_BUFFER_SIZE=4096`. ESP-IDF preserves existing settings over `sdkconfig.defaults`. The WebSocket upgrade request includes a Google ID token and can exceed the stock 1 KiB limit even though audio messages have a separate larger buffer.

1. Activate ESP-IDF 5.4 or newer (for example, `. ~/esp/esp-idf-v5.4/export.sh`) and change to this directory. If `export.sh` says its Python virtual environment is missing because your default Python changed since installing ESP-IDF, set `IDF_PYTHON_ENV_PATH` to the existing environment under `~/.espressif/python_env/` first.
2. In the ESP-IDF environment, run `python -m pip install aioairctrl==0.3.1 aiocoap==0.4.17` once. The build uses [aioairctrl](https://github.com/betaboon/aioairctrl) for the Philips protocol setting. Optionally configure voice as described below, then run `idf.py build`. ESP RainMaker 2.3.2 won't initialize challenge-response when a certificate is missing. On a device without a certificate, also build the registration image using a separate config (PowerShell):

   ```powershell
   idf.py -B build\claim -D "SDKCONFIG=$PWD\build\claim.config" -D "SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.claim" build
   ```

   On a **new board**, connect USB to the main unit and flash the registration build with the same `-B` and `-D` options, replacing `build` at the end with `-p COM4 flash monitor`. Substitute your port. For an existing single-slot RainMaker board, skip registration and follow the migration below instead.
3. **Only if the Wi-Fi setup screen appears**, open Espressif's **ESP BLE Provisioning** app on your phone. Scan the QR code on the BOX-3 and choose your 2.4 GHz Wi-Fi network. If your app offers manual setup, select the displayed `PROV_...` device and enter the setup code shown on the BOX-3.
4. On a new board, wait for **RainMaker online** on the registration build's Cloud tab. Exit the serial monitor, then run `idf.py -p COM4 app-flash` from the project root using the regular build. This keeps `fctry` intact. Use RainMaker for subsequent app updates; `app-flash` always writes the first slot, which may not be active.

The QR code includes a one-time Bluetooth setup code, not your Wi-Fi password. Provisioning is encrypted and requires the displayed code; Wi-Fi settings are saved in the device's flash, not in the project or firmware image. Long-press **Hold: Wi-Fi** to pair again. This changes Wi-Fi only, not the weather location or voice account.

## RainMaker OTA and rollback

**One-time USB migration** for an already claimed 16 MB BOX-3 with this project's original factory layout and unchanged WakeNet model. Use the regular build, not the claim image. In an ESP-IDF 5.4 shell with the serial monitor closed:

```powershell
idf.py reconfigure build
python tools\migrate_ota.py
python tools\migrate_ota.py --install COM4
```

The first Python command only checks the build. The install command saves the occupied flash region in `build/before-ota.bin`, checks the legacy table and model, then writes the rollback bootloader, table, slot A and blank OTA metadata. It verifies NVS, PHY, model and RainMaker `fctry` before reboot. Keep the backup private and move it outside `build` before cleaning. Never use `erase-flash` or rerun the migration on an OTA board. The USB install is the initial baseline, **not** an OTA with a fallback. Confirm Wi-Fi, RainMaker control, settings, voice sign-in and the Cloud firmware version before updating.

**Subsequent updates:** Build from a new commit or specify a unique `PROJECT_VER` (e.g. `idf.py -D PROJECT_VER=1.0.1 reconfigure build`). Use the ESP RainMaker dashboard's OTA service with access to the target node. Upload **only** `build/box3_dashboard.bin` for project `box3_dashboard`, create an OTA job for that node and keep it powered and online. Keep the same model, partitions and compatible settings schema. Do not send a merged flash image, registration build or a build without rollback. RainMaker rejects the same firmware version and mismatched project names.

The normal cloud node downloads via HTTPS into the inactive 6 MiB slot. The Cloud tab shows firmware version and update events. The bootloader rolls back if the new image resets before validation. RainMaker validates on MQTT connection, with a 90-second connection timeout. A separate 180-second deadline from app startup covers failures before RainMaker starts, including Wi-Fi and clock sync. Neither check requires a voice account or a working weather provider. Rollback changes the boot slot, not shared settings.

To verify, deploy one new version and confirm it survives a second restart. On a test device, interrupt network access **after** the next update has downloaded but before its first MQTT connection. Restore connectivity after rollback, then confirm the previous version, RainMaker identity and saved settings. A network outage during validation can roll back an otherwise good build.

## Widgets

**Purifier (experimental):** Opening the tab starts Philips AC2958 discovery once Wi-Fi is ready. **Find** retries the last verified address, checks Philips-compatible entries in the local network cache and tries subnet and local broadcasts. The BOX-3 sends a CoAP sync request and requests status with Observe enabled. Existing builds must enable `CONFIG_LWIP_IP4_REASSEMBLY` for fragmented replies. Discovery never sends a power command. Both devices must be on the same LAN without client isolation; some routers and purifiers suppress broadcasts.

Philips setup needs no key entry. The widget reads status automatically and checks the AC2958 model before enabling power. For **Mi 3/3H**, tap **Find**, then **Token**, enter its 32-hex-digit local device token and tap **Refresh**. The Mi token stays in RAM until reboot. Manual IP entry remains available. Only confirmed addresses are saved, separately for each device.

Power controls require a matching model and successful local status response. **Unavailable** means the widget cannot confirm the device state. Use **Refresh** to retry the last verified Philips address or **Find** to rediscover it. The widget reads back power after each change and shows PM2.5 when reported. It does not use RainMaker, a PC, or a cloud bridge for purifier control. Local protocol references: [Philips AC29xx](https://github.com/kongo09/philips-airpurifier-coap) and [Mi 3/3H](https://github.com/rytilahti/python-miio/blob/master/miio/integrations/zhimi/airpurifier/airpurifier_miot.py).

Tap **Markets** or **Weather**. Markets refresh every two minutes. To set the weather location without a phone, tap **Weather > Search city**, type at least two letters, tap **Find**, then select a match by region and country. **Edit** changes the search; **Cancel** leaves the saved location alone. Only the BOX-3 needs internet access.

Alternatively, **Phone QR** opens a local HTTP page for city search or manual coordinates. Scan on a phone on the same trusted Wi-Fi with direct access to the BOX-3 and tap **Save on device**. The link stops working after one save, five minutes, closing the overlay or leaving Weather.

City searches go to [Open-Meteo](https://open-meteo.com/). The device saves the selected coordinates and label in NVS and sends coordinates to Open-Meteo over HTTPS for current conditions every ten minutes. The weather symbol is drawn locally from the condition code and day/night flag. Temperature is Celsius, wind is km/h. Failed updates retain the last reading with a stale indicator.

**Indoor** shows the BOX-3 sensor dock's AHT30 temperature and relative humidity, sampled about every ten seconds. No city or internet connection is required for indoor readings. The dock is optional: if the sensor is absent the widget says so and retries automatically. These readings stay on the device.

To add a widget, register a title and page constructor in `widgets` in `main/main.c`. The constructor runs under the LVGL lock. Keep network I/O in a worker like `weather_worker`, use `widget_online()` to wait for Wi-Fi and time, and take the display lock only to update controls.

## Optional realtime voice

Run `idf.py menuconfig`, enable **Voice assistant on BOX-3**, and enter your compatible relay's HTTPS base URL without a trailing slash. Keep `sdkconfig` and configured binaries private. No Azure key or Google client secret goes on the board. The relay must support Google device sign-in (`POST /auth/google/device`, `/auth/google/token`, `/auth/google/refresh`) and bearer-authenticated `wss://<host>/realtime` with 24 kHz PCM audio.

When **Sign in to Voice AI** appears, scan the QR or open `https://www.google.com/device`, enter the short code shown beside the QR, and approve with an allowed Google account. The QR contains only Google's public URL, not a code or token. Tap the screen to return to the widgets while authorization continues. Tap **Tap for Google sign-in** in the status line to reopen it. An expired code disappears; use the new code when the relay issues one. Sign-in does not change Wi-Fi settings.

The device stores the refresh token in NVS. Erase flash before transferring ownership; this also clears Wi-Fi and location.

Say **Hi ESP**, then ask your question when **Listening** appears. Or hold **BOOT** to talk and release to send. Silence ends a hands-free turn, with a 12-second cap.

**Experimental, pending BOX-3 testing:** Speak during a reply to interrupt or hold BOOT. After playback, **Listening for follow-up** counts down for 10 seconds. Ask another question without the wake word during that window. Stay silent to return to wake-word mode. Nearby speech can also trigger a turn.

The ES7210 captures four TDM slots. The driver selects slots 0 and 1 as microphone and hardware playback reference, following the [BOX-3 codec layout](https://github.com/78/xiaozhi-esp32/blob/main/main/audio/codecs/box_audio_codec.cc). Both channels are resampled together to 16 kHz for [ESP-SR AFE](https://docs.espressif.com/projects/esp-sr/en/latest/esp32s3/audio_front_end/README.html) echo cancellation and speech detection. Without a recent reference signal the device ignores speech during playback; use BOOT instead. If AFE initialization fails, voice is unavailable. The BOX-3 keeps up to 320 ms of local pre-roll and sends triggered turns at 24 kHz, not a continuous microphone stream. By default the realtime connection stays warm while voice is enabled. Set an idle timeout in menuconfig to trade reconnect latency for lower relay usage. An open session may incur backend charges.

After each voice change, compare several turns on the same network and volume. Ask for a long answer, interrupt midway, ask a follow-up, then let the window expire in silence. Include a short pause mid-question and an uninterrupted reply to check for early cutoff and speaker echo. Compare `voice` logs for capture-end to first speaker write, interrupt detection to playback discard, delivery gaps, underruns, reconnects and internal free memory across turns. These timings exclude speech detection and hardware output delay.

Playback queues up to 320 ms of audio before starting and up to 640 ms after a stall. **Buffering** means audio is arriving, not that the model is still thinking. Completed short responses play without waiting for the queue to fill. On existing builds, set `CONFIG_LWIP_TCP_SND_BUF_DEFAULT=28800`, `CONFIG_LWIP_TCP_WND_DEFAULT=57600` and `CONFIG_LWIP_TCP_RECVMBOX_SIZE=42` in `sdkconfig` as well as the WebSocket setting above. The original 5760-byte TCP window covers only about 90 ms of base64-encoded PCM.

### On-device checks

After a full flash, verify both charts, change the weather location twice, reboot and check that it persists. Verify that an old QR link no longer saves. Check indoor readings with the sensor dock connected, then remove it and check that outdoor weather still works. With voice enabled, dismiss and reopen the Google QR, sign in, try a wake-word turn and a BOOT turn while navigating tabs, and repeat after a Wi-Fi interruption. Confirm the relay receives no idle microphone audio.

The display uses a 20-row DMA buffer rather than the BSP's 100-row default to leave internal memory for Wi-Fi, the setup server and the voice relay. The microphone and speaker stacks live in PSRAM; tasks that write NVS keep internal stacks. If setup fails, check the serial log for `weather` and `voice` diagnostics before changing Wi-Fi.
