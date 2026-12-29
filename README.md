# BOX-3 market ticker

The ESP32-S3-BOX-3 fetches Nasdaq-100 (`^NDX`) and Nifty 50 (`^NSEI`) directly from Yahoo Finance's public chart endpoint over HTTPS. No Mac service, Home Assistant instance, or market-data key is needed at runtime. Each index shows its name, latest price, and change from the previous official close, colored green when up and red when down, plus a small five-minute chart. During trading hours the chart shows today's session, labeled LIVE (delayed). When the market is closed, it shows the most recent session, labeled CLOSED with that session's date. Quotes can be delayed. The endpoint is unofficial and has no availability guarantee.

## Build and configure

1. Activate ESP-IDF 5.4 or newer (for example, `. ~/esp/esp-idf-v5.4/export.sh`) and change to this directory. If `export.sh` says its Python virtual environment is missing because your default Python changed since installing ESP-IDF, set `IDF_PYTHON_ENV_PATH` to the existing environment under `~/.espressif/python_env/` first.
2. Run `idf.py build`. To try it on the BOX-3, connect USB to the main unit (not the stand), then run `idf.py -p <serial-port> flash monitor`. Flashing replaces the device's current application.
3. Open Espressif's **ESP BLE Provisioning** app on your phone. Scan the QR code on the BOX-3 and choose your 2.4 GHz Wi-Fi network. If your app offers manual setup, select the displayed `PROV_...` device and enter the setup code shown on the BOX-3.

The QR code includes a one-time Bluetooth setup code, not your Wi-Fi password. Provisioning is encrypted and requires the displayed code; Wi-Fi settings are saved in the device's flash, not in the project or firmware image. Hold **Hold here to change Wi-Fi** on the ticker screen to pair again. The device needs internet access and network time; it does not need the computer after flashing.
