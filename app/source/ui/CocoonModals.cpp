#include "ui/CocoonApp.hpp"
#include <nxui/Application.hpp>
#include <nxui/core/Input.hpp>
#include <switchu/hekate_rtc.hpp>
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace cocoon {

namespace {
constexpr float kScreenW = 1280.f;
constexpr float kScreenH = 720.f;
} // namespace

// ═════════════════════════════════════════════════════════════════════════════
// 1. COCOON WAKE LOCK SCREEN
// ═════════════════════════════════════════════════════════════════════════════

void CocoonApp::handleLockScreenInput(float dt) {
    auto& in = app().input();

    if (m_lockTapTimer > 0.f) {
        m_lockTapTimer = std::max(0.f, m_lockTapTimer - dt);
        if (m_lockTapTimer == 0.f) m_lockUnlockTaps = 0;
    }

    // Quick resume suspended game straight from Lock Screen with [X]
    if (m_daemon.hasSuspendedApp() && in.isDown(nxui::Button::X)) {
        m_lockScreenOpen = false;
        m_lockUnlockTaps = 0;
        m_audio.play(SoundId::Launch);
        if (m_daemon.resumeApplication()) {
            app().requestExit();
        }
        return;
    }

    const bool anyTap =
        in.isDown(nxui::Button::A) || in.isDown(nxui::Button::B) ||
        in.isDown(nxui::Button::Y) || in.isDown(nxui::Button::L) ||
        in.isDown(nxui::Button::R) || in.isDown(nxui::Button::ZL) ||
        in.isDown(nxui::Button::ZR) || in.isDown(nxui::Button::Plus) ||
        (in.touchUp() && in.touchDuration() < 0.35f);

    if (anyTap) {
        ++m_lockUnlockTaps;
        m_lockTapTimer = 1.6f;
        m_audio.play(m_lockUnlockTaps >= 3 ? SoundId::OpenModal : SoundId::Move);
        if (m_lockUnlockTaps >= 3) {
            m_lockScreenOpen = false;
            m_lockUnlockTaps = 0;
            m_lockTapTimer = 0.f;
        }
    }
}

void CocoonApp::renderLockScreen(nxui::Renderer& ren) {
    const auto& pal = m_theme.palette();
    const LibraryEntry* bgEnt = (m_daemon.hasSuspendedApp() && !m_daemon.suspendedIsHomebrew())
        ? m_lib.findByTitleId(m_daemon.suspendedAppId())
        : selectedEntry();

    // Pass selectedEntry() so the HeroCrop matches the currently loaded m_sgdb.currentHero()
    drawHeroLayer(ren, {0.f, 0.f, kScreenW, kScreenH}, selectedEntry(), 0.f);
    ren.drawRect({0.f, 0.f, kScreenW, kScreenH}, nxui::Color(0.f, 0.f, 0.f, 0.38f));
    ren.captureToOffscreen();
    ren.applyBlur(2.6f, 3);
    ren.drawOffscreen(0, {0.f, 0.f, kScreenW, kScreenH});
    ren.drawRect({0.f, 0.f, kScreenW, kScreenH}, nxui::Color(0x0B0E1478u));

    const auto& st = m_sys.status();

    // Top centered date + battery + Wi-Fi status pill
    char statBuf[96]{};
    std::snprintf(statBuf, sizeof(statBuf), "%s   •   %d%%%s   •   %s",
                  st.dateText.empty() ? "Nintendo Switch" : st.dateText.c_str(),
                  st.batteryPercent, st.charging ? " Chg" : "",
                  st.wifiConnected ? "Wi-Fi" : "Offline");
    nxui::Vec2 ssz = m_fonts.body.measure(statBuf);
    const nxui::Rect topPill{(kScreenW - (ssz.x + 56.f)) * 0.5f, 44.f, ssz.x + 56.f, 44.f};
    draw::drawSurface(ren, topPill, 22.f, pal, 0);
    ren.drawText(statBuf, {topPill.center().x - ssz.x * 0.5f, topPill.center().y - ssz.y * 0.5f - 1.f},
                 &m_fonts.body, pal.textPrimary);

    // Big Cocoon Clock Card
    const nxui::Rect clkCard{(kScreenW - 480.f) * 0.5f, 168.f, 480.f, 224.f};
    draw::drawShadow(ren, clkCard, 32.f, 0.36f);
    ren.drawRoundedRect(clkCard, nxui::Color(0x141924C8u), 32.f);
    ren.drawRoundedRectOutline(clkCard, pal.accentMint.withAlpha(0.65f), 32.f, 1.8f);

    draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kLock,
                            {clkCard.center().x, clkCard.y + 42.f}, pal.accentMint, 30.f);

    nxui::Vec2 csz = m_fonts.title.measure(st.clockText);
    const float sc = 1.95f;
    ren.drawText(st.clockText,
                 {clkCard.center().x - csz.x * sc * 0.5f, clkCard.y + 74.f},
                 &m_fonts.title, nxui::Color::white(), sc);

    if (m_daemon.hasSuspendedApp()) {
        std::string sus = "Suspended: " + suspendedDisplayName() + "   •   [X] Resume";
        sus = draw::ellipsize(sus, m_fonts.small, clkCard.width - 40.f);
        nxui::Vec2 bsz = m_fonts.small.measure(sus);
        ren.drawText(sus, {clkCard.center().x - bsz.x * 0.5f, clkCard.bottom() - 36.f},
                     &m_fonts.small, pal.accentMint);
    } else {
        std::string sub = m_sys.profileName() + "  •  Chrysalis";
        nxui::Vec2 bsz = m_fonts.small.measure(sub);
        ren.drawText(sub, {clkCard.center().x - bsz.x * 0.5f, clkCard.bottom() - 36.f},
                     &m_fonts.small, nxui::Color(0xD2DAE8FFu));
    }

    // Classic Switch 3-Tap Unlock Dots Pill
    const nxui::Rect unPill{(kScreenW - 390.f) * 0.5f, 470.f, 390.f, 88.f};
    ren.drawRoundedRect(unPill, nxui::Color(0x141924CCu), 24.f);
    ren.drawRoundedRectOutline(unPill, nxui::Color(1.f, 1.f, 1.f, 0.22f), 24.f, 1.2f);

    const std::string prompt = "Press the same button 3 times (or tap) to unlock";
    nxui::Vec2 psz = m_fonts.small.measure(prompt);
    ren.drawText(prompt, {unPill.center().x - psz.x * 0.5f, unPill.y + 18.f},
                 &m_fonts.small, nxui::Color(0xE8EEF8FFu));

    for (int d = 0; d < 3; ++d) {
        const float cx = unPill.center().x + (d - 1) * 44.f;
        const float cy = unPill.y + 58.f;
        const bool lit = (d < m_lockUnlockTaps);
        ren.drawCircle({cx, cy}, lit ? 11.f : 9.f,
                       lit ? pal.accentMint : nxui::Color(1.f, 1.f, 1.f, 0.22f));
    }
}

