# 3.7" Blu-Eink Custom Wi-Fi Pull / Push Firmware & Studio

Custom ESP-IDF firmware and Python Web UI + CLI for the **3.7" Blu-Eink** (`HINK-T037A05` / `GDEH037E01`, JD7601 controller, 720 × 480) based on the [OSHWHub `Blu-Eink3.7寸e6墨水屏` hardware design](https://oshwhub.com/ejhhhh/project_jmmkemcv) (`ESP32-S3FH4R2`: 4 MB embedded XMC DIO Flash + 2 MB Quad PSRAM).

Supports all 4 display modes built into `hal_epd_370.c`:
- **`qual`** — 48-color Spectra Quality (3-phase dithering, best photo quality)
- **`fast`** — 48-color Spectra Fast (2-phase)
- **`6color`** — Native JD7601 6-color (4bpp)
- **`mono`** — Fast B&W differential refresh (1bpp)

---

## Hardware Architecture & Pinout (`ESP32-S3FH4R2`)

Verified directly from the OSHWHub schematic (`3.7高耳机设计22` V1.0):

| Signal | GPIO | Circuit Details |
| --- | --- | --- |
| `EPD_MOSI` (`SDA`) | 13 | 4-wire SPI (`BS` tied to GND via `R2` 0 Ω), half-duplex 10 MHz |
| `EPD_SCLK` (`SCL`) | 12 | EPD SPI clock |
| `EPD_CS` | 11 | EPD chip select (active low) |
| `EPD_DC` | 10 | EPD Data / Command |
| `EPD_RST` (`RES`) | 9 | EPD reset (active low) |
| `EPD_BUSY` | 8 | EPD busy (active low, auto-detected) |
| `WAKE_BUTTON` (`SW1`) | 0 | Boot / Wake button (10 kΩ pull-up `R13`; hold 2 s at boot for Setup mode) |
| `RESET` (`SW2`) | `CHIP_PU` | Hardware reset button (10 kΩ pull-up `R14`) |
| `BATTERY_ADC` | 4 | `ADC1_CHANNEL_3` via **`R15` (100 kΩ) / `R17` (200 kΩ)** divider → $V_{\text{BAT}} = 1.50 \times V_{\text{ADC}}$ |
| `W25Q64` Flash (`U5`) | 14–17 | `SCLK=14`, `MOSI=15`, `MISO=16`, `NSS=17`; put into `0xB9` deep power-down (~1 µA) with `CS` held HIGH during sleep |
| USB-C (`U2`) | 19, 20 | Native ESP32-S3 USB-Serial/JTAG (`DN`/`DP` via 22 Ω `R11`/`R12`) |

### Power & Charging Path (Pure Hardware — No GPIO Control)
- **Battery**: **480 mAh** LiPo protected by `DW01A-G` (`U4`) + `8205A` (`Q2`).
- **Charger**: `TP4056` (`U10`) with `R20 = 5.1 kΩ` (~235 mA charge current). **Red LED** = charging (`CHRG#`), **Green LED** = full (`STDBY#`).
- **Power ORing**: Dual `LM66100` ideal diodes (`U8`/`U9`) automatically switch `3V3` between USB (`ME6217C33`) and battery (`TLV75733`, ~25 µA quiescent).
- **No EPD/Flash Power MOSFET**: Both EPD `VDD` and `W25Q64` stay connected to `3V3`, so firmware issues EPD sleep (`0x07`) and `W25Q64` deep power-down (`0xB9`) before ESP32-S3 deep sleep (~55–65 µA total system sleep draw).

---

## SW1 controls

| From deep sleep | Action |
| --- | --- |
| Tap | Request the latest Wi-Fi frame |
| Hold 2 seconds and release before 5 seconds | Open Bluetooth and Wi-Fi setup |
| Hold for 5 seconds | Show device status on the portrait display |

The status screen reads the battery locally. It shows estimated charge, voltage, the most recently recorded Wi-Fi signal, device IP, Studio address and wake interval. Missing readings appear as unknown. The gauge turns red at 20% or below.

Release SW1 after the long press. From sleep, the board goes back to sleep while the status screen remains visible. During setup, the board stays in setup. In either case, wait for the dashboard refresh to finish, then tap SW1 to fetch the latest Studio image. A successful pull redraws even an unchanged frame. A Bluetooth-only image must be sent again.

## Estimated Battery Runtime (480 mAh LiPo)

| Mode | Behavior | Est. Runtime (480 mAh) |
| --- | --- | --- |
| **Wi-Fi Pull — Timer Deep Sleep (Default)** | Wakes every 1 hr (~3 s check if unchanged, skips EPD refresh; refreshes only when new frame published) | **~2–3 months** (1–2 new photos/day) or **~3–4 weeks** (new photo every hour) |
| **Wi-Fi Push — Button Wake** (`sleep_timeout_s = 300`) | Deep sleep (~60 µA); press `GPIO0` to wake, push image, auto-sleep | **~2–4 months** (1–2 updates/day) |
| **Wi-Fi Push — Always Awake** (`sleep_timeout_s = 0`) | Continuous Wi-Fi (recommended when USB-powered) | **~6–9 hours** on battery |

