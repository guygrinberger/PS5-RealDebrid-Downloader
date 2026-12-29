# PS5 Real-Debrid Downloader — User Manual

## 1. Setting Up Your PS5 (`14.42+` & nanoDNS)

### Minimum Requirements
1. **Jailbroken PlayStation 5 on firmware `14.42` or newer** with an ELF loader listening on TCP port `9021` (such as `ps5-payload-dev/elfldr` or Payload Manager).
2. **Active Internet Connection with nanoDNS**:
   - Load `nanoDNS` on your PS5.
   - In PS5 **Settings → Network → Settings → Set Up Internet Connection → Advanced Settings**, set Primary DNS to **`127.0.0.1`** (and Secondary DNS to `127.0.0.1` or `127.0.0.2`).
   - This ensures Sony update servers and PSN remain blocked locally.

### How nanoDNS + Built-In DoH Work Together
Because `nanoDNS` intercepts system DNS queries on `127.0.0.1`, this app configures `libcurl` with **DNS-over-HTTPS (DoH)** (`https://1.1.1.1/dns-query` by default) exclusively for public internet domains (`api.real-debrid.com`, `*.download.real-debrid.com`, `*.rdeb.io`, `api.github.com`):
- Your PS5 system software still uses `nanoDNS`, keeping firmware updates and PSN blocked.
- Real-Debrid API calls and CDN downloads resolve reliably over encrypted HTTPS without being blocked or slowed down by ISP DNS interference.
- Local network requests (`127.0.0.1`, `192.168.x.x`, `10.x.x.x`, `*.local`) automatically bypass DoH.
- You can switch DoH resolvers (`1.1.1.1`, `1.0.0.1`, `9.9.9.9`, `8.8.8.8`) or switch back to **System DNS** at any time in **Settings & Logs → Network & nanoDNS (DoH)**.

---

## 2. Getting & Linking Your Real-Debrid API Key

1. Log in to your Real-Debrid account in a browser and open **`https://real-debrid.com/apitoken`**.
2. Copy your **Private API Token**.
3. Open your PS5 dashboard at **`http://<PS5-IP>:8190`**.
4. Paste your API token into the **Real-Debrid API Key** bar (or under **Settings & Logs → Real-Debrid Account**) and click **Verify & Save Key**.
5. Your key is stored locally on your PS5 at `/data/ps5-rd-downloader/config.json` and is automatically masked in the UI and all log output.

---

## 3. Selecting a Sony PS5 Disk Path

PS5 Real-Debrid Downloader automatically scans all genuine mounted storage partitions on your console:

| Path | Description | Recommended Use |
| --- | --- | --- |
| `/data` | PS5 Internal SSD (e.g., `/data/downloads`, `/data/pkg`) | Fastest sequential & archive extraction speeds |
| `/mnt/ext0`, `/mnt/ext1` | M.2 NVMe / Extended Storage | Large multi-GB downloads & game archives |
| `/mnt/usb0` – `/mnt/usb7` | External USB Drives (exFAT / FAT32) | Portable transfers & backups |

- Click any drive card in **Sony Disk Destination** to select it, or click **Browse Folders** to navigate or create subfolders.
- Click **★ Save** to bookmark frequently used paths as one-click favorite chips.
- Before starting any download or extraction, the app checks free space on the target disk so you won't fill your SSD halfway through a large archive.

---

## 4. Downloading Links, Magnets & `.torrent` Files

- **Multiple Links at Once**: Paste one URL per line into the **Paste Real-Debrid Links** box — all links are queued together.
- **Inspect Link Files (Before Downloading!)**: Click **Inspect Link Files** to check what's inside a link *before* committing disk space or bandwidth:
  - For `.rar` / `.zip` / `.7z` Real-Debrid links, performs a fast **remote HTTP `Range:` header peek** (downloading only a few KB) to list every file & size inside even a 200 GB remote archive!
  - For `magnet:?` links, uploaded `.torrent` files, or torrents in **Real-Debrid Cloud → My RD Torrents**, opens an interactive **Torrent File Picker** with checkboxes so you can pick only the files you want (or cancel & remove from RD cloud).
- **Magnet Links**: Paste any `magnet:?xt=...` URI. The console submits it to Real-Debrid, selects all files, waits for Real-Debrid cloud caching/download, and automatically pulls the resulting files to your PS5 disk.
- **`.torrent` Upload**: Click **Upload .torrent** to send a `.torrent` file directly from your phone or PC straight into Real-Debrid and download the result onto your console.
- **Real-Debrid Cloud Tab**: Access your existing **My RD Downloads** and **My RD Torrents** directly without copy-pasting links.
- **Connections & Adaptive Auto-Scaling (`0` = Auto, or `1–64`)**: By default (`0`), the downloader automatically ramps connections `8 → 16 → 24 → 32 → 48 → 64` using dynamic segment work-stealing, 2 MiB TCP `SO_RCVBUF` window scaling, and Zen 2 hardware AES-NI TLS acceleration to saturate Gigabit links while automatically stepping back on HTTP 429/503 pushback. You can override this globally in Settings or per download in the queue form.