// ═════════════════════════════════════════════════════════════════════════════
// 2. QUICK POWER MENU MODAL (SLEEP / RESTART / REBOOT TO HEKATE / POWER OFF)
// ═════════════════════════════════════════════════════════════════════════════

void CocoonApp::openPowerMenu() {
    m_powerMenuOpen = true;
    m_powerMenuCursor = 0;
    m_audio.play(SoundId::OpenModal);
}

void CocoonApp::handlePowerMenuInput(const NavDirs& nav) {
    auto& in = app().input();

    if (in.isDown(nxui::Button::B) || in.isDown(nxui::Button::Plus)) {
        m_powerMenuOpen = false;
        m_audio.play(SoundId::Back);
        return;
    }

    if (nav.left)  { m_powerMenuCursor = (m_powerMenuCursor + 3) % 4; m_audio.play(SoundId::Move); return; }
    if (nav.right) { m_powerMenuCursor = (m_powerMenuCursor + 1) % 4; m_audio.play(SoundId::Move); return; }

    bool touchAct = false;
    if (in.touchUp() && in.touchDuration() < 0.35f) {
        const float tx = in.touchX(), ty = in.touchY();
        for (int i = 0; i < 4; ++i) {
            if (m_powerMenuRects[i].contains(tx, ty)) {
                m_powerMenuCursor = i;
                touchAct = true;
                break;
            }
        }
    }

    if (!in.isDown(nxui::Button::A) && !touchAct) return;
    const int pick = m_powerMenuCursor;
    m_powerMenuOpen = false;

    if (pick == 0) {
        m_audio.play(SoundId::Select);
        prepareForSleep();
        if (DaemonBridge::isQLaunchBuild()) m_daemon.enterSleep();
        else appletRequestToSleep();
    } else if (pick == 1) {
        if (m_lib.moveStatus().active) {
            showToast("Wait for software transfer to finish first!", 2.5f);
            m_audio.play(SoundId::Back);
            return;
        }
        openConfirmModal("Restart Nintendo Switch?",
                         "Safely flushes microSD writes and reboots Horizon OS (AutoRCM-safe).",
                         "Restart Now", true, [this]() {
                             prepareSafePowerAction();
                             if (DaemonBridge::isQLaunchBuild()) m_daemon.rebootConsole();
                             else spsmShutdown(true);
                         });
    } else if (pick == 2) {
        if (m_lib.moveStatus().active) {
            showToast("Wait for software transfer to finish first!", 2.5f);
            m_audio.play(SoundId::Back);
            return;
        }
        openConfirmModal("Reboot to Hekate?",
                         "Boots directly into Hekate's menu (Erista payload / Mariko & OLED RTC).",
                         "Reboot to Hekate", false, [this]() {
                             prepareSafePowerAction();
                             if (DaemonBridge::isQLaunchBuild()) m_daemon.rebootToHekate();
                             else rebootToHekateStandalone();
                         });
    } else if (pick == 3) {
        if (m_lib.moveStatus().active) {
            showToast("Wait for software transfer to finish first!", 2.5f);
            m_audio.play(SoundId::Back);
            return;
        }
        openConfirmModal("Power Off Nintendo Switch?",
                         "Safely flushes microSD writes and shuts down your console completely.",
                         "Power Off", true, [this]() {
                             prepareSafePowerAction();
                             if (DaemonBridge::isQLaunchBuild()) m_daemon.shutdownConsole();
                             else spsmShutdown(false);
                         });
    }
}

