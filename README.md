<p align="center">
  <img src="assets/chrysalis-logo.png" alt="Chrysalis Icon" width="160" />
</p>

<h1 align="center">Chrysalis-NX</h1>

<p align="center">
  <b>A modern, hardware-accelerated Nintendo Switch HOME menu replacement (QLaunch) &amp; standalone launcher built on deko3d.</b>
</p>

<p align="center">
  <i>Displayed on-console as <b>Chrysalis</b> · Official project &amp; repository: <b>Chrysalis-NX</b></i><br/>
  <i>Inspired by <b>Cocoon</b>, <b>CardsNX / HomeNX</b>, <b>SwitchU</b>, <b>uLaunch</b>, <b>Switube</b>, <b>SwitchCord</b> &amp; <b>Tico</b>.</i>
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

| Complete System Settings & USB MTP | Picnic Media Gallery & Video Player |
| :---: | :---: |
| ![Chrysalis System Settings](assets/screenshots/settings.jpg) | ![Chrysalis Picnic Gallery](assets/screenshots/picnic-gallery.jpg) |

---

## Highlights

- **Dual Layouts, Moveable Icons & Visual Modes** — Instant 1-tap toggle between **Hero + Glass Shelf** (full-bleed hero artwork, clean game logos, 1 or 2 shelf rows) and **Full Squircle Grid**, with **Light**, **Dark**, **Frosted Glass**, **Auto Day/Night**, custom **SD Theme Packs**, and **persistent drag/controller icon reordering** (hold `A` or long-press & drag any game or folder tile to arrange your HOME screen and folders however you like).
- **Full QLaunch Replacement + Safety Guardrails** — Runs directly as your Nintendo Switch HOME menu (`0100000000001000`) with a dedicated daemon, automatic **3-strike boot-loop brick recovery**, **Safe Mode (`recovery.flag`)**, and **Chrysalis Manager** (`ChrysalisManager.nro`) for 1-tap enable/disable, automatic backup of your previous custom QLaunch (SwitchU / CardsNX / uLaunch), and instant restore.
- **Smart Web Browser Dock Button (Zero-Forwarder 39-Bit Chromium NX!)** — Built-in **Web Browser** dock button with a **Settings → Web Browser Button** picker (`Auto`, `Chromium NX`, `BrowseNX`, `NetSurf`, `Brewser`, or `Built-in Applet`). Includes a dedicated 39-bit Full-RAM `nx-hbloader` (`loader_app_39bit`, 512 GB ASLR, 1023 handles) and restart-aware chainloader so **Chromium NX** works straight from the HOME dock with no Sphaira forwarder needed — and automatically opens Horizon's built-in Web Browser applet on top if a game is currently suspended.
- **Nintendo eShop Dock Button & Native Horizon Applets** — Launches Nintendo eShop, Wi-Fi NetConnect, Controller Grip/Order, Button Remapping, Mii Editor, User Profile, and Account Switcher cleanly via the QLaunch daemon.
- **Built-in YouTube Music Player** — Background music streaming (keeps playing while browsing!), **Speed Dial**, **Recently Played**, **Repeat / Shuffle / Queue**, **Offline `.aac` Downloads**, and optional **Google TV OAuth QR / Browser Cookie** sign-in with **2-way YouTube playlist sync**.
- **Integrated Discord Client & Optional Rich Presence** — Built-in **Social Drawer** for DMs, servers, channels, message composer, QR code / token login, and optional **opt-in** in-game Discord Rich Presence (disabled by default in Settings).
- **Tico Retro ROMs & Universal Detection** — Auto-discovers installed Switch titles, homebrew `.nro` apps, forwarder deduplication, and **Tico** retro ROMs (`sdmc:/tico/roms/<system>/` and `sdmc:/roms/<system>/`) with dynamic `module.json` core lookup — launching **PS2 (`tico-nethersx2`)**, **PSP (`tico-ppsspp`)**, **3DS**, **DS**, **GBA**, **SNES**, **N64**, **PS1**, **GameCube/Wii**, and more directly in **Full-RAM** mode.
- **Picnic Media Viewer** — Full-screen screenshot gallery & hardware-accelerated FFmpeg video capture player with per-game filtering and quick sharing.
- **SteamGridDB & RetroAchievements** — Optional SteamGridDB Hero/Logo fetcher, interactive **Art Picker**, custom Hero pan/zoom/dim crop editor, bulk art download, automatic reuse of existing SwitchU/CardsNX/Tico caches, and per-game **RetroAchievements** progress.
- **Complete Console Settings, Built-in USB MTP & GitHub OTA Updater** — 7-tab Settings suite covering **1-tap GitHub OTA Updates** (automatic background update check on launch, live download progress, CRC32-verified atomic ZIP install that preserves all user configs/accounts/music/themes, and 1-tap reboot), USB MTP (direct SD access over USB-C via `libhaze`), Controllers (live stick/button/rumble tester & Find Controllers), Wi-Fi & Bluetooth Audio pairing, Display & Audio, Sleep Mode, Data & Storage (SD speed benchmark, Software Move/Delete/Hide/Rename), and System & Power (HTTPS clock sync, Reboot to Hekate on both Erista & Mariko/Lite/OLED).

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

