<p align="center">
  <img src="assets/chrysalis-logo.png" alt="Chrysalis Icon" width="160" />
</p>

<h1 align="center">Chrysalis-NX</h1>

<p align="center">
  <b>A modern, hardware-accelerated Nintendo Switch HOME menu replacement (QLaunch) &amp; standalone launcher built on deko3d.</b>
</p>

<p align="center">
  <i>Displayed on-console as <b>Chrysalis</b> · Official project &amp; repository: <b>Chrysalis-NX</b> · <b>v2.2.1</b></i><br/>
  <i>Visually inspired primarily by <b>Cocoon</b> (independent clean-room Switch implementation — zero shared code or assets), built with gratitude to <b>SwitchU</b>, <b>CardsNX / HomeNX</b>, <b>HeliumNX</b>, <b>Sphaira</b>, <b>uLaunch</b>, <b>Switube</b>, <b>SwitchCord</b> &amp; <b>Tico</b>.</i>
</p>

---

## Showcase

<p align="center">
  <img src="assets/screenshots/hero-home.jpg" alt="Chrysalis Hero + Shelf Home Menu" width="100%" />
</p>

| Full Squircle Grid | Built-in YouTube Music Player |
| :---: | :---: |
| ![Chrysalis Full Squircle Grid](assets/screenshots/grid-home.jpg) | ![Chrysalis YouTube Music Player](assets/screenshots/youtube-music.jpg) |

| Game Info & Per-Game Captures | RetroAchievements Progress |
| :---: | :---: |
| ![Chrysalis Game Info & Media](assets/screenshots/game-info.jpg) | ![Chrysalis RetroAchievements](assets/screenshots/achievements.jpg) |

| Complete System Settings & USB MTP | Snapshots Media Gallery & Video Player |
| :---: | :---: |
| ![Chrysalis System Settings](assets/screenshots/settings.jpg) | ![Chrysalis Snapshots Gallery](assets/screenshots/snapshots-gallery.jpg) |

---

## What's New in v2.2.1

- **Fixed Full-RAM Homebrew Crashes (`reason=5`)** — Reworked QLaunch Full-RAM donor selection to stop penalizing Horizon's `NeedsUpdate` flag (which previously skipped installed retail games and forced modded/video titles like YouTube as donors). Now prefers clean unmodded SD/NAND base games, skips streaming apps & `atmosphere/contents/<tid>/exefs*` mods, defaults Full-RAM launches to 39-bit `loader_app_39bit` (1023 handles, matching stock Atmosphère `hbl.nsp`), avoids bumping the borrowed donor game in `Last Played`, and automatically blacklists any bad donor that crashes early.
- **Fixed Snapshots Video Player Blank Video** — Primes and displays video frame 0 before starting audio consumption (eliminating the H.264 B-frame reorder drop spiral where audio played without video), enables `AV_CODEC_FLAG2_FAST` + dynamic `AVDISCARD_NONREF` catch-up with a consecutive-drop cap so playback stays smooth and can never go blank, hardens the 3-texture deko3d ring under tight VRAM, and adds a Play badge on fullscreen video previews.
- **Tico ROMs in Last Played** — When **Include Ports / Retro / ROMs on Home** is enabled, launching a Tico ROM now bubbles it cleanly into **Sort: Last Played** (and **Jump Back In**) alongside Switch titles without putting standalone homebrew apps on the Home menu or bumping borrowed Full-RAM donor titles.

## What's New in v2.2.0

- **Rock-Solid QLaunch Daemon, Sleep/Wake & Zero-Crash Stability** — Eliminated detached-thread lifetime hazards (`0` `pthread_detach` across all 5 Switch binaries), hardened QLaunch `AppletApplication` worker teardown and heap bounds, fixed sleep/wake UI soft-locks, and added adaptive `apm` performance-mode management while HOME is idle.
- **Smoother 60 FPS UI & Hardware-Accelerated Rendering** — Cached blurred hero targets across static frames, optimized hot-path icon/grid/widget rendering and glyph/texture pipelines, improved `deko3d` memory & shader lifecycle hygiene, and added `audout`-only audio enforcement (`0` `audren` symbols across all binaries).
- **Hardened Networking, TLS & Media Stack** — Upgraded TLS verification & strict certificate handling across Discord, SteamGridDB, YouTube Music, and Spotify Connect (zero insecure `VERIFYPEER=0` Bearer fallbacks), improved Discord gateway inflation/dispatch/caching, fixed YouTube Music retry/seek/shutdown edges, and hardened LAN Companion & Spotify OAuth endpoints.
- **Safer OTA & Homebrew Updates + Atomic Caches** — Added magic/SHA-256/free-space checks, `exefs.nsp` overwrite protection, and `.bak` rollback for OTA & HB App Store updates, plus atomic `.tmp -> .bak` binary caches for play-time stats, Snapshots album index, and RetroAchievements.