void CocoonApp::renderPowerMenuModal(nxui::Renderer& ren) {
    const auto& pal = m_theme.palette();
    ren.drawRect({0.f, 0.f, kScreenW, kScreenH}, nxui::Color(0.f, 0.f, 0.f, 0.66f));

    const nxui::Rect card{150.f, 206.f, kScreenW - 300.f, 308.f};
    draw::drawShadow(ren, card, 28.f, 0.40f);
    ren.drawRoundedRect(card, pal.cardBg, 28.f);
    ren.drawRoundedRectOutline(card, pal.surfacePillBorder, 28.f, 1.5f);

    draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kPower,
                            {card.x + 42.f, card.y + 42.f}, pal.accentMint, 28.f);
    ren.drawText("Power Options", {card.x + 66.f, card.y + 26.f}, &m_fonts.title, pal.textPrimary);

    struct PowSpec { const char* title; const char* sub; uint32_t glyph; nxui::Color col; };
    const PowSpec items[4] = {
        {"Sleep",       "Standby Mode",    draw::icon::kBedtime, pal.badgeTime},
        {"Restart",     "AutoRCM-Safe",    draw::icon::kRefresh, pal.accentMint},
        {"Hekate",      "Bootloader Menu", draw::icon::kRestart, pal.badgeTrophy},
        {"Power Off",   "Full Shutdown",   draw::icon::kPower,   nxui::Color(0xF25C68FFu)},
    };

    const float pad = 28.f, gap = 18.f;
    const float w = (card.width - pad * 2.f - gap * 3.f) / 4.f;
    const float y = card.y + 92.f, h = 162.f;

    for (int i = 0; i < 4; ++i) {
        const nxui::Rect r{card.x + pad + i * (w + gap), y, w, h};
        m_powerMenuRects[i] = r;
        const bool foc = (i == m_powerMenuCursor);

        ren.drawRoundedRect(r, foc ? items[i].col.withAlpha(0.20f) : pal.cardSubtle, 22.f);
        ren.drawRoundedRectOutline(r, foc ? items[i].col : pal.cardDivider, 22.f, foc ? 2.5f : 1.0f);

        ren.drawCircle({r.center().x, r.y + 52.f}, 28.f, items[i].col.withAlpha(foc ? 0.95f : 0.22f));
        draw::drawGlyphCentered(ren, m_fonts.icons, items[i].glyph,
                                {r.center().x, r.y + 52.f},
                                foc ? nxui::Color::white() : items[i].col, 28.f);

        nxui::Vec2 tsz = m_fonts.heading.measure(items[i].title);
        ren.drawText(items[i].title, {r.center().x - tsz.x * 0.5f, r.y + 94.f},
                     &m_fonts.heading, pal.textPrimary);
        nxui::Vec2 ssz = m_fonts.micro.measure(items[i].sub);
        ren.drawText(items[i].sub, {r.center().x - ssz.x * 0.5f, r.y + 126.f},
                     &m_fonts.micro, pal.textMuted);
    }

    ren.drawText("Left / Right: Choose   •   A / Tap: Confirm   •   B: Cancel",
                 {card.x + 30.f, card.bottom() - 32.f}, &m_fonts.micro, pal.textMuted);
}

// ═════════════════════════════════════════════════════════════════════════════
// 3. MULTI-USER ACCOUNT PICKER MODAL
// ═════════════════════════════════════════════════════════════════════════════

void CocoonApp::openAccountPickerForLaunch(const LibraryEntry& entry) {
    auto snap = std::make_shared<LibraryEntry>();
    snap->kind       = entry.kind;
    snap->key        = entry.key;
    snap->title      = entry.title;
    snap->titleId    = entry.titleId;
    snap->nroPath    = entry.nroPath;
    snap->romPath    = entry.romPath;
    snap->ticoSystem = entry.ticoSystem;
    m_accPickerEntry = std::move(snap);
    m_accPickerCursor = std::max(0, m_sys.activeAccountIndex());
    m_accPickerOpen = true;
    m_audio.play(SoundId::OpenModal);
}

void CocoonApp::openAccountPickerForSwitch() {
    if (m_sys.accounts().empty()) {
        showToast("No Nintendo Switch user profiles found", 2.2f);
        m_audio.play(SoundId::Back);
        return;
    }
    m_accPickerEntry.reset(); // nullptr = switch main active profile (not game launch)
    m_accPickerCursor = std::max(0, m_sys.activeAccountIndex());
    m_accPickerOpen = true;
    m_audio.play(SoundId::OpenModal);
}

void CocoonApp::handleAccountPickerInput(const NavDirs& nav) {
    auto& in = app().input();
    const auto& accs = m_sys.accounts();
    const int n = std::min(8, static_cast<int>(accs.size()));

    if (in.isDown(nxui::Button::B) || n == 0) {
        m_accPickerOpen = false;
        m_accPickerEntry.reset();
        m_audio.play(SoundId::Back);
        return;
    }

    m_accPickerCursor = std::clamp(m_accPickerCursor, 0, n - 1);
    if (nav.left)  { m_accPickerCursor = (m_accPickerCursor + n - 1) % n; m_audio.play(SoundId::Move); return; }
    if (nav.right) { m_accPickerCursor = (m_accPickerCursor + 1) % n;     m_audio.play(SoundId::Move); return; }

    // In main-profile switcher mode: [X] toggles "Ask Every Launch", [Y] opens Horizon User Page!
    if (!m_accPickerEntry) {
        if (in.isDown(nxui::Button::X)) {
            m_cfg.defaultUserUidHex.clear();
            m_cfg.save();
            m_accPickerOpen = false;
            m_audio.play(SoundId::Select);
            showToast("Profile mode: Ask on every game launch", 2.4f);
            return;
        }
        if (in.isDown(nxui::Button::Y)) {
            AccountUid uid = accs[m_accPickerCursor].uid;
            m_accPickerOpen = false;
            m_audio.play(SoundId::Select);
            if (DaemonBridge::isQLaunchBuild()) {
                if (m_daemon.launchUserPage(uid)) {
                    app().requestExit();
                }
            } else {
                showToast("User Page requires QLaunch mode", 2.2f);
            }
            return;
        }
    }

    bool touchAct = false;
    if (in.touchUp() && in.touchDuration() < 0.35f) {
        const float tx = in.touchX(), ty = in.touchY();
        for (int i = 0; i < n; ++i) {
            if (m_accPickerRects[i].contains(tx, ty)) {
                m_accPickerCursor = i;
                touchAct = true;
                break;
            }
        }
    }

    if (in.isDown(nxui::Button::A) || touchAct) {
        if (m_accPickerEntry) {
            auto ent = m_accPickerEntry;
            AccountUid chosenUid = accs[m_accPickerCursor].uid;
            m_sys.setActiveAccount(m_accPickerCursor);
            m_accPickerOpen = false;
            m_accPickerEntry.reset();
            launchSelectedEntry(*ent, &chosenUid);
        } else {
            m_sys.setActiveAccount(m_accPickerCursor);
            m_cfg.defaultUserUidHex = accs[m_accPickerCursor].uidHex;
            m_cfg.save();
            m_accPickerOpen = false;
            m_audio.play(SoundId::Select);
            showToast("Active Switch Profile: " + accs[m_accPickerCursor].nickname, 2.4f);
        }
    }
}