- **Custom Home Music & UI Sounds:** Drop any `.mp3`, `.ogg`, `.flac`, `.opus`, or `.wav` tracks into `sdmc:/switch/ChrysalisNX/music/` and optional UI SFX overrides into `sdmc:/switch/ChrysalisNX/sounds/`. *(Chrysalis ships with clean-room synthesized UI sounds and zero copyrighted Nintendo audio.)*
- **Chromium NX (Recommended Web Browser):** Place [`chromium-nx.nro` + `chromium-full.ext4`](https://github.com/shodowlo/chromium-nx/releases) in `sdmc:/switch/chromium-nx/`. Chrysalis auto-detects it and launches it in 39-bit Full-RAM right from the **Web Browser** dock button!
- **SteamGridDB & RetroAchievements:** Enter your own free API keys in **Settings → Chrysalis & Home** to enable online art lookup and achievement tracking.
- **Discord & YouTube Music:** Both are completely optional. Note that Discord user-token clients / Rich Presence sit outside Discord's official Terms of Service — Rich Presence is **off by default** and strictly opt-in.

---

## Building from Source

Chrysalis-NX builds 100% standalone using **devkitA64 / devkitPro** (including compiling all deko3d `.glsl` shaders via `uam` and generating the 36-bit & 39-bit loader NPDMs via `npdmtool`).

```bash
git clone --recursive https://github.com/sakata32/Chrysalis-NX.git
cd Chrysalis-NX

# Build all Switch binaries inside the devkitPro Switch container (Podman or Docker):
podman run --rm -v "$PWD":/work:Z -w /work ghcr.io/autorunhq/switch-dev:2026.10.05 ./build.sh

# Package drop-in SD card release ZIP (dist/Chrysalis-NX-v1.1.1.zip):
./scripts/package_release.sh 1.1.1
```

---

## Inspiration, Credits & License

Huge thanks to the Switch homebrew creators whose open-source work and design made **Chrysalis-NX** possible:
- **[ad3333m](https://github.com/ad3333m/CardsNX)** (**CardsNX / HomeNX**) — thank you for building CardsNX/HomeNX, whose daemon improvements, video player, Discord/media integrations, and Switch homebrew engineering inspired and powered key parts of Chrysalis-NX.
- **[PoloNX](https://github.com/PoloNX/SwitchU)** (**SwitchU / `libnxui`**) — hardware-accelerated deko3d UI framework, shaders, and QLaunch foundation.
- **[Cyan (`cyanctl`)](https://github.com/cyanctl)** — lock screen, Discord sign-in, music player, and RAM stability work upstream in HomeNX/CardsNX.
- **[dl3g0](https://github.com/dl3g0/Switube)** (**Switube**) — YouTube Music streaming & PCM audio architecture.
- **Cocoon** UI concept, **Corando98** (**LemoNX**), **SwitchCord**, and **Tico** — visual & feature inspiration.
- **[Atmosphère-NX](https://github.com/Atmosphere-NX)** (`libstratosphere`, `libhaze`), **[XorTroll](https://github.com/XorTroll/uLaunch)** (`uLoader`), and **[switchbrew](https://github.com/switchbrew)** (`libnx`, `nx-hbloader`).

Chrysalis-NX is released under the **GNU General Public License v3.0** (`LICENSE`).  
See [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md) and `licenses/` for full upstream attributions and license texts (including Poppins, DejaVu Sans, Material Icons, and portlibs).

---

## Disclaimer

- **Not affiliated with Nintendo:** Chrysalis-NX is an independent, fan-made open-source project and is not affiliated with, endorsed by, or supported by Nintendo. Nintendo Switch, Joy-Con, Nintendo eShop, and Mii are trademarks of Nintendo; all other names and logos belong to their respective owners.
- **No Warranty & CFW Risk:** Provided **"as is"** without warranty of any kind under GPL-3.0. Modifying a console or running custom firmware (Atmosphère) is done at your own risk and may void warranties or result in bans from Nintendo online services. Always back up your microSD card and saves.
- **No Piracy:** Chrysalis-NX does not include, host, download, or link to games, ROMs, firmware, cryptographic keys, or copyrighted material.
- **Optional Third-Party Services:** The optional Discord client / Rich Presence (off by default) and YouTube Music integrations interact with unofficial third-party endpoints and are used strictly at your own risk.