---

## Highlights (v2.0.0)

- **4 Home Layouts, Moveable Icons & Visual Modes** — Switch live between **Hero + Glass Shelf** (full-bleed hero artwork, clean game logos, 1 or 2 shelf rows), **Full Squircle Grid** (with **3DS-style 4–7 column live zoom**), **Cinema Cover Flow** (600×900 portrait covers), and **Deck / Stage**. Includes **Light**, **Dark**, **Frosted Glass**, **Auto Day/Night**, custom **SD Theme Packs**, and **persistent drag/controller icon reordering** (hold `A` or long-press & drag any game or folder tile).
- **Modern-Retro Handheld Polish** — Glossy specular glass bevels, spring-physics tile pop & gliding focus ring, **2×2 live folder peek thumbnails**, corner platform micro-badges, **Quick Category Filter** pill bar, `ZL`/`ZR` fast page-skip, tactile **HD Rumble haptics**, **Cozy boot/wake greeting pill**, and **4 Original Procedural Retro-Nintendo-Inspired SFX Packs** (*Chrysalis Glass*, *Plaza Warm*, *Pocket Crisp*, *Wii Minimal*) plus time-of-day **Cozy Ambient BGM** — 100% clean-room synthesized with zero copyrighted Nintendo audio.
- **Zero-Key Instant Art + SteamGridDB v2 Engine + 5-Part Art Studio** — Instant out-of-the-box artwork with no API key required via Steam Store CDN, `nlib.cc` / `tinfoil.media`, and `libretro-thumbnails`. Pair with a free SteamGridDB key (or auto-imported existing CardsNX / HeliumNX / SwitchU keys & caches) for CardsNX/HeliumNX-inspired Roman-numeral & sequel-safe matching, quality scoring, DMCA placeholder rejection, `busiestX()` subject-aware framing, `clearBackground()` / `trimClear()` logo baking, dynamic per-game accent glow, a **5-Part Artwork Studio** (`Hero / Logo / Tile Cover / Box Art / Local SD`) with SwitchU-style square replacement tile covers and 1-tap reset, **`Y` "Wrong Game? Search SGDB"** overrides, and per-game **RetroAchievements** progress.
- **`R`-Button Quick Control Center Drawer & `-` Instant Game Quick-Actions Popover** — Press `R` anywhere on HOME for an instant glass drawer featuring Brightness, decoupled **HOME BGM vs YouTube Music** volume sliders, Wi-Fi / Airplane / Bluetooth Audio toggles, **live SoC temperature with a 60°C thermal alert**, live **Layout / SFX Pack / Accent** switchers, **Now Playing + 32-band FFT music visualizer**, and a 4-tile **Power bar** (Sleep / Reboot / Hekate / Shutdown). Press `-` on any tile for an instant **Game Quick-Actions** popover.
- **Power-User Suite** — Everything you need right on HOME:
  - **QR Phone-to-Switch LAN Companion:** Scan a QR code from your phone over local Wi-Fi to paste API keys (SteamGridDB / RetroAchievements / Discord), upload HEIC-converted wallpapers, lock-screen art, and custom game heroes, or browse & download Snapshots screenshots/MP4s.
  - **Library & Play Analytics:** **"Pick for Me"** weighted backlog roulette, per-game **Completion Status** tags (*Playing / Backlog / Beaten / 100% / Dropped*), and a **Most Played** visual bar chart & lifetime play-time stats.
  - **System & Homebrew Maintenance:** **Sysmodules Manager** (`boot2.flag` toggle with brick-proof core protect-list), **HB App Store `.nro` Updater**, **Config Backup & Restore** (with automatic pre-restore snapshots), and a safe **USB 3.0** toggle (`system_settings.ini` with automatic `.original.ini` backup).
  - **Display & Battery Craftsmanship:** Custom **Lock Screen wallpaper**, seamless **return-from-game capture transition**, gentle **OLED idle dimming**, and **3-tier deep-idle battery saving**.