void CocoonApp::renderAccountPickerModal(nxui::Renderer& ren) {
    const auto& pal = m_theme.palette();
    const auto& accs = m_sys.accounts();
    const int n = std::min(8, static_cast<int>(accs.size()));

    ren.drawRect({0.f, 0.f, kScreenW, kScreenH}, nxui::Color(0.f, 0.f, 0.f, 0.68f));

    const float cardW = std::clamp(n * 184.f + 96.f, 540.f, kScreenW - 140.f);
    const nxui::Rect card{(kScreenW - cardW) * 0.5f, 192.f, cardW, 336.f};
    draw::drawShadow(ren, card, 28.f, 0.40f);
    ren.drawRoundedRect(card, pal.cardBg, 28.f);
    ren.drawRoundedRectOutline(card, pal.accentMint, 28.f, 1.8f);

    std::string hdr = m_accPickerEntry
        ? ("Select a User  •  " + LibraryManager::displayTitle(*m_accPickerEntry, m_cfg))
        : "Switch Active Nintendo Switch Profile";
    ren.drawText(draw::ellipsize(hdr, m_fonts.heading, card.width - 56.f),
                 {card.x + 28.f, card.y + 24.f}, &m_fonts.heading, pal.textPrimary);

    if (!m_accPickerEntry) {
        std::string modeNote = m_cfg.defaultUserUidHex.empty()
            ? "Launch Mode: Ask Every Time"
            : ("Default Launch Profile: " + m_sys.profileName());
        ren.drawText(modeNote, {card.x + 28.f, card.y + 54.f}, &m_fonts.micro, pal.textSecondary);
    }

    const float gap = 18.f;
    const float slotW = std::min(164.f, (card.width - 56.f - gap * std::max(0, n - 1)) / std::max(1, n));
    const float rowW = n * slotW + std::max(0, n - 1) * gap;
    float x = card.center().x - rowW * 0.5f;
    const float y = card.y + 84.f;
    const float h = 188.f;

    for (auto& r : m_accPickerRects) r = {};
    for (int i = 0; i < n; ++i) {
        const nxui::Rect r{x, y, slotW, h};
        m_accPickerRects[i] = r;
        const bool foc = (i == m_accPickerCursor);
        const bool isActive = (i == m_sys.activeAccountIndex());

        ren.drawRoundedRect(r, foc ? pal.accentMint.withAlpha(0.18f) : pal.cardSubtle, 22.f);
        ren.drawRoundedRectOutline(r, foc ? pal.accentMint : (isActive ? pal.accentMint.withAlpha(0.45f) : pal.cardDivider),
                                   22.f, foc ? 2.6f : 1.2f);

        const float avSz = 92.f;
        const nxui::Rect avR{r.center().x - avSz * 0.5f, r.y + 20.f, avSz, avSz};
        if (accs[i].avatar && accs[i].avatar->valid()) {
            draw::drawTextureCoverRounded(ren, accs[i].avatar.get(), avR, avSz * 0.5f);
        } else {
            ren.drawCircle(avR.center(), avSz * 0.5f, pal.accentMint.withAlpha(0.35f));
            draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kPerson, avR.center(), nxui::Color::white(), 42.f);
        }
        ren.drawRoundedRectOutline(avR, foc ? pal.accentMint : pal.surfacePillBorder, avSz * 0.5f, foc ? 3.f : 1.5f);

        if (isActive) {
            const nxui::Rect bdg{r.center().x - 32.f, avR.bottom() - 10.f, 64.f, 18.f};
            ren.drawRoundedRect(bdg, pal.accentMint, 9.f);
            nxui::Vec2 bsz = m_fonts.micro.measure("ACTIVE");
            ren.drawText("ACTIVE", {bdg.center().x - bsz.x * 0.5f, bdg.center().y - bsz.y * 0.5f},
                         &m_fonts.micro, nxui::Color::white());
        }

        std::string nm = draw::ellipsize(accs[i].nickname, m_fonts.body, r.width - 18.f);
        nxui::Vec2 nsz = m_fonts.body.measure(nm);
        ren.drawText(nm, {r.center().x - nsz.x * 0.5f, avR.bottom() + 20.f},
                     &m_fonts.body, foc ? pal.accentMint : pal.textPrimary);

        x += slotW + gap;
    }

    const std::string hint = m_accPickerEntry
        ? "A / Tap: Launch Software   •   B: Cancel"
        : (DaemonBridge::isQLaunchBuild()
            ? "A / Tap: Set Active Profile   •   X: Ask Every Launch   •   Y: User Page   •   B: Close"
            : "A / Tap: Set Active Profile   •   X: Ask Every Launch   •   B: Close");
    ren.drawText(draw::ellipsize(hint, m_fonts.micro, card.width - 52.f),
                 {card.x + 28.f, card.bottom() - 30.f}, &m_fonts.micro, pal.textMuted);
}

// ═════════════════════════════════════════════════════════════════════════════
// 4. INTERACTIVE STEAMGRIDDB ARTWORK PICKER MODAL (HEROES & LOGOS)
// ═════════════════════════════════════════════════════════════════════════════