---

## Step 1: Back Up / Restore Stock Firmware

Your stock 4 MB WeChat Mini Program firmware is backed up at `backup/blu_eink_stock_backup.bin`.

To back up manually or restore later (hold `SW1`/`GPIO0` while plugging USB-C to enter ROM Download Mode):

```powershell
# Back up stock 4 MB flash
python -m esptool --chip esp32s3 --port COM10 --baud 460800 read-flash 0 0x400000 backup\blu_eink_stock_backup.bin

# Restore stock WeChat firmware anytime
python -m esptool --chip esp32s3 --port COM10 --baud 460800 write-flash 0 backup\blu_eink_stock_backup.bin
```

---

## Step 2: Build & Flash Custom Firmware

Works with **PlatformIO** (installed) or **ESP-IDF v5.x**:

```powershell
# Build with PlatformIO (ESP-IDF 5.3)
python -m platformio run -d c:\github\Eink\firmware

# Flash to ESP32-S3FH4R2 (DIO 4 MB header required for XMC embedded flash)
python -m esptool --chip esp32s3 --port COM10 --baud 460800 --after hard-reset write-flash `
  --flash-mode dio --flash-size 4MB `
  0x0 c:\github\Eink\firmware\.pio\build\esp32s3\bootloader.bin `
  0x8000 c:\github\Eink\firmware\.pio\build\esp32s3\partitions.bin `
  0x10000 c:\github\Eink\firmware\.pio\build\esp32s3\firmware.bin
```

---

## Step 3: Run the Python Studio & Wi-Fi Pull Server

```powershell
cd c:\github\Eink\client
pip install -r requirements.txt
python web_app.py
```

1. Open the local address printed by Studio in Chrome or Edge. The usual address is **http://127.0.0.1:5050**.
2. Open **Settings**. Hold **SW1** on the display for 2–3 seconds and release it. Select **Connect with Bluetooth** and choose **Blu-Eink-3.7**.
3. Enter your 2.4 GHz Wi-Fi name and password and select **Save Wi-Fi settings**. The display restarts and looks for Studio automatically.
4. Choose a photo or card and select **Send via Wi-Fi**. Press **SW1** once for an immediate update. **Send via Bluetooth** sends a single image.

### Calendar with the computer off

In **Card Maker**, choose **Calendar**, **6-Color Crisp**, **Daily at midnight (HKT)** and **Auto-update calendar**. Send via Wi-Fi and let the updated display sync once. Keep the display powered. At midnight it checks for new content and draws the calendar locally if Studio is unavailable. Without network time the clock can drift. After a power loss the display needs Studio or internet time again.

The offline calendar uses lunar-javascript month starts for 2025–2100 and the bundled 1823 public holidays through 2027. Offline countdown labels support up to 40 printable ASCII characters. Studio uses the full label online. Regenerate the firmware tables with `python firmware/tools/calendar_assets.py path/to/NotoSansCJKtc-Bold.otf` after updating the holiday snapshot.

### Moving between PCs

Run the updated client on each PC that publishes frames. Keep the repository together, including `docs` and `firmware/main`. Each PC has its own gallery and playlist. Set the optional `PORT` environment variable before startup to change the default TCP port 5050.

After flashing the discovery firmware once, the display broadcasts on UDP 50505 on each wake. The server replies with its HTTP port and the timestamp of its last published frame. The device prefers the newest frame, breaking ties by lowest IP. Keep clocks synchronized and run one discovery server per PC. Existing HTTP addresses ending in port 5050 enable discovery with the saved URL as fallback. The value `auto` requires discovery. Other URLs stay fixed.

Use a trusted private network. Allow inbound UDP 50505 and the Studio TCP port on the PC's private network profile. The PC and display must share a broadcast domain without client isolation. Discovery and HTTP do not authenticate publishers. Changing Wi-Fi networks may also require new Wi-Fi credentials.

GitHub Pages can edit and send over Bluetooth independently. For the gallery, scheduling and Wi-Fi queue, choose **Find Studio** in a browser on the PC running Studio and allow local network access. For a custom port, open **Settings → Advanced settings**. On a phone, open the PC's LAN URL for these server features. Web Bluetooth requires HTTPS or localhost.

Run `python -m unittest discover -s client` from the repository root to check discovery and frame handling.

### CLI Usage

```powershell
python client/cli.py preview photo.jpg -o preview.png --mode qual
python client/cli.py push photo.jpg --host 192.168.x.x --mode qual
python client/cli.py status --host 192.168.x.x
```