- **Modern Card-Grouped Settings, USB MTP & GitHub OTA Updater** — Redesigned card-grouped Settings with animated pill toggles, inline sliders, live context descriptions, **`Y` cross-tab settings search**, and a **multi-segment microSD storage bar**. Includes **1-tap GitHub OTA Updates** (automatic background check, live download progress, CRC32-verified atomic staging & rollback that preserves all user configs/accounts/music/themes/art, and standalone `.nro` hot-swap), USB MTP (`libhaze`), Controllers tester & Find Controllers, Wi-Fi & Bluetooth Audio pairing, Display & Audio, Sleep Mode, Data & Storage, and System & Power (HTTPS clock sync, Reboot to Hekate on Erista & Mariko/Lite/OLED).
- **Full QLaunch Replacement + Safety Guardrails** — Runs directly as your Nintendo Switch HOME menu (`0100000000001000`) with a dedicated daemon, automatic **3-strike boot-loop brick recovery**, **Safe Mode (`recovery.flag`)**, and **Chrysalis Manager** (`ChrysalisManager.nro`) for 1-tap enable/disable, automatic backup of your previous custom QLaunch (SwitchU / CardsNX / uLaunch), and instant restore.
- **Smart Web Browser Dock Button (Zero-Forwarder 39-Bit Chromium NX!)** — Built-in **Web Browser** dock button with a **Settings → Web Browser Button** picker (`Auto`, `Chromium NX`, `BrowseNX`, `NetSurf`, `Brewser`, or `Built-in Applet`). Includes a dedicated 39-bit Full-RAM `nx-hbloader` (`loader_app_39bit`, 512 GB ASLR, 1023 handles) and restart-aware chainloader so **Chromium NX** works straight from the HOME dock with no Sphaira forwarder needed — and automatically opens Horizon's built-in Web Browser applet on top if a game is currently suspended.
- **Nintendo eShop Dock Button & Native Horizon Applets** — Launches Nintendo eShop, Wi-Fi NetConnect, Controller Grip/Order, Button Remapping, Mii Editor, User Profile, and Account Switcher cleanly via the QLaunch daemon.
- **Built-in YouTube Music Player & Spotify Connect Remote Switcher** — Switch seamlessly right inside the Music UI (`L` or tap) between **YouTube Music** (100% free native background streaming, **Speed Dial**, **Recently Played**, **Repeat / Shuffle / Queue**, **Offline `.aac` Downloads**, and optional Google TV OAuth / Cookie 2-way playlist sync) and **Spotify Connect Remote** (*requires Spotify Premium for playback controls per Spotify's Web API; Free accounts are view-only* — QR PKCE sign-in, live Now Playing + album art + seek bar, **Playlists**, **Recently Played**, **Track Search**, **Device Switcher**, and remote playback/volume controls for Spotify on your phone, PC, or speaker).
- **Integrated Discord Client & Optional Rich Presence** — Built-in **Social Drawer** for DMs, servers, channels, message composer, QR code / token login, and optional **opt-in** in-game Discord Rich Presence (disabled by default in Settings).
- **Tico Retro ROMs & Universal Detection** — Auto-discovers installed Switch titles, homebrew `.nro` apps, forwarder deduplication, and **Tico** retro ROMs (`sdmc:/tico/roms/<system>/` and `sdmc:/roms/<system>/`) with dynamic `module.json` core lookup — launching **PS2 (`tico-nethersx2`)**, **PSP (`tico-ppsspp`)**, **3DS**, **DS**, **GBA**, **SNES**, **N64**, **PS1**, **GameCube/Wii**, and more directly in **Full-RAM** mode.
- **Snapshots Media Viewer** — Full-screen screenshot gallery & hardware-accelerated FFmpeg video capture player with per-game filtering and quick sharing.

---

## Installation (Drop-in Release ZIP)

> **Requirements:** Nintendo Switch running **Atmosphère** (tested on HOS 16.0.0 – 23.x; works on Erista V1, Mariko V2, Lite, and OLED).

1. Download the latest `Chrysalis-NX-vX.Y.Z.zip` from [Releases](https://github.com/sakata32/Chrysalis-NX/releases).
2. Extract the archive to the **root of your microSD card** (`sdmc:/`), merging the `atmosphere/` and `switch/` folders:
   ```text
   sdmc:/
   ├── atmosphere/contents/0100000000001000/exefs.nsp
   └── switch/
       ├── ChrysalisNX/
       │   ├── ChrysalisNX.nro              # Standalone NRO preview mode
       │   ├── assets/                      # Certs, fonts, compiled shaders, clean-room SFX
       │   ├── backups/chrysalis_exefs.nsp  # Backup copy for Chrysalis Manager
       │   ├── bin/
       │   │   ├── chainloader.nro
       │   │   ├── loader/                  # uLoader (Applet mode)
       │   │   ├── loader_app/              # nx-hbloader v2.4.5 (36-bit Full-RAM)
       │   │   ├── loader_app_39bit/        # nx-hbloader v2.4.5 (39-bit Full-RAM for Chromium NX)
       │   │   └── menu/                    # Chrysalis QLaunch ExeFS (main + main.npdm)
       │   ├── music/                       # Drop your own .mp3/.ogg/.flac/.wav home BGM here!
       │   ├── sounds/                      # Optional custom UI .wav overrides
       │   └── themes/                      # Optional custom SD Theme Packs
       └── ChrysalisManager/
           └── ChrysalisManager.nro         # Emergency & 1-tap HOME switcher
   ```
3. **Reboot your Switch** to boot straight into **Chrysalis**!

> **Already using SwitchU, CardsNX, or uLaunch?**  
> Don't overwrite `0100000000001000/exefs.nsp` manually if you want a 1-tap rollback: copy only the `switch/` folder first, launch **`ChrysalisManager.nro`** from the Homebrew Menu, and pick **Option 1 ("Enable Chrysalis as Default HOME Menu")** — it will automatically back up your existing custom QLaunch to `prev_qlaunch_exefs.nsp` before activating Chrysalis!

### Safe Mode & Recovery
- **Automatic 3-Strike Protection:** If Chrysalis fails to reach `MenuReady` 3 boots in a row, the daemon automatically disables `0100000000001000/exefs.nsp` and boots back into stock Horizon OS.
- **Manual Recovery Anytime:** Delete or rename `sdmc:/atmosphere/contents/0100000000001000/exefs.nsp`, or launch **`ChrysalisManager.nro`** from the Homebrew Menu.

---

## Optional Add-Ons (User-Supplied)

- **Custom Home Music & UI Sounds:** Drop any `.mp3`, `.ogg`, `.flac`, `.opus`, or `.wav` tracks into `sdmc:/switch/ChrysalisNX/music/` and optional UI SFX overrides into `sdmc:/switch/ChrysalisNX/sounds/`. *(Out of the box, Chrysalis ships with 4 original procedurally synthesized SFX packs + time-of-day Cozy Ambient BGM and zero copyrighted Nintendo audio.)*
- **Chromium NX (Recommended Web Browser):** Place [`chromium-nx.nro` + `chromium-full.ext4`](https://github.com/shodowlo/chromium-nx/releases) in `sdmc:/switch/chromium-nx/`. Chrysalis auto-detects it and launches it in 39-bit Full-RAM right from the **Web Browser** dock button!
- **SteamGridDB & RetroAchievements:** Works out of the box with zero-key instant artwork; optionally enter your own free API keys in **Settings → Chrysalis & Home** (or paste them straight from your phone via the built-in **QR LAN Companion**!) — and existing CardsNX / HeliumNX / SwitchU SteamGridDB keys & art caches are automatically detected.
- **Discord & YouTube Music:** Both are completely optional. Note that Discord user-token clients / Rich Presence sit outside Discord's official Terms of Service — Rich Presence is **off by default** and strictly opt-in.

---

## Building from Source

Chrysalis-NX builds 100% standalone using **devkitA64 / devkitPro** (including compiling all deko3d `.glsl` shaders via `uam` and generating the 36-bit & 39-bit loader NPDMs via `npdmtool`).

```bash
git clone --recursive https://github.com/sakata32/Chrysalis-NX.git
cd Chrysalis-NX

# Build all Switch binaries inside the devkitPro Switch container (Podman or Docker):
podman run --rm -v "$PWD":/work:Z -w /work ghcr.io/autorunhq/switch-dev:2026.10.05 ./build.sh

# Package drop-in SD card release ZIP (dist/Chrysalis-NX-v2.2.1.zip):
./scripts/package_release.sh 2.2.1
```

---

## Inspiration, Credits & License

Huge thanks to the Nintendo Switch homebrew creators and designers whose open-source engineering and aesthetics made **Chrysalis-NX** possible:
- **Cocoon** — main visual and aesthetic inspiration behind Chrysalis-NX's overall look and feel (Chrysalis-NX is an independent, clean-room Switch QLaunch implementation with zero shared code or assets).
- **[HolyJoey / HeliumNX](https://github.com/HolyJoey/HeliumNX)** (**GPL-3.0**) — thank you for HeliumNX's trailblazing Switch HOME menu engineering, which graciously inspired Chrysalis-NX v2.0's Roman-numeral/sequel-safe SteamGridDB matching, `busiestX()` subject framing, `clearBackground()` / `trimClear()` logo baking, 4-Part Artwork Studio, QR Phone-to-Switch LAN Companion, `R`-button Quick Control Center, "Pick for Me" backlog roulette, Sysmodules Manager, HB App Store `.nro` Updater, safe USB 3.0 toggle, Config Backup/Restore, and OLED idle dimming.
- **[ad3333m / CardsNX](https://github.com/ad3333m/CardsNX)** (**CardsNX / HomeNX**, **GPL-3.0**) — thank you for building CardsNX/HomeNX, whose daemon improvements, sleep/wake architecture, SteamGridDB scoring & DMCA placeholder filtering, adaptive dynamic accent colors, 32-band FFT music visualizer, video player, Discord/media integrations, and Switch homebrew craftsmanship inspired and powered key parts of Chrysalis-NX.
- **[PoloNX / SwitchU](https://github.com/PoloNX/SwitchU)** (**SwitchU / `libnxui`**, **GPL-3.0**) — hardware-accelerated deko3d UI framework, shaders, and QLaunch foundation.
- **[ITotalJustice / Sphaira](https://github.com/ITotalJustice/sphaira)** (**GPL-3.0**) — Switch homebrew ecosystem engineering, NACP/NRO metadata conventions, and Homebrew App Store integration patterns that inspired the wider Switch launcher ecosystem.
- **[Cyan (`cyanctl`)](https://github.com/cyanctl)** — lock screen, Discord sign-in, music player, and RAM stability work upstream in HomeNX/CardsNX.
- **[dl3g0](https://github.com/dl3g0/Switube)** (**Switube**) — YouTube Music streaming & PCM audio architecture.
- **Switch homebrew & handheld UI community** — **iiSU**, **Corando98** (**LemoNX**), **SwitchCord**, and **Tico**.
- **[Atmosphère-NX](https://github.com/Atmosphere-NX)** (`libstratosphere`, `libhaze`), **[XorTroll](https://github.com/XorTroll/uLaunch)** (`uLoader`), and **[switchbrew](https://github.com/switchbrew)** (`libnx`, `nx-hbloader`).

Chrysalis-NX is released under the **GNU General Public License v3.0** (`LICENSE`).  
See [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md) and `licenses/` for full upstream attributions and license texts (including Poppins, DejaVu Sans, Material Icons, and portlibs).

---

## Disclaimer

- **Not affiliated with Nintendo:** Chrysalis-NX is an independent, fan-made open-source project and is not affiliated with, endorsed by, or supported by Nintendo. Nintendo Switch, Joy-Con, Nintendo eShop, and Mii are trademarks of Nintendo; all other names and logos belong to their respective owners.
- **No Warranty & CFW Risk:** Provided **"as is"** without warranty of any kind under GPL-3.0. Modifying a console or running custom firmware (Atmosphère) is done at your own risk and may void warranties or result in bans from Nintendo online services. Always back up your microSD card and saves.
- **No Piracy:** Chrysalis-NX does not include, host, download, or link to games, ROMs, firmware, cryptographic keys, or copyrighted material.
- **Optional Third-Party Services:** The optional Discord client / Rich Presence (off by default) and YouTube Music integrations interact with unofficial third-party endpoints and are used strictly at your own risk.