void CocoonApp::openArtPickerModal(const std::string& key, uint64_t titleId,
                                   const std::string& title, bool isLogo) {
    m_artPickerOpen = true;
    m_artPickerIsLogo = isLogo;
    m_artPickerCursor = 0;
    m_artPickerKey = key;
    m_artPickerTitleId = titleId;
    m_artPickerTitle = title;
    m_sgdb.startCandidateSearch(title, isLogo);
    m_audio.play(SoundId::OpenModal);
}

void CocoonApp::handleArtPickerInput(const NavDirs& nav) {
    auto& in = app().input();

    if (in.isDown(nxui::Button::B)) {
        m_artPickerOpen = false;
        m_audio.play(SoundId::Back);
        return;
    }

    auto cands = m_sgdb.candidateResults();
    const int n = std::min(12, static_cast<int>(cands.size()));
    if (n == 0) return;

    m_artPickerCursor = std::clamp(m_artPickerCursor, 0, n - 1);
    constexpr int kCols = 3;
    if (nav.left  && m_artPickerCursor > 0)          { --m_artPickerCursor; m_audio.play(SoundId::Move); return; }
    if (nav.right && m_artPickerCursor + 1 < n)      { ++m_artPickerCursor; m_audio.play(SoundId::Move); return; }
    if (nav.up    && m_artPickerCursor - kCols >= 0) { m_artPickerCursor -= kCols; m_audio.play(SoundId::Move); return; }
    if (nav.down  && m_artPickerCursor + kCols < n)  { m_artPickerCursor += kCols; m_audio.play(SoundId::Move); return; }

    bool touchAct = false;
    if (in.touchUp() && in.touchDuration() < 0.35f) {
        const float tx = in.touchX(), ty = in.touchY();
        for (int i = 0; i < n; ++i) {
            if (m_artPickerRects[i].width > 0.f && m_artPickerRects[i].contains(tx, ty)) {
                m_artPickerCursor = i;
                touchAct = true;
                break;
            }
        }
    }

    if ((in.isDown(nxui::Button::A) || touchAct) && !m_sgdb.isApplyingCandidate()) {
        const auto& picked = cands[m_artPickerCursor];
        m_sgdb.applyCandidateAsync(m_artPickerKey, m_artPickerTitleId, m_artPickerTitle,
                                   picked.url, m_artPickerIsLogo);
        m_lastArtKey.clear();
        m_artPickerOpen = false;
        showToast(m_artPickerIsLogo ? "Applying new Logo from SteamGridDB..."
                                    : "Applying new Hero from SteamGridDB...", 2.4f);
        m_audio.play(SoundId::Select);
    }
}

void CocoonApp::renderArtPickerModal(nxui::Renderer& ren) {
    const auto& pal = m_theme.palette();
    ren.drawRect({0.f, 0.f, kScreenW, kScreenH}, nxui::Color(0.f, 0.f, 0.f, 0.72f));

    const nxui::Rect card{70.f, 44.f, kScreenW - 140.f, kScreenH - 88.f};
    draw::drawShadow(ren, card, 28.f, 0.42f);
    ren.drawRoundedRect(card, pal.cardBg, 28.f);
    ren.drawRoundedRectOutline(card, pal.accentMint, 28.f, 1.8f);

    std::string hdr = (m_artPickerIsLogo ? "Pick Alternate Logo  •  " : "Pick Alternate Hero  •  ") + m_artPickerTitle;
    ren.drawText(draw::ellipsize(hdr, m_fonts.heading, card.width - 60.f),
                 {card.x + 28.f, card.y + 22.f}, &m_fonts.heading, pal.accentMint);

    std::string st = m_sgdb.candidateStatus();
    if (!st.empty()) {
        ren.drawText(st, {card.x + 28.f, card.y + 54.f}, &m_fonts.small, pal.textSecondary);
    }
    ren.drawRect({card.x + 24.f, card.y + 82.f, card.width - 48.f, 1.f}, pal.cardDivider);

    auto cands = m_sgdb.candidateResults();
    const int n = std::min(12, static_cast<int>(cands.size()));
    for (auto& r : m_artPickerRects) r = {};

    if (n == 0) {
        std::string msg = m_sgdb.candidateSearchLoading()
            ? "Searching SteamGridDB..."
            : (st.empty() ? "No artwork found on SteamGridDB" : st);
        nxui::Vec2 msz = m_fonts.body.measure(msg);
        ren.drawText(msg, {card.center().x - msz.x * 0.5f, card.center().y - 10.f},
                     &m_fonts.body, pal.textSecondary);
    } else {
        constexpr int kCols = 3;
        constexpr int kVisRows = 2;
        const int curRow = m_artPickerCursor / kCols;
        const int startRow = std::max(0, curRow - 1);
        const float pad = 28.f, gapX = 18.f, gapY = 18.f;
        const float cellW = (card.width - pad * 2.f - gapX * (kCols - 1)) / kCols;
        const float cellH = (card.height - 144.f - gapY) / kVisRows;

        for (int r = 0; r < kVisRows; ++r) {
            for (int c = 0; c < kCols; ++c) {
                int idx = (startRow + r) * kCols + c;
                if (idx >= n) break;
                const nxui::Rect rr{card.x + pad + c * (cellW + gapX),
                                    card.y + 98.f + r * (cellH + gapY), cellW, cellH};
                m_artPickerRects[idx] = rr;
                const bool foc = (idx == m_artPickerCursor);

                ren.drawRoundedRect(rr, pal.isDark ? nxui::Color(0x161922FFu) : nxui::Color(0xE8ECF4FFu), 16.f);
                const std::string& thumb = !cands[idx].thumbUrl.empty() ? cands[idx].thumbUrl : cands[idx].url;
                if (const auto* tex = m_social.getAvatarTexture(thumb, 280)) {
                    if (m_artPickerIsLogo) {
                        draw::drawTextureContain(ren, tex, rr.shrunk(14.f), false);
                    } else {
                        draw::drawTextureCoverRounded(ren, tex, rr.shrunk(3.f), 13.f);
                    }
                } else {
                    draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kHeroView, rr.center(), pal.textMuted, 32.f);
                }

                // Bottom caption strip
                char dimBuf[48]{};
                std::snprintf(dimBuf, sizeof(dimBuf), "%dx%d  %s", cands[idx].width, cands[idx].height,
                              cands[idx].style.c_str());
                const nxui::Rect cap{rr.x + 8.f, rr.bottom() - 28.f, rr.width - 16.f, 22.f};
                ren.drawRoundedRect(cap, nxui::Color(0x12151ED0u), 11.f);
                ren.drawText(draw::ellipsize(dimBuf, m_fonts.micro, cap.width - 16.f),
                             {cap.x + 8.f, cap.y + 4.f}, &m_fonts.micro, nxui::Color::white());

                if (foc) {
                    draw::drawMintGlowRing(ren, rr, 16.f, m_time, pal);
                } else {
                    ren.drawRoundedRectOutline(rr, pal.cardDivider, 16.f, 1.f);
                }
            }
        }
    }

    ren.drawText("D-Pad / Stick: Browse   •   A / Tap: Download & Apply   •   B: Cancel",
                 {card.x + 28.f, card.bottom() - 30.f}, &m_fonts.micro, pal.textMuted);
}

