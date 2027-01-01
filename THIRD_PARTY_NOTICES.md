# Third-Party Notices & Licenses

**Chrysalis-NX** builds on top of the Nintendo Switch open-source homebrew ecosystem. Every third-party component, shader, loader, and font bundled or referenced by this repository is credited below along with its license.

---

## Core Libraries & Upstream Components

| Component | Upstream Project | License | License Text |
| --- | --- | --- | --- |
| **libnxui** & deko3d GLSL shaders (`app/shaders/*.glsl`) | [PoloNX/SwitchU](https://github.com/PoloNX/SwitchU) | GPL-3.0 | `LICENSE` |
| **QLaunch Daemon & SMI protocol** (`daemon/`, `third_party/common/`) | [PoloNX/SwitchU](https://github.com/PoloNX/SwitchU) & [ad3333m/CardsNX](https://github.com/ad3333m/CardsNX) (with contributions by [cyanctl](https://github.com/cyanctl)) | GPL-3.0 | `LICENSE` |
| **SteamGridDB v2 Matching, Art Baking, QR LAN Companion, Sysmodules, HB Updater, Backup & Quick Control Center Architecture** | Clean-room implementations inspired by [HolyJoey/HeliumNX](https://github.com/HolyJoey/HeliumNX), [ad3333m/CardsNX](https://github.com/ad3333m/CardsNX), [PoloNX/SwitchU](https://github.com/PoloNX/SwitchU), and [ITotalJustice/sphaira](https://github.com/ITotalJustice/sphaira) | GPL-3.0 | `LICENSE` |
| **Discord Client Stack** (`app/source/discord_stack/`) | SwitchCord / [ad3333m/CardsNX](https://github.com/ad3333m/CardsNX) ([cyanctl](https://github.com/cyanctl)) | GPL-3.0 | `LICENSE` |
| **YouTube Music Client & PCM Mixer** (`app/source/ytmusic_stack/`) | [dl3g0/Switube](https://github.com/dl3g0/Switube) / [ad3333m/CardsNX](https://github.com/ad3333m/CardsNX) | GPL-3.0 | `LICENSE` |
| **Atmosphère-libs (`libstratosphere`, `libvapours`)** | [Atmosphere-NX/Atmosphere-libs](https://github.com/Atmosphere-NX/Atmosphere-libs) | GPL-2.0 | `licenses/GPL-2.0-Atmosphere.txt` |
| **libhaze** (USB MTP responder) | [Atmosphere-NX/Atmosphere](https://github.com/Atmosphere-NX/Atmosphere) | GPL-2.0 | `licenses/GPL-2.0-Atmosphere.txt` |
| **uLoader** (`loaders/loader/`) | [XorTroll/uLaunch](https://github.com/XorTroll/uLaunch) | GPL-2.0 | `loaders/loader/README.md` |
| **nx-hbloader v2.4.5** (`loaders/loader_app/`, `loaders/loader_app_39bit/`) | [switchbrew/nx-hbloader](https://github.com/switchbrew/nx-hbloader) | ISC | `loaders/loader_app/README.md` |
| **libnx & devkitA64 portlibs** (deko3d, FFmpeg, SDL2, SDL2_mixer, curl, mbedTLS, minizip, libwebp, libpng, FreeType) | [devkitPro](https://devkitpro.org/) / [switchbrew/libnx](https://github.com/switchbrew/libnx) | ISC / MIT / LGPL / GPL | Upstream portlibs |
| **nlohmann/json** (`app/third_party/nlohmann/`) | [nlohmann/json](https://github.com/nlohmann/json) | MIT | Embedded in header |
| **yyjson** (`app/source/discord_stack/third_party/`) | [ibireme/yyjson](https://github.com/ibireme/yyjson) | MIT | Embedded in source |
| **QR Code Generator** (`app/source/discord_stack/third_party/`) | [nayuki/QR-Code-generator](https://github.com/nayuki/QR-Code-generator) | MIT | Embedded in source |
| **stb_image / stb_image_resize** (`third_party/nxui/include/nxui/third_party/stb/`) | [nothings/stb](https://github.com/nothings/stb) | MIT / Public Domain | Embedded in headers |

### Upstream Open-Source & Aesthetic Attributions
Chrysalis-NX is licensed under **GPL-3.0** and gratefully acknowledges the following GPL-3.0 Switch homebrew projects and community designs:
- **[HolyJoey / HeliumNX](https://github.com/HolyJoey/HeliumNX)** (GPL-3.0) — Roman-numeral/sequel-safe SteamGridDB matching, subject-aware `busiestX()` hero framing, `clearBackground()` / `trimClear()` logo processing, 4-part artwork picker concepts, QR Phone-to-Switch LAN companion workflows, Quick Control Center, Sysmodules discovery, Homebrew App Store `.nro` updater patterns, safe USB 3.0 toggling, Config Backup/Restore, and OLED idle dimming.
- **[ad3333m / CardsNX](https://github.com/ad3333m/CardsNX)** (GPL-3.0) — QLaunch daemon sleep/wake flow, SteamGridDB scoring & DMCA placeholder rejection, adaptive game-accent color extraction, 32-band FFT music visualization, Discord/media integrations, and Switch launcher engineering.
- **[PoloNX / SwitchU](https://github.com/PoloNX/SwitchU)** (GPL-3.0) — `libnxui` deko3d UI engine, shaders, and QLaunch foundation.
- **[ITotalJustice / Sphaira](https://github.com/ITotalJustice/sphaira)** (GPL-3.0) — Switch NACP/NRO conventions, Homebrew App Store package handling patterns, and Switch homebrew tooling inspiration.
- **Switch homebrew community** — visual and UX inspiration across handheld launchers. Chrysalis-NX is an independent Switch homebrew project.

### License Compatibility Note (GPL-2.0 vs GPL-3.0)
Like upstream SwitchU and CardsNX, Chrysalis-NX's QLaunch daemon links `libstratosphere` (GPL-2.0) and the UI binary links `libhaze` (GPL-2.0) alongside GPL-3.0 components (`libnxui`, SwitchU, Switube). Because GPL-2.0-only and GPL-3.0 are legally incompatible when distributed as combined binaries, please keep this in mind if redistributing compiled binaries; complete corresponding source code is provided in this repository and its submodules.

---

## Bundled Fonts, Audio & Root Certificates

| Asset | Source | License | License Text |
| --- | --- | --- | --- |
| **Montserrat** (`Montserrat-{Regular,Medium,SemiBold,Bold}.ttf`) | [The Montserrat Project Authors](https://github.com/JulietaUla/Montserrat) | SIL Open Font License 1.1 | `app/romfs/fonts/Montserrat-OFL.txt` |
| **DejaVu Sans** (`DejaVuSans.ttf`) | [DejaVu Fonts](https://dejavu-fonts.github.io/) | Bitstream Vera / Arev / Public Domain | `licenses/DejaVu-LICENSE.txt` |
| **Material Icons** (`MaterialIcons-Regular.ttf`) | [Google Material Design Icons](https://github.com/google/material-design-icons) | Apache License 2.0 | `licenses/Apache-2.0.txt` |
| **TLS Root Certificates** (`app/romfs/certs/*.pem`) | ISRG Root X1/X2, Google Trust Services R1/R3/R4, GlobalSign R3, Sectigo Root E46, USERTrust ECC | Public CA Root Certificates | Mozilla / CA roots |
| **Default UI Sound Effects & Procedural Audio Packs** (`app/romfs/sounds/*.wav`, `app/source/services/ProceduralSfx.hpp`) | Original procedurally synthesized clean-room WAVs & runtime DSP packs (*Chrysalis Glass*, *Plaza Warm*, *Pocket Crisp*, *Wii Minimal*, plus time-of-day *Cozy Ambient BGM*) | GPL-3.0 (Chrysalis-NX) | `LICENSE` |
| **Platform Logo Sprite Atlases** (`app/romfs/icons/platform_badges_*.png`) | [ES-DE `system-logos`](https://gitlab.com/es-de/themes/themes-assets) & [Simple Icons](https://github.com/simple-icons/simple-icons) (Homebrew) | MIT / CC0 1.0 (trademarks belong to their respective owners) | Upstream repositories |
| **Sculpted Dock & UI Icon Atlas** (`app/romfs/icons/ui_icons_atlas.png`) | Original clean-room vector dock/hardware icons (GPL-3.0) + [Simple Icons](https://github.com/simple-icons/simple-icons) service emblems (Discord, YouTube Music, Spotify) | GPL-3.0 / CC0 1.0 | `LICENSE` |
| **Nintendo Controller Button Glyphs** | Loaded at runtime from Horizon OS via `plGetSharedFontByType(PlSharedFontType_NintendoExt)` | Not distributed by this repository | Console firmware |

No copyrighted Nintendo fonts, background music, sound effects, firmware files, or cryptographic keys are included in this repository.
