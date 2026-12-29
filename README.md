# PS5 Real-Debrid Downloader

<p align="center">
  <a href="https://github.com/guygrinberger/PS5-RealDebrid-Downloader/releases/latest"><img src="https://img.shields.io/github/v/release/guygrinberger/PS5-RealDebrid-Downloader?style=for-the-badge&color=0ea5e9&label=Release" alt="Latest Release"></a>
  <a href="https://github.com/guygrinberger/PS5-RealDebrid-Downloader/actions/workflows/ci.yml"><img src="https://img.shields.io/github/actions/workflow/status/guygrinberger/PS5-RealDebrid-Downloader/ci.yml?style=for-the-badge&label=CI%20%2B%20PS5%20ELF" alt="CI Status"></a>
  <img src="https://img.shields.io/badge/PS5_Firmware-14.42%2B-2563eb?style=for-the-badge" alt="PS5 Firmware 14.42+">
  <img src="https://img.shields.io/badge/nanoDNS-DoH_Ready-10b981?style=for-the-badge" alt="nanoDNS Compatible">
  <a href="https://guygrinberger.github.io/PS5-RealDebrid-Downloader/"><img src="https://img.shields.io/badge/Live_Web_UI-Interactive_Demo-a855f7?style=for-the-badge" alt="Live Demo"></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/License-GPL--3.0--or--later-f59e0b?style=for-the-badge" alt="GPL-3.0-or-later"></a>
</p>