// ═════════════════════════════════════════════════════════════════════════════
// 5. LIVE HERO CROP / PAN / ZOOM / DIM EDITOR MODAL
// ═════════════════════════════════════════════════════════════════════════════

void CocoonApp::openHeroCropEditor(const std::string& key, const std::string& title) {
    m_heroCropOpen = true;
    m_heroCropKey = key;
    m_heroCropTitle = title;
    auto it = m_cfg.heroCrops.find(key);
    m_heroCropDraft = (it != m_cfg.heroCrops.end()) ? it->second : HeroCrop{};
    m_audio.play(SoundId::OpenModal);
}

void CocoonApp::handleHeroCropInput(const NavDirs& nav, float dt) {
    auto& in = app().input();

    if (in.isDown(nxui::Button::B)) {
        m_heroCropOpen = false;
        m_audio.play(SoundId::Back);
        return;
    }
    if (in.isDown(nxui::Button::Y)) {
        m_heroCropDraft = HeroCrop{};
        m_audio.play(SoundId::Select);
        showToast("Reset Hero Crop to Default", 1.6f);
        return;
    }
    if (in.isDown(nxui::Button::A)) {
        const bool isDefault = (std::abs(m_heroCropDraft.panX) < 0.005f &&
                                std::abs(m_heroCropDraft.panY) < 0.005f &&
                                std::abs(m_heroCropDraft.zoom - 1.0f) < 0.005f &&
                                std::abs(m_heroCropDraft.dim) < 0.005f);
        if (isDefault) m_cfg.heroCrops.erase(m_heroCropKey);
        else m_cfg.heroCrops[m_heroCropKey] = m_heroCropDraft;
        m_cfg.save();
        m_heroCropOpen = false;
        showToast("Saved Hero Crop for " + m_heroCropTitle, 2.0f);
        m_audio.play(SoundId::Select);
        return;
    }

    // Smooth analog stick or stepped D-pad pan
    float sx = in.leftStickX(), sy = in.leftStickY();
    if (std::abs(sx) > 0.12f) m_heroCropDraft.panX = std::clamp(m_heroCropDraft.panX + sx * dt * 0.45f, -0.4f, 0.4f);
    if (std::abs(sy) > 0.12f) m_heroCropDraft.panY = std::clamp(m_heroCropDraft.panY - sy * dt * 0.45f, -0.4f, 0.4f);
    if (nav.left)  m_heroCropDraft.panX = std::clamp(m_heroCropDraft.panX - 0.04f, -0.4f, 0.4f);
    if (nav.right) m_heroCropDraft.panX = std::clamp(m_heroCropDraft.panX + 0.04f, -0.4f, 0.4f);
    if (nav.up)    m_heroCropDraft.panY = std::clamp(m_heroCropDraft.panY - 0.04f, -0.4f, 0.4f);
    if (nav.down)  m_heroCropDraft.panY = std::clamp(m_heroCropDraft.panY + 0.04f, -0.4f, 0.4f);

    if (in.isHeld(nxui::Button::ZL)) m_heroCropDraft.zoom = std::clamp(m_heroCropDraft.zoom - dt * 0.55f, 1.0f, 1.8f);
    if (in.isHeld(nxui::Button::ZR)) m_heroCropDraft.zoom = std::clamp(m_heroCropDraft.zoom + dt * 0.55f, 1.0f, 1.8f);
    if (in.isHeld(nxui::Button::L))  m_heroCropDraft.dim  = std::clamp(m_heroCropDraft.dim  - dt * 0.40f, 0.0f, 0.6f);
    if (in.isHeld(nxui::Button::R))  m_heroCropDraft.dim  = std::clamp(m_heroCropDraft.dim  + dt * 0.40f, 0.0f, 0.6f);
}