---

## 5. Archive Extraction Guide

Supported formats: **`.zip`**, **`.rar` (RAR4 & RAR5 up to 1 GB dictionary)**, **`.7z`**, **`.tar`**, **`.tar.gz` / `.tgz`**, **`.tar.bz2` / `.tbz2`**, **`.tar.xz` / `.txz`**, **`.tar.zst` / `.tzst`**.

### Automatic Extraction After Download
- Check **Auto-Extract Archive** before clicking **Download to PS5** (enabled by default).
- Check **Extract to Subfolder** to neatly unpack into `<archive_name>/` instead of mixing files into your downloads folder.
- Check **Delete Archive After Extract** if you want the original archive automatically removed *only after* extraction succeeds with zero errors (saves 50% disk space on large downloads!).

### Manual Extraction & Preview
1. Open the **Sony Disks & Archives** tab and browse to any archive file on `/data`, `/mnt/ext0..1`, or `/mnt/usb0..7`.
2. Click **Inspect** to view every file inside the archive and total uncompressed size before extracting.
3. Click **Extract** to choose destination path, subfolder toggle, password, and optional post-extract archive deletion.

### Password-Protected Archives
- Supply a password per download/extraction, or save frequently used passwords (one per line) under **Settings & Logs → Saved Archive Passwords** to try them automatically.

---

## 6. REST API Quick Reference

All mutating `POST` requests require the header `X-RD-PS5: 1`.

| Method | Endpoint | Description |
| --- | --- | --- |
| `GET` | `/api/status` | Console info, masked config, mounted drives, active download & extraction queues |
| `GET` / `POST` | `/api/config` | Read or update settings |
| `POST` | `/api/rd/verify` | Verify (and optionally save) Real-Debrid API key |
| `POST` | `/api/rd/unrestrict` | Unrestrict a single link for preview |
| `GET` | `/api/rd/downloads` | List Real-Debrid cloud downloads |
| `GET` | `/api/rd/torrents` | List Real-Debrid cloud torrents |
| `POST` | `/api/downloads/add` | Queue one or many links/magnets to a Sony disk path |
| `POST` | `/api/downloads/torrent` | Upload raw `.torrent` file bytes to Real-Debrid & queue to PS5 |
| `POST` | `/api/downloads/action` | `pause`, `resume`, `cancel`, `retry`, `remove`, `pause_all`, `resume_all`, `clear_finished` |
| `GET` | `/api/storage/drives` | List mounted Sony disks with free & total bytes |
| `GET` | `/api/storage/list?path=...` | Browse files & folders inside a Sony disk path |
| `POST` | `/api/storage/mkdir` / `rename` / `delete` | File & folder management |
| `POST` | `/api/storage/sha256` | Compute FIPS 180-4 SHA-256 hash of a file |
| `POST` | `/api/storage/pkg_inspect` / `pkg_install` | Inspect PKG header / trigger native PS5 PKG install |
| `POST` | `/api/extract/preview` / `start` / `action` | Preview, enqueue, or cancel archive extractions |
| `GET` | `/api/logs` | View secret-masked application logs |
| `GET` | `/api/update/check` | Check GitHub Releases for a newer version |

---

## 7. Troubleshooting

- **Can't reach `http://<PS5-IP>:8190`?**
  - Make sure you use **`http://`** (not `https://`) and port **`:8190`**.
  - Ensure your phone/PC and PS5 are on the same Wi-Fi/LAN subnet (disable VPNs and router AP/Client Isolation).
  - On iOS Safari/Chrome, allow **Local Network** access for the browser in iOS Settings.
- **Real-Debrid returns error code 8 (`bad_token`)?**
  - Re-copy your token from `https://real-debrid.com/apitoken` (note: refreshing your token on Real-Debrid invalidates previous keys).
- **Downloads fail with DNS errors under nanoDNS?**
  - Ensure **Network & nanoDNS (DoH)** is set to `Cloudflare DoH (1.1.1.1)` or `Quad9 DoH (9.9.9.9)` and your PS5 has working internet routing.
- **USB drive `/mnt/usb0` not appearing?**
  - Ensure the USB drive is formatted as **exFAT** (recommended for files > 4 GB) and firmly plugged in, then click **Rescan Drives**.