<p align="center">
  A dedicated, high-speed, multi-connection <strong>Real-Debrid downloader, cloud manager, and on-console archive extractor</strong> for jailbroken <strong>Sony PlayStation 5</strong> consoles — built natively as a single-file <code>.elf</code> payload with an embedded PlayStation-styled Web Dashboard (<code>http://&lt;PS5-IP&gt;:8190</code>).
</p>

<p align="center">
  <a href="https://github.com/guygrinberger/PS5-RealDebrid-Downloader/releases/latest"><strong>Download Latest Release (<code>ps5-realdebrid-downloader.elf</code>)</strong></a> ·
  <a href="#requirements">Requirements</a> ·
  <a href="#screenshots">Screenshots</a> ·
  <a href="#features">Features</a> ·
  <a href="#quick-start--installation">Quick Start</a> ·
  <a href="#building-from-source">Building</a> ·
  <a href="docs/MANUAL.md">User Manual</a>
</p>

---

## Requirements

| Requirement | Details |
| --- | --- |
| **Jailbroken PS5 + ELF Loader** | Jailbroken Sony PlayStation 5 running an ELF loader listening on port **`9021`** (e.g., [`ps5-payload-dev/elfldr`](https://github.com/ps5-payload-dev/elfldr) or Payload Manager), **minimum firmware version `14.42`** (built against `ps5-payload-dev/sdk` `master` with 14.42+ kernel support) |
| **Internet Connection + nanoDNS** | Active LAN/Wi-Fi internet connection protected with **[nanoDNS](https://github.com/drakmor/nanoDNS)** (`127.0.0.1` DNS). Sony & PSN servers stay completely blocked while Real-Debrid API and CDN downloads work seamlessly via built-in **DNS-over-HTTPS** (`1.1.1.1` Cloudflare / `9.9.9.9` Quad9 / `8.8.8.8` / System DNS) |
| **Real-Debrid Account** | A Real-Debrid account & Private API Key from [`real-debrid.com/apitoken`](https://real-debrid.com/apitoken) (Premium recommended for full-speed unrestricted hosters & cloud torrents) |
| **Browser (Phone / PC / Tablet)** | Any modern browser on the same local network to control the console dashboard at `http://<PS5-IP>:8190` |

---

## Screenshots

> Try the interactive UI live in your browser (no PS5 needed): **[Live Interactive Web UI Demo](https://guygrinberger.github.io/PS5-RealDebrid-Downloader/)**

<table>
  <tr>
    <td colspan="2" align="center">
      <img src="docs/img/dashboard.png" alt="Main Download & Queue Dashboard" width="100%"/><br/>
      <sub><b>Main Dashboard</b> — Paste Real-Debrid / hoster / magnet links, upload <code>.torrent</code> files, pick any mounted Sony disk with live free-space gauges, monitor Adaptive Auto-Scaling (up to 64 connections) downloads, and track live archive extractions.</sub>
    </td>
  </tr>
  <tr>
    <td align="center" width="50%">
      <img src="docs/img/cloud.png" alt="Real-Debrid Cloud Browser" width="100%"/><br/>
      <sub><b>Real-Debrid Cloud</b> — Browse &amp; search your RD Downloads &amp; RD Torrents and send straight to PS5 disk in one click.</sub>
    </td>
    <td align="center" width="50%">
      <img src="docs/img/storage.png" alt="Sony Disks & Archive Manager" width="100%"/><br/>
      <sub><b>Sony Disks &amp; Archive Manager</b> — Manage <code>/data</code>, <code>/mnt/ext0..1</code>, and <code>/mnt/usb0..7</code>; inspect &amp; extract archives, compute SHA-256, or inspect/install PKGs.</sub>
    </td>
  </tr>
  <tr>
    <td align="center" width="66%">
      <img src="docs/img/settings.png" alt="Settings, nanoDNS DoH & Masked Logs" width="100%"/><br/>
      <sub><b>Settings, nanoDNS DoH &amp; Masked Logs</b> — Verify API key, view Premium days left, choose DoH resolver, set saved archive passwords, and inspect secret-masked logs.</sub>
    </td>
    <td align="center" width="34%">
      <img src="docs/img/mobile.png" alt="Mobile Phone Responsive UI" width="100%"/><br/>
      <sub><b>Mobile-First UI</b> — Paste links from your phone straight to your PS5.</sub>
    </td>
  </tr>
</table>

---

## Features

### 1. Full Real-Debrid Integration
- **One-Click API Key Setup & Verification**: Paste your Private API Token from [`real-debrid.com/apitoken`](https://real-debrid.com/apitoken) directly in the top setup bar or Settings. Displays live username, Premium/Free status, days remaining, and fidelity points.
- **Smart Link Handling & Batch Paste**: Paste one or dozens of links at once (one per line):
  - Restricted Real-Debrid links (`https://real-debrid.com/d/...`)
  - Supported file hoster links (1fichier, Rapidgator, Mega, MediaFire, Pixeldrain, Gofile, etc.)
  - Hoster folder links (automatically expanded via `/rest/1.0/unrestrict/folder`)
  - Already-unrestricted Real-Debrid CDN links (`*.download.real-debrid.com`, `*.rdeb.io`)
  - **`magnet:?` links** & **`.torrent` file uploads** (automatically added to Real-Debrid cloud, files selected, polled until cached/downloaded, and queued straight to your PS5 disk!)
  - Optional **Direct HTTP (Skip RD)** toggle for plain direct URLs.
- **Pre-Download File Inspection & Selective Torrent Picker (`Inspect Link Files`)**:
  - **Remote Archive Peek (HTTP `Range`)**: Peek inside any remote `.rar` (RAR4/RAR5), `.zip`, or `.7z` Real-Debrid link before downloading — fetches only a few KB of headers to show every file & exact size inside a 200 GB archive in ~1 second!
  - **Torrent & Magnet Selective File Picker**: Inspect every file & size inside any `magnet:?`, uploaded `.torrent`, or **My RD Torrents** entry and check/uncheck exactly which files you want to download (just like Real-Debrid's website).
- **Real-Debrid Cloud Browser**: Browse, search, download to PS5, or delete items from both **My RD Downloads** and **My RD Torrents** right inside the web UI.

### 2. Blazing-Fast Gigabit Multi-Connection Downloader
- **Adaptive Auto-Scaling + Up to 64 Parallel Connections**: Default **Auto mode** starts at 8 connections and probes `8 → 16 → 24 → 32 → 48 → 64` every 4 seconds, locking onto the highest sustainable throughput and backing off automatically if a hoster returns HTTP 429/503 — or pick any fixed connection count (`1–64`).
- **Dynamic Segment Work-Stealing**: Up to 256 dynamic byte-range segments; as fast workers finish, they split the largest remaining active segment in half so slow straggler streams never bottleneck the finish — and resuming an older download automatically scales up into more connections without losing downloaded bytes.
- **PS5 Zen 2 Hardware Crypto & Fast TCP**: Compiled with **AMD Zen 2 AES-NI / PCLMULQDQ** hardware TLS decryption (`mbedTLS` `-O3 -march=znver2 -maes -mpclmul`), **2 MiB `SO_RCVBUF` TCP window scaling** + `TCP_NODELAY`, `512 KiB` libcurl receive buffers, and `1–4 MiB` `pwrite()` write batching to saturate Gigabit Ethernet (900+ Mbps) and Wi-Fi 6!
- **True Pause & Resume**: Persists per-segment byte progress to `.rdmeta` alongside `.rdpart` so paused or interrupted transfers resume cleanly without re-downloading completed chunks.
- **Automatic Retry & Single-Stream Fallback**: Automatically retries transient CDN drops with exponential backoff and falls back cleanly when a server does not advertise `Accept-Ranges: bytes`.
- **Queue & Bandwidth Controls**: Configurable concurrent downloads (`1–3`), global speed limit (`KB/s`), pause/resume/retry/cancel per job or all at once, smoothed live speed (`MB/s` + `Mbps`), ETA, and file collision policy (`Auto-Rename`, `Overwrite`, `Skip`).
- **Pre-Flight Disk Space Guard**: Checks free space on the target Sony disk before starting downloads or extractions.

### 3. Built-In On-Console Archive Extractor
- **Broad Format Support** (statically linked `libarchive` + `zlib` + `bzip2` + `xz/liblzma` + `zstd` + `mbedTLS` crypto):
  - `.zip`, `.rar` (**RAR4 & RAR5**, patched for up to **1 GB** RAR5 dictionaries!), `.7z`, `.tar`, `.tar.gz`/`.tgz`, `.tar.bz2`/`.tbz2`, `.tar.xz`/`.txz`, `.tar.zst`/`.tzst`.
- **Hands-Free Auto-Extraction**: Toggle **Auto-Extract Archive** to automatically unpack archives the moment they finish downloading, optionally **into a clean subfolder** and with optional **Delete Archive After Extract** to save 50% SSD space.
- **Password-Protected Archives**: Enter a per-job password or maintain a list of saved passwords in Settings that are tried automatically.
- **Archive Content Preview**: Click **Inspect** on any archive on your PS5 disk to list its files, sizes, and encryption status *before* extracting.
- **Zip-Slip Security Protection**: Blocks malicious archives containing absolute paths, `../` traversal segments, or escaping symlinks.
- **Live Extraction Telemetry**: Displays current file being extracted, extracted files counter, MB/s speed, progress bar, and instant Cancel.

### 4. Sony PS5 Disk Picker & File Manager
- **Auto-Detects All Mounted PS5 Storage**:
  - **PS5 Internal SSD** (`/data`)
  - **M.2 / Extended Storage** (`/mnt/ext0`, `/mnt/ext1`)
  - **USB Drives** (`/mnt/usb0` – `/mnt/usb7`)
  - Verifies genuine mount points via `statfs().f_mntonname` so unmounted empty folders are never shown as drives.
- **Visual Free-Space Bars & Favorite Paths**: One-click drive switching, custom subfolder browsing, folder creation, and bookmarked favorite paths (`/data/downloads`, `/mnt/ext0/Games`, `/data/pkg`, etc.).
- **Built-In Utilities**:
  - **SHA-256 Checksum Calculator** (pure C FIPS 180-4) for verifying downloaded files.
  - **PKG Header Inspector & Quick Install Helper**: Reads PS4 (`\x7fCNT`) and PS5 (`\x7fFIH`/`\x7fLIH`) package headers to show format, Title ID, and Content ID, with optional native installation trigger via `sceAppInstUtilInstallByPackage`.

### 5. PS5 System Integration, Security & Reliability
- **nanoDNS Native Compatibility**: Embedded Mozilla CA root certificates (`cacert_pem.h`) + `libcurl` DNS-over-HTTPS (`https://1.1.1.1/dns-query` default, configurable to Quad9/Google/System DNS) automatically used for public Real-Debrid/GitHub hosts while keeping LAN traffic local and Sony/PSN blocked by nanoDNS.
- **PS5 Rights Elevation & Keep-Awake**: Elevates ucred caps at startup so `/mnt/usb0..7` and `/mnt/ext0..1` are writable, and ticks `sceSystemServicePowerTick` / `sceShellCoreUtilResetAutoPowerDownTimer` during active downloads & extractions so the PS5 won't sleep mid-transfer.
- **Native PS5 Toast Notifications**: Uses `libSceNotification.sprx` (`InteractiveToastTemplateB`) to show your dashboard URL on startup and notify when downloads or extractions finish.
- **Rest-Mode Resilient Web Server**: Monitors the PS5's LAN IPv4 address and automatically re-binds port `8190` after network changes or Rest Mode resume.
- **Privacy & CSRF Hardening**: All mutating POST endpoints require the `X-RD-PS5: 1` header; API keys, Bearer tokens, and passwords are automatically masked (`***`) in both UI responses and log files.
- **3 Built-In Themes**: *PS5 Cobalt Blue*, *Real-Debrid Emerald*, and *Midnight OLED*.

---

## Quick Start & Installation

### 1. Download the PS5 Payload
Download **`ps5-realdebrid-downloader.elf`** from the [**Latest Release**](https://github.com/guygrinberger/PS5-RealDebrid-Downloader/releases/latest) (and optionally verify its checksum against `SHA256SUMS.txt`).

### 2. Verify Prerequisites on Your PS5
1. Your PS5 is jailbroken on **firmware `14.42` or higher** with an active **ELF loader** on port `9021`.
2. **[nanoDNS](https://github.com/drakmor/nanoDNS)** is running and your PS5 network settings have DNS set to `127.0.0.1` with an active internet connection.

### 3. Launch `ps5-realdebrid-downloader.elf` on Your PS5

**Option A — Payload Manager (Recommended)**
Copy `ps5-realdebrid-downloader.elf` to your PS5 Payload Manager directory (e.g., `/data/payloads/` or USB) and launch it (or enable auto-load on jailbreak).

**Option B — Send Directly Over LAN via `nc` / `socat`**
```bash
nc -w 2 <PS5-IP> 9021 < ps5-realdebrid-downloader.elf
```
A native PS5 notification will appear on screen displaying your console's dashboard address:
```text
PS5 Real-Debrid Downloader Ready
Open http://<PS5-IP>:8190 in your browser
```

### 4. Connect Real-Debrid & Start Downloading
1. Open **`http://<PS5-IP>:8190`** on your phone, tablet, or computer (same Wi-Fi/LAN as your PS5).
2. Paste your Real-Debrid Private API Key from [`https://real-debrid.com/apitoken`](https://real-debrid.com/apitoken) into the top setup bar and click **Verify & Save Key**.
3. Paste one or more Real-Debrid / hoster / magnet links (or upload a `.torrent` file).
4. Pick your **Sony Disk Destination** (`/data`, `/mnt/ext0`, `/mnt/usb0`, or any custom subfolder).
5. Enable **Auto-Extract Archive** (and optionally **Delete Archive After Extract**).
6. Click **Download to PS5** — sit back while your PS5 downloads at full speed and unpacks automatically!

---

## Architecture

```mermaid
flowchart LR
    Browser["Phone / PC Browser\nhttp://&lt;PS5-IP&gt;:8190"] <-->|"HTTP + JSON\n(X-RD-PS5 CSRF guard)"| Web["Embedded Web Server\nsrc/web.c (auto IP re-bind)"]
    Web <--> RD["Real-Debrid API v1.0\nsrc/realdebrid.c"]
    Web <--> DL["Adaptive Downloader\nsrc/downloader.c\n(Auto 8–64 conns · work-stealing · 2 MiB SO_RCVBUF)"]
    Web <--> EXT["Archive Extractor\nsrc/extractor.c\n(libarchive: ZIP/RAR5/7Z/TAR/XZ/ZST)"]
    Web <--> FS["Sony Storage Manager\nsrc/storage.c\n(/data · /mnt/ext* · /mnt/usb*)"]

    RD & DL -->|"libcurl + mbedTLS (Zen 2 AES-NI)\nEmbedded Mozilla CA\nDoH 1.1.1.1 (nanoDNS safe)"| Net["Real-Debrid API & CDN"]
    DL -->|"Auto-Extract Handoff"| EXT
    DL & EXT -->|"Toast & Keep-Awake"| PS5["PS5 System Services\n(FW 14.42+ · libSceNotification)"]
```

---

## Building from Source

### Host Build & Full Test Suite (Linux — no PS5 SDK needed)
Requires `gcc` or `clang`, `make`, `libcurl`, `libarchive`, `python3`, and `node`:
```bash
make test
```
Compiles and runs 7 ASan/UBSan C test suites (`test_util`, `test_storage`, `test_config`, `test_realdebrid`, `test_extractor`, `test_downloader`, `test_web`) plus `tests/test_ui.mjs`, verifying:
- Real 8-connection segmented HTTP Range downloads with exact SHA-256 verification
- Real-Debrid mock API workflow (user verify, unrestrict link/folder, downloads, torrents, magnets, `.torrent` PUT)
- ZIP & TAR.GZ extraction, archive preview, post-extract source deletion, and Zip-Slip path traversal rejection
- Sony storage confinement, PKG header parsing, CSRF enforcement, and API key masking in logs

You can also run the native Linux host server locally for development or UI testing:
```bash
make host
./build/ps5-rd-host --port 8190 --data-dir /tmp/ps5rd-dev --root /tmp/ps5rd-storage
```

### Cross-Compiling the PS5 `14.42+` ELF Payload
Requires Ubuntu/Debian with `git`, `clang-18`, `lld-18`, `llvm-18`, `make`, `wget`, `xz-utils`, `python3`, `python3-pyelftools`:
```bash
export PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk
bash .github/scripts/setup-sdk.sh
make ps5
```
This builds `ps5-payload-dev/sdk` (`master` — PS5 `14.42+` support) along with static `mbedTLS`, `zlib`, `bzip2`, `xz/liblzma`, `zstd`, `libarchive`, and `libcurl` (with DoH), producing the self-contained **`ps5-realdebrid-downloader.elf`** binary.

---

## Releases & CI/CD

Every push runs [`.github/workflows/ci.yml`](.github/workflows/ci.yml) which executes the full ASan/UBSan host test suite **and** cross-compiles `ps5-realdebrid-downloader.elf` against the PS5 `14.42+` SDK. Publishing a tagged GitHub Release triggers [`.github/workflows/release.yml`](.github/workflows/release.yml), which builds and attaches:
- `ps5-realdebrid-downloader.elf`
- `ps5-realdebrid-downloader-v<version>.elf`
- `SHA256SUMS.txt`

---

## Documentation
- **[Detailed User Manual & Troubleshooting](docs/MANUAL.md)** — Step-by-step nanoDNS + DoH guide, Real-Debrid API key & torrent workflows, Sony disk paths, archive extraction options, REST API reference, and troubleshooting.

---

## Credits & License

Licensed under the **GNU General Public License v3.0 or later ([`LICENSE`](LICENSE))**.

- Inspired by the PS5 homebrew download manager ecosystem including [ProsperoDrop](https://github.com/G8Faelz/ProsperoDrop) and [PS5-Download-Manager](https://github.com/jpemendonca/PS5-Download-Manager).
- Built with [**ps5-payload-dev/sdk**](https://github.com/ps5-payload-dev/sdk), [**libcurl**](https://curl.se/), [**Mbed TLS**](https://github.com/Mbed-TLS/mbedtls), [**libarchive**](https://www.libarchive.org/), [**zlib**](https://zlib.net/), [**bzip2**](https://sourceware.org/bzip2/), [**XZ Utils**](https://tukaani.org/xz/), [**Zstandard**](https://facebook.github.io/zstd/), and Mozilla CA Roots (MPL-2.0).
- Designed for use with [**nanoDNS**](https://github.com/drakmor/nanoDNS) on jailbroken PlayStation 5 (`14.42+`).