void CocoonApp::renderHeroCropModal(nxui::Renderer& ren) {
    const auto& pal = m_theme.palette();
    ren.drawRect({0.f, 0.f, kScreenW, kScreenH}, nxui::Color(0.f, 0.f, 0.f, 0.78f));

    const nxui::Rect card{70.f, 44.f, kScreenW - 140.f, kScreenH - 88.f};
    draw::drawShadow(ren, card, 28.f, 0.45f);
    ren.drawRoundedRect(card, pal.cardBg, 28.f);
    ren.drawRoundedRectOutline(card, pal.accentMint, 28.f, 2.0f);

    ren.drawText("Hero Crop, Zoom & Dim  •  " + draw::ellipsize(m_heroCropTitle, m_fonts.heading, 620.f),
                 {card.x + 28.f, card.y + 22.f}, &m_fonts.heading, pal.accentMint);

    // Live 16:7 Hero viewport matching Home HeroShelf aspect!
    const nxui::Rect preview{card.x + 28.f, card.y + 70.f, card.width - 56.f, 396.f};
    ren.drawRoundedRect(preview, nxui::Color(0x10131AFFu), 18.f);
    if (const auto* tex = m_sgdb.currentHero()) {
        draw::drawTextureCoverRoundedCropped(ren, tex, preview, 18.f, m_heroCropDraft);
    } else {
        nxui::Vec2 msz = m_fonts.body.measure("No Hero image loaded yet for this title");
        ren.drawText("No Hero image loaded yet for this title",
                     {preview.center().x - msz.x * 0.5f, preview.center().y - 10.f},
                     &m_fonts.body, pal.textMuted);
    }
    if (m_heroCropDraft.dim > 0.005f) {
        ren.drawRoundedRect(preview, nxui::Color(0.f, 0.f, 0.f, m_heroCropDraft.dim), 18.f);
    }
    ren.drawRoundedRectOutline(preview, pal.accentMint.withAlpha(0.7f), 18.f, 1.8f);

    char statBuf[128]{};
    std::snprintf(statBuf, sizeof(statBuf), "Pan: (%+.0f%%, %+.0f%%)     •     Zoom: %.2fx     •     Dim: %.0f%%",
                  m_heroCropDraft.panX * 100.f, m_heroCropDraft.panY * 100.f,
                  m_heroCropDraft.zoom, m_heroCropDraft.dim * 100.f);
    ren.drawText(statBuf, {card.x + 30.f, preview.bottom() + 22.f}, &m_fonts.heading, pal.textPrimary);

    ren.drawText("Stick / D-Pad: Pan   •   ZL / ZR: Zoom   •   L / R: Dim   •   Y: Reset   •   A: Save   •   B: Cancel",
                 {card.x + 30.f, card.bottom() - 34.f}, &m_fonts.small, pal.textSecondary);
}

// ═════════════════════════════════════════════════════════════════════════════
// 6. CUSTOM FOLDER ASSIGNMENT PICKER MODAL
// ═════════════════════════════════════════════════════════════════════════════

void CocoonApp::openFolderPickerForEntry(const std::string& key, const std::string& title) {
    m_folderPickerOpen = true;
    m_folderPickerCursor = 0;
    m_folderPickerScroll = 0;
    m_folderPickerKey = key;
    m_folderPickerTitle = title;
    m_audio.play(SoundId::OpenModal);
}

void CocoonApp::handleFolderPickerInput(const NavDirs& nav) {
    auto& in = app().input();
    if (in.isDown(nxui::Button::B)) {
        m_folderPickerOpen = false;
        m_audio.play(SoundId::Back);
        return;
    }

    const int nFolders = static_cast<int>(m_cfg.customFolders.size());
    const int totalRows = nFolders + 1; // Last row = "+ Create New Folder"
    constexpr int kVisibleRows = 9;
    m_folderPickerCursor = std::clamp(m_folderPickerCursor, 0, totalRows - 1);

    if (nav.up)   { m_folderPickerCursor = (m_folderPickerCursor + totalRows - 1) % totalRows; m_audio.play(SoundId::Move); return; }
    if (nav.down) { m_folderPickerCursor = (m_folderPickerCursor + 1) % totalRows;             m_audio.play(SoundId::Move); return; }

    // [X] deletes the highlighted custom folder
    if (in.isDown(nxui::Button::X) && m_folderPickerCursor < nFolders) {
        const int delIdx = m_folderPickerCursor;
        std::string fname = m_cfg.customFolders[delIdx].name;
        m_cfg.customFolders.erase(m_cfg.customFolders.begin() + delIdx);
        if (m_activeFolder.rfind("custom:", 0) == 0) {
            int curIdx = -1;
            try { curIdx = std::stoi(m_activeFolder.substr(7)); } catch (...) {}
            if (curIdx == delIdx) {
                m_activeFolder.clear();
                if (m_screen == ActiveScreen::GameDetails) m_screen = ActiveScreen::Home;
            } else if (curIdx > delIdx) {
                m_activeFolder = "custom:" + std::to_string(curIdx - 1);
            }
        }
        m_cfg.save();
        rebuildVisibleList(true);
        showToast("Deleted folder \"" + fname + "\"", 2.0f);
        m_audio.play(SoundId::Back);
        return;
    }

    bool touchAct = false;
    if (in.touchUp() && in.touchDuration() < 0.35f) {
        const float tx = in.touchX(), ty = in.touchY();
        for (int vis = 0; vis < kVisibleRows && (m_folderPickerScroll + vis) < totalRows; ++vis) {
            if (m_folderPickerRects[vis].width > 0.f && m_folderPickerRects[vis].contains(tx, ty)) {
                m_folderPickerCursor = m_folderPickerScroll + vis;
                touchAct = true;
                break;
            }
        }
    }

    if (!in.isDown(nxui::Button::A) && !touchAct) return;

    if (m_folderPickerCursor == nFolders) {
        // Create new folder & add this game right into it!
        std::string gkey = m_folderPickerKey;
        openKeyboard("New Custom Folder Name", [this, gkey](const std::string& name) {
            if (name.empty()) return;
            CustomFolder cf;
            cf.name = name;
            cf.keys.push_back(gkey);
            m_cfg.customFolders.push_back(std::move(cf));
            m_cfg.save();
            rebuildVisibleList(true);
            showToast("Created folder \"" + name + "\" & added title!", 2.2f);
        });
        return;
    }

    const int folderIdx = m_folderPickerCursor;
    auto& f = m_cfg.customFolders[folderIdx];
    auto it = std::find(f.keys.begin(), f.keys.end(), m_folderPickerKey);
    bool removedFromActiveFolder = false;
    if (it != f.keys.end()) {
        f.keys.erase(it);
        showToast("Removed from \"" + f.name + "\"", 1.8f);
        m_audio.play(SoundId::ToggleOff);
        if (m_activeFolder == ("custom:" + std::to_string(folderIdx))) {
            removedFromActiveFolder = true;
        }
    } else {
        f.keys.push_back(m_folderPickerKey);
        showToast("Added to \"" + f.name + "\"", 1.8f);
        m_audio.play(SoundId::ToggleOn);
    }
    m_cfg.save();
    if (removedFromActiveFolder && m_screen == ActiveScreen::GameDetails) {
        m_folderPickerOpen = false;
        m_screen = ActiveScreen::Home;
        m_cachedSoftInfoKey.clear();
        rebuildVisibleList(false);
    } else {
        rebuildVisibleList(true);
    }
}

void CocoonApp::renderFolderPickerModal(nxui::Renderer& ren) {
    const auto& pal = m_theme.palette();
    ren.drawRect({0.f, 0.f, kScreenW, kScreenH}, nxui::Color(0.f, 0.f, 0.f, 0.68f));

    const nxui::Rect card{320.f, 96.f, 640.f, 528.f};
    draw::drawShadow(ren, card, 28.f, 0.40f);
    ren.drawRoundedRect(card, pal.cardBg, 28.f);
    ren.drawRoundedRectOutline(card, pal.accentMint, 28.f, 1.8f);

    draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kMoveFolder,
                            {card.x + 38.f, card.y + 40.f}, pal.accentMint, 26.f);
    ren.drawText("Custom Folders", {card.x + 62.f, card.y + 22.f}, &m_fonts.heading, pal.textPrimary);
    ren.drawText(draw::ellipsize(m_folderPickerTitle, m_fonts.small, card.width - 88.f),
                 {card.x + 62.f, card.y + 49.f}, &m_fonts.small, pal.textSecondary);
    ren.drawRect({card.x + 24.f, card.y + 78.f, card.width - 48.f, 1.f}, pal.cardDivider);

    const int nFolders = static_cast<int>(m_cfg.customFolders.size());
    const int totalRows = nFolders + 1;
    constexpr int kVisibleRows = 9;
    m_folderPickerCursor = std::clamp(m_folderPickerCursor, 0, totalRows - 1);
    if (m_folderPickerCursor < m_folderPickerScroll) m_folderPickerScroll = m_folderPickerCursor;
    if (m_folderPickerCursor >= m_folderPickerScroll + kVisibleRows) m_folderPickerScroll = m_folderPickerCursor - kVisibleRows + 1;
    m_folderPickerScroll = std::clamp(m_folderPickerScroll, 0, std::max(0, totalRows - kVisibleRows));

    for (auto& r : m_folderPickerRects) r = {};

    float y = card.y + 90.f;
    constexpr float rowH = 44.f;
    for (int vis = 0; vis < kVisibleRows; ++vis) {
        const int i = m_folderPickerScroll + vis;
        if (i >= totalRows) break;
        const nxui::Rect rr{card.x + 24.f, y, card.width - 48.f, rowH - 6.f};
        m_folderPickerRects[vis] = rr;
        const bool foc = (i == m_folderPickerCursor);
        const bool isNew = (i == nFolders);

        bool member = false;
        if (!isNew) {
            const auto& keys = m_cfg.customFolders[i].keys;
            member = std::find(keys.begin(), keys.end(), m_folderPickerKey) != keys.end();
        }

        ren.drawRoundedRect(rr, foc ? pal.accentMint.withAlpha(0.20f) : pal.cardSubtle, 14.f);
        if (foc) ren.drawRoundedRectOutline(rr, pal.accentMint, 14.f, 2.0f);

        draw::drawGlyphCentered(ren, m_fonts.icons,
                                isNew ? draw::icon::kAdd : (member ? draw::icon::kCheckCircle : draw::icon::kFolder),
                                {rr.x + 22.f, rr.center().y},
                                (isNew || member || foc) ? pal.accentMint : pal.textMuted, 20.f);

        std::string lbl = isNew ? "Create New Folder..." : m_cfg.customFolders[i].name;
        ren.drawText(draw::ellipsize(lbl, m_fonts.body, rr.width - 130.f),
                     {rr.x + 44.f, rr.center().y - 9.f}, &m_fonts.body, pal.textPrimary);

        if (!isNew) {
            std::string cnt = std::to_string(m_cfg.customFolders[i].keys.size()) + " items";
            nxui::Vec2 csz = m_fonts.micro.measure(cnt);
            ren.drawText(cnt, {rr.right() - csz.x - 16.f, rr.center().y - csz.y * 0.5f},
                         &m_fonts.micro, member ? pal.accentMint : pal.textMuted);
        }
        y += rowH;
    }

    if (totalRows > kVisibleRows) {
        std::string sc = std::to_string(m_folderPickerCursor + 1) + " / " + std::to_string(totalRows);
        nxui::Vec2 scsz = m_fonts.micro.measure(sc);
        ren.drawText(sc, {card.right() - scsz.x - 26.f, card.bottom() - 30.f}, &m_fonts.micro, pal.textMuted);
    }

    ren.drawText("A / Tap: Toggle Membership   •   X: Delete Folder   •   B: Done",
                 {card.x + 26.f, card.bottom() - 30.f}, &m_fonts.micro, pal.textMuted);
}

} // namespace cocoon
