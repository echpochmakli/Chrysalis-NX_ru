#include "core/RussianText.hpp"
#include "ui/ChrysalisApp.hpp"
#include "third_party/qrcodegen.hpp"
#include <nxui/Application.hpp>
#include <nxui/core/Input.hpp>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>

namespace chrysalis {

namespace {
constexpr float kScreenW = 1280.f;
constexpr float kScreenH = 720.f;

std::string fmtMs(uint32_t ms) {
    uint32_t s = ms / 1000u;
    char buf[16]{};
    std::snprintf(buf, sizeof(buf), "%u:%02u", s / 60u, s % 60u);
    return buf;
}

const char* repeatShortLabel(YtRepeatMode m) {
    switch (m) {
        case YtRepeatMode::One: return "Повт.: 1";
        case YtRepeatMode::All: return "Повт.: все";
        default:                return "Без повт.";
    }
}

const char* repeatToastLabel(YtRepeatMode m) {
    switch (m) {
        case YtRepeatMode::One: return "Повтор трека";
        case YtRepeatMode::All: return "Повтор очереди";
        default:                return "Без повтора";
    }
}

const char* searchFilterLabel(int f) {
    switch (f) {
        case 1: return "Треки";
        case 2: return "Плейлисты";
        default: return "Все";
    }
}

switube::YtSearchFilter toYtSearchFilter(int f) {
    switch (f) {
        case 1: return switube::YtSearchFilter::Songs;
        case 2: return switube::YtSearchFilter::Playlists;
        default: return switube::YtSearchFilter::All;
    }
}

// Localize the default label from older saves without renaming user playlists.
std::string playlistLabel(const YtSavedPlaylist& pl) {
    if ((pl.id == "liked" || pl.browseId == "VLLM") && pl.name == "Liked Songs")
        return "Понравившиеся";
    return pl.name;
}

bool playlistHasTrack(const YtSavedPlaylist& pl, const std::string& trackId) {
    if (trackId.empty()) return false;
    for (const auto& t : pl.tracks) {
        if (t.id == trackId) return true;
    }
    return false;
}
} // namespace

void ChrysalisApp::switchMusicService(int service) {
    const int target = std::clamp(service, 0, 1);
    if (target == m_musicService) return;
    if (m_musicService == 1 && m_spotifySnap.loginState == SpotifyLoginState::Waiting) {
        m_spotify.cancelQrLogin();
    }
    m_musicService = target;
    m_cfg.musicService = target;
    m_cfg.save();
    m_playlistPickerOpen = false;
    if (m_musicService == 0) {
        if (!m_musicFeedLoaded) {
            m_musicFeedLoaded = true;
            m_ytMusic.requestHomeFeed();
        }
        showToast("Выбран YouTube Music", 1.5f);
    } else {
        m_spotify.initialize();
        m_spotify.setWatching(true);
        m_lastSpotifyWatching = 1;
        m_spotify.refreshSnapshot(m_spotifySnap, m_spotifySnapRev);
        if (!m_spotifySnap.signedIn) {
            m_spotifyTab = 4;
            m_spotifyCursor = 0;
        }
        showToast("Выбран Spotify Connect", 1.5f);
    }
    m_audio.play(SoundId::Tab);
    triggerHapticTick(0.05f, 10);
    app().requestRedraw();
}

void ChrysalisApp::drawMusicServiceSwitcher(nxui::Renderer& ren, const nxui::Rect& leftCard) {
    const auto& pal = m_theme.palette();
    const nxui::Rect wrap{leftCard.x + 18.f, leftCard.y + 18.f, 248.f, 34.f};
    ren.drawRoundedRect(wrap, pal.isDark ? nxui::Color(0x13171FFFu) : pal.cardSubtle, 17.f);
    ren.drawRoundedRectOutline(wrap, pal.cardDivider, 17.f, 1.0f);

    draw::drawButtonChip(ren, wrap.x + 14.f, wrap.center().y, "L", pal, m_fonts);

    const nxui::Rect ytRect{wrap.x + 34.f, wrap.y + 3.f, 104.f, wrap.height - 6.f};
    const nxui::Rect spRect{wrap.x + 141.f, wrap.y + 3.f, 104.f, wrap.height - 6.f};
    m_musicServicePillRects[0] = ytRect;
    m_musicServicePillRects[1] = spRect;

    const bool ytAct = (m_musicService == 0);
    const nxui::Color ytCol(0xFF4258FFu);
    const nxui::Color spCol(0x1ED760FFu);

    if (ytAct) {
        ren.drawRoundedRect(ytRect, ytCol, 14.f);
    } else {
        ren.drawRoundedRect(spRect, spCol, 14.f);
    }

    const nxui::Vec2 ysz = m_fonts.small.measure("YT Music");
    ren.drawText("YT Music",
                 {ytRect.center().x - ysz.x * 0.5f, ytRect.center().y - ysz.y * 0.5f - 0.5f},
                 &m_fonts.small, ytAct ? nxui::Color::white() : pal.textSecondary);

    const nxui::Vec2 ssz = m_fonts.small.measure("Spotify");
    ren.drawText("Spotify",
                 {spRect.center().x - ssz.x * 0.5f, spRect.center().y - ssz.y * 0.5f - 0.5f},
                 &m_fonts.small, ytAct ? pal.textSecondary : nxui::Color(0x07130BFFu));
}

void ChrysalisApp::openMusicOverlay(int forcedService) {
    m_audioStartTriggered = true;
    m_audio.ensureReadyNow();
    m_audio.setMediaVolume(m_cfg.mediaVolume);
    m_musicOpen = true;
    m_musicService = (forcedService >= 0) ? std::clamp(forcedService, 0, 1)
                                          : std::clamp(m_cfg.musicService, 0, 1);
    m_musicTab = 0;
    m_musicOpenPlaylist = -1;
    m_musicSpeedDialFocused = false;
    m_playlistPickerOpen = false;
    m_musicVolDragging = false;
    m_spotifyStickVolAccum = 0.f;
    if (m_musicService == 0) {
        if (!m_musicFeedLoaded) {
            m_musicFeedLoaded = true;
            m_ytMusic.requestHomeFeed();
        }
        m_ytMusic.refreshSnapshot(m_musicSnapCache, m_musicSnapRev);
        const auto& snap = m_musicSnapCache;
        if (!m_musicAccountAutoSynced && snap.account.signedIn) {
            m_musicAccountAutoSynced = true;
            m_ytMusic.requestAutoSyncAccount();
        }
    } else {
        m_spotify.initialize();
        m_spotify.setWatching(true);
        m_lastSpotifyWatching = 1;
        m_spotify.refreshSnapshot(m_spotifySnap, m_spotifySnapRev);
        if (!m_spotifySnap.signedIn) {
            m_spotifyTab = 4;
            m_spotifyCursor = 0;
        }
    }
    m_audio.play(SoundId::OpenModal);
    triggerHapticTick(0.06f, 12);
}

void ChrysalisApp::handleMusicInput(const NavDirs& nav, float dt) {
    if (m_musicService == 1) {
        handleSpotifyInput(nav, dt);
        return;
    }
    auto& in = app().input();
    m_ytMusic.refreshSnapshot(m_musicSnapCache, m_musicSnapRev);
    const auto& snap = m_musicSnapCache;

    // Right-Stick horizontal smoothly adjusts YouTube Music / Media volume (decoupled from HOME BGM!)
    if (!m_playlistPickerOpen) {
        const float rx = in.rightStickX();
        if (std::abs(rx) > 0.35f) {
            const float prevVol = m_cfg.mediaVolume;
            m_cfg.mediaVolume = std::clamp(m_cfg.mediaVolume + rx * dt * 0.65f, 0.f, 1.f);
            if (std::abs(m_cfg.mediaVolume - prevVol) > 0.001f) {
                m_audio.setMediaVolume(m_cfg.mediaVolume);
                m_videoPlayer.setVolume(m_cfg.mediaVolume);
            }
        } else if (in.isTouching() && m_musicVolBarRect.width > 20.f) {
            const float tx = in.touchX(), ty = in.touchY();
            if (m_musicVolDragging ||
                (tx >= m_musicVolBarRect.x - 8.f && tx <= m_musicVolBarRect.right() + 8.f &&
                 ty >= m_musicVolBarRect.y - 10.f && ty <= m_musicVolBarRect.bottom() + 10.f)) {
                m_musicVolDragging = true;
                // Account for the right % badge width (~56px) inside drawSliderBar
                const float trackX = m_musicVolBarRect.x + 9.f;
                const float trackW = std::max(24.f, m_musicVolBarRect.width - 74.f);
                const float nv = std::clamp((tx - trackX) / trackW, 0.f, 1.f);
                if (std::abs(nv - m_cfg.mediaVolume) > 0.004f) {
                    m_cfg.mediaVolume = nv;
                    m_audio.setMediaVolume(m_cfg.mediaVolume);
                    m_videoPlayer.setVolume(m_cfg.mediaVolume);
                }
            }
        } else if (m_musicVolDragging && !in.isTouching()) {
            // V1-L12: Persist media volume at end of any touch drag regardless of duration
            m_musicVolDragging = false;
            m_cfg.save();
        }
    }

    // ── Save-to-Playlist Picker Modal (takes priority while open!) ───────────
    if (m_playlistPickerOpen) {
        const int totalOpts = 1 + static_cast<int>(snap.playlists.size());
        m_playlistPickerCursor = std::clamp(m_playlistPickerCursor, 0, std::max(0, totalOpts - 1));

        if (in.isDown(nxui::Button::B)) {
            m_playlistPickerOpen = false;
            m_audio.play(SoundId::Back);
            return;
        }
        if (nav.up && m_playlistPickerCursor > 0) {
            --m_playlistPickerCursor;
            m_audio.play(SoundId::Move);
            return;
        }
        if (nav.down && m_playlistPickerCursor + 1 < totalOpts) {
            ++m_playlistPickerCursor;
            m_audio.play(SoundId::Move);
            return;
        }

        auto pickIndex = [&](int opt) {
            if (opt == 0) {
                switube::YtTrack trackCopy = m_playlistPickerTrack;
                m_playlistPickerOpen = false;
                openKeyboard("Название плейлиста...", [this, trackCopy](const std::string& name) {
                    int idx = m_ytMusic.createPlaylist(name);
                    if (idx >= 0) {
                        if (!trackCopy.id.empty()) {
                            m_ytMusic.addTrackToPlaylist(idx, trackCopy);
                            showToast("Создан плейлист \"" + name + "\", добавлено: " + trackCopy.title, 2.4f);
                        } else {
                            showToast("Создан плейлист \"" + name + "\"", 2.0f);
                        }
                    }
                });
            } else {
                int plIdx = opt - 1;
                if (plIdx >= 0 && plIdx < static_cast<int>(snap.playlists.size())) {
                    const std::string plName = playlistLabel(snap.playlists[plIdx]);
                    bool added = m_ytMusic.addTrackToPlaylist(plIdx, m_playlistPickerTrack);
                    m_playlistPickerOpen = false;
                    showToast(added ? ("Сохранено в \"" + plName + "\"")
                                    : ("Уже в \"" + plName + "\""), 2.0f);
                    m_audio.play(SoundId::Select);
                }
            }
        };

        if (in.isDown(nxui::Button::A)) {
            pickIndex(m_playlistPickerCursor);
            return;
        }
        if (in.touchUp() && in.touchDuration() < 0.35f) {
            const float tx = in.touchX(), ty = in.touchY();
            const nxui::Rect card{340.f, 120.f, 600.f, 480.f};
            if (!card.contains(tx, ty)) {
                m_playlistPickerOpen = false;
                m_audio.play(SoundId::Back);
                return;
            }
            const float listTop = card.y + 100.f;
            constexpr float rowH = 54.f;
            const int maxVis = 6;
            const int startIdx = std::clamp(m_playlistPickerCursor - maxVis + 2, 0,
                                            std::max(0, totalOpts - maxVis));
            if (ty >= listTop && ty <= listTop + maxVis * rowH) {
                int vis = static_cast<int>((ty - listTop) / rowH);
                int idx = startIdx + vis;
                if (idx >= 0 && idx < totalOpts) {
                    pickIndex(idx);
                    return;
                }
            }
        }
        return;
    }

    auto openPickerForTrack = [&](const switube::YtTrack& tr) {
        if (tr.id.size() != 11 || tr.isPlaylist || tr.isArtist) return;
        m_playlistPickerTrack = tr;
        m_playlistPickerCacheRev = ~0ULL;
        m_playlistPickerCursor = snap.playlists.empty() ? 0 : 1; // Default focus to "Liked Songs" / 1st playlist
        m_playlistPickerOpen = true;
        m_audio.play(SoundId::OpenModal);
    };

    auto openCreatePlaylistPrompt = [&]() {
        openKeyboard("Название плейлиста...", [this](const std::string& name) {
            int idx = m_ytMusic.createPlaylist(name);
            if (idx >= 0) {
                showToast("Создан плейлист \"" + name + "\"", 2.0f);
            }
        });
    };

    auto openSaveQueuePrompt = [&]() {
        if (snap.queue.empty()) {
            showToast("Очередь пуста. Включите музыку", 2.0f);
            return;
        }
        openKeyboard("Сохранить очередь как плейлист...", [this](const std::string& name) {
            auto cur = m_ytMusic.snapshot();
            int idx = m_ytMusic.saveTracksAsPlaylist(name, cur.queue);
            if (idx >= 0) {
                showToast("Очередь (" + std::to_string(cur.queue.size()) + " тр.) сохранена как \"" + name + "\"", 2.4f);
            }
        });
    };

    if (in.isDown(nxui::Button::B)) {
        if (m_musicTab == 4 && snap.account.oauthPolling) {
            m_ytMusic.cancelOAuthQrLogin();
            showToast("Вход в Google по QR-коду отменён", 1.8f);
            m_audio.play(SoundId::Back);
        } else if (m_musicTab == 3 && m_musicOpenPlaylist >= 0) {
            m_musicOpenPlaylist = -1;
            m_musicCursor = 0;
            m_audio.play(SoundId::Back);
        } else {
            m_musicOpen = false;
            m_cfg.save();
            m_audio.play(SoundId::Back);
        }
        return;
    }

    // [Y] Search YouTube Music using our native Chrysalis On-Screen Keyboard!
    if (in.isDown(nxui::Button::Y)) {
        std::string prompt = std::string("Поиск в YouTube Music (") + searchFilterLabel(m_musicSearchFilter) + ")...";
        openKeyboard(prompt, [this](const std::string& q) {
            m_musicTab = 0;
            m_musicCursor = 0;
            m_ytMusic.requestSearch(q, toYtSearchFilter(m_musicSearchFilter));
            showToast("Поиск в YouTube Music: " + q, 2.0f);
        });
        return;
    }

    // Playback transport controls
    if (in.isDown(nxui::Button::X)) {
        m_ytMusic.togglePause();
        m_audio.play(SoundId::Select);
        return;
    }
    if (in.isDown(nxui::Button::ZL)) {
        m_ytMusic.prev();
        m_audio.play(SoundId::Tab);
        return;
    }
    if (in.isDown(nxui::Button::ZR)) {
        m_ytMusic.next();
        m_audio.play(SoundId::Tab);
        return;
    }
    // [L3] Cycle Repeat Mode (Off -> 1 Song -> Queue)
    if (in.isDown(nxui::Button::LStick)) {
        YtRepeatMode m = m_ytMusic.cycleRepeatMode();
        showToast(std::string("YouTube Music ") + repeatToastLabel(m), 1.8f);
        m_audio.play(m == YtRepeatMode::Off ? SoundId::ToggleOff : SoundId::ToggleOn);
        return;
    }
    if (in.isDown(nxui::Button::Minus)) {
        m_ytMusic.stop();
        m_audio.setExternalMusicActive(false);
        showToast("YouTube Music остановлен. Снова играет музыка HOME", 2.0f);
        m_audio.play(SoundId::Back);
        return;
    }
    if (in.isDown(nxui::Button::R)) {
        // On Up Next tab, R removes the highlighted song from the queue!
        if (m_musicTab == 1 && !snap.queue.empty()) {
            int rmIdx = std::clamp(m_musicCursor, 0, static_cast<int>(snap.queue.size()) - 1);
            std::string rmTitle = snap.queue[rmIdx].title;
            if (m_ytMusic.removeFromQueue(rmIdx)) {
                m_musicCursor = std::max(0, std::min(m_musicCursor, static_cast<int>(snap.queue.size()) - 2));
                showToast("Удалено из очереди: " + rmTitle, 1.8f);
                m_audio.play(SoundId::Back);
            }
            return;
        }
        // If viewing a saved YouTube playlist with browseId, R refreshes it from YouTube!
        if (m_musicTab == 3 && m_musicOpenPlaylist >= 0 &&
            m_musicOpenPlaylist < static_cast<int>(snap.playlists.size()) &&
            !snap.playlists[m_musicOpenPlaylist].browseId.empty()) {
            const auto& pl = snap.playlists[m_musicOpenPlaylist];
            m_ytMusic.saveRemotePlaylist(pl.browseId, pl.name, pl.coverUrl);
            showToast("Синхронизация плейлиста \"" + playlistLabel(pl) + "\" с YouTube...", 2.2f);
            m_audio.play(SoundId::Select);
            return;
        }
        m_musicTab = 0;
        m_musicCursor = 0;
        m_ytMusic.requestHomeFeed();
        m_audio.play(SoundId::Tab);
        return;
    }
    const bool loadingBrowse = (m_musicTab == 0 && snap.loadingFeed);
    const bool speedDialShown = (!loadingBrowse && m_musicTab == 0 && snap.browsePlaylistId.empty() &&
                                 snap.browseTitle.rfind("Search:", 0) != 0 &&
                                 !snap.speedDial.empty());
    if (!speedDialShown) m_musicSpeedDialFocused = false;

    if (in.isDown(nxui::Button::L)) {
        switchMusicService(1);
        return;
    }
    // When focused on Speed Dial strip at top of Home Feed, Left/Right/A/Down/Up/R3/+ stay on Speed Dial!
    if (m_musicSpeedDialFocused && speedDialShown) {
        const int sdCount = std::min(5, static_cast<int>(snap.speedDial.size()));
        m_musicSpeedDialCursor = std::clamp(m_musicSpeedDialCursor, 0, std::max(0, sdCount - 1));
        if (nav.left) {
            if (m_musicSpeedDialCursor > 0) {
                --m_musicSpeedDialCursor;
                m_audio.play(SoundId::Move);
            } else {
                m_musicTab = (m_musicTab + 4) % 5;
                m_musicCursor = 0;
                m_musicSpeedDialFocused = false;
                m_audio.play(SoundId::Tab);
            }
            return;
        }
        if (nav.right) {
            if (m_musicSpeedDialCursor + 1 < sdCount) {
                ++m_musicSpeedDialCursor;
                m_audio.play(SoundId::Move);
            } else {
                m_musicTab = (m_musicTab + 1) % 5;
                m_musicCursor = 0;
                m_musicSpeedDialFocused = false;
                m_audio.play(SoundId::Tab);
            }
            return;
        }
        if (nav.up) {
            return;
        }
        if (nav.down) {
            m_musicSpeedDialFocused = false;
            m_musicCursor = 0;
            m_audio.play(SoundId::Move);
            return;
        }
        if (in.isDown(nxui::Button::A)) {
            const auto& card = snap.speedDial[m_musicSpeedDialCursor];
            m_ytMusic.playFromSpeedDial(m_musicSpeedDialCursor);
            if (!card.isPlaylist) m_audio.setExternalMusicActive(true);
            else { m_musicSpeedDialFocused = false; m_musicCursor = 0; }
            m_audio.play(card.isPlaylist ? SoundId::Folder : SoundId::Select);
            return;
        }
        if (in.isDown(nxui::Button::RStick) || in.isDown(nxui::Button::Plus)) {
            return;
        }
    }
    if (nav.right) {
        m_musicTab = (m_musicTab + 1) % 5;
        m_musicCursor = 0;
        m_musicOpenPlaylist = -1;
        m_musicSpeedDialFocused = false;
        m_audio.play(SoundId::Tab);
        return;
    }
    if (nav.left) {
        m_musicTab = (m_musicTab + 4) % 5;
        m_musicCursor = 0;
        m_musicOpenPlaylist = -1;
        m_musicSpeedDialFocused = false;
        m_audio.play(SoundId::Tab);
        return;
    }

    // Clamp opened playlist index if list shrank
    if (m_musicOpenPlaylist >= static_cast<int>(snap.playlists.size())) {
        m_musicOpenPlaylist = -1;
    }

    auto promptOAuthCreds = [this, &snap](bool startQrAfter) {
        openKeyboard("Client ID Google Cloud TV OAuth...", [this, startQrAfter](const std::string& cid) {
            if (cid.empty()) {
                showToast("Ввод Client ID отменён", 1.6f);
                return;
            }
            openKeyboard("Client Secret Google Cloud TV OAuth (необязательно)...",
                         [this, cid, startQrAfter](const std::string& csec) {
                m_ytMusic.setOAuthCredentials(cid, csec);
                showToast("Данные Google OAuth сохранены", 2.0f);
                if (startQrAfter) {
                    m_ytMusic.startOAuthQrLogin();
                }
            }, true);
        });
        m_kbdText = snap.account.oauthClientId;
    };

    auto promptImportPlaylistUrl = [this]() {
        openKeyboard("Ссылка на плейлист YouTube или ID вида PL...", [this](const std::string& raw) {
            if (raw.empty()) return;
            m_musicTab = 0;
            m_musicCursor = 0;
            m_ytMusic.requestImportPlaylistByUrl(raw);
            showToast("Загрузка плейлиста YouTube...", 2.2f);
        });
    };

    // Determine row count of current tab/view (V1-H23: treat Browse while loadingFeed as empty!)
    int n = 0;
    if (m_musicTab == 0) n = snap.loadingFeed ? 0 : static_cast<int>(snap.browseItems.size());
    else if (m_musicTab == 1) n = static_cast<int>(snap.queue.size());
    else if (m_musicTab == 2) n = static_cast<int>(snap.recent.size());
    else if (m_musicTab == 3) {
        if (m_musicOpenPlaylist < 0) n = 1 + static_cast<int>(snap.playlists.size()); // Row 0 = Create New Playlist
        else n = static_cast<int>(snap.playlists[m_musicOpenPlaylist].tracks.size());
    } else if (m_musicTab == 4) {
        n = snap.account.oauthPolling ? 1 : 5;
    }

    auto activateIndex = [&](int idx) {
        if (idx < 0 || idx >= n) return;
        if (m_musicTab == 0) {
            const auto& item = snap.browseItems[idx];
            if (item.isPlaylist) {
                m_musicCursor = 0;
                m_ytMusic.requestPlaylist(item.id, item.title, item.imageUrl);
                m_audio.play(SoundId::Folder);
            } else if (!item.isArtist) {
                m_ytMusic.playFromBrowse(idx);
                m_audio.setExternalMusicActive(true);
                m_audio.play(SoundId::Select);
            }
        } else if (m_musicTab == 1) {
            m_ytMusic.playFromQueue(idx);
            m_audio.setExternalMusicActive(true);
            m_audio.play(SoundId::Select);
        } else if (m_musicTab == 2) {
            m_ytMusic.playFromRecent(idx);
            m_audio.setExternalMusicActive(true);
            m_audio.play(SoundId::Select);
        } else if (m_musicTab == 3) {
            if (m_musicOpenPlaylist < 0) {
                if (idx == 0) {
                    openCreatePlaylistPrompt();
                } else {
                    m_musicOpenPlaylist = idx - 1;
                    m_musicCursor = 0;
                    // Auto-fetch tracks from YouTube if this synced playlist hasn't cached tracks yet!
                    if (m_musicOpenPlaylist >= 0 && m_musicOpenPlaylist < static_cast<int>(snap.playlists.size())) {
                        const auto& pl = snap.playlists[m_musicOpenPlaylist];
                        if (pl.tracks.empty() && !pl.browseId.empty()) {
                            m_ytMusic.saveRemotePlaylist(pl.browseId, pl.name, pl.coverUrl);
                        }
                    }
                    m_audio.play(SoundId::Folder);
                }
            } else {
                m_ytMusic.playFromPlaylist(m_musicOpenPlaylist, idx);
                m_audio.setExternalMusicActive(true);
                m_audio.play(SoundId::Select);
            }
        } else if (m_musicTab == 4) {
            if (snap.account.oauthPolling) {
                m_ytMusic.cancelOAuthQrLogin();
                showToast("Вход в Google по QR-коду отменён", 1.8f);
                m_audio.play(SoundId::Back);
                return;
            }
            if (!snap.account.signedIn) {
                switch (idx) {
                    case 0: // QR / Device Code Sign In
                        if (snap.account.oauthClientId.empty()) {
                            promptOAuthCreds(true);
                        } else {
                            m_ytMusic.startOAuthQrLogin();
                            showToast("Запрос QR-кода Google...", 2.0f);
                        }
                        m_audio.play(SoundId::Select);
                        break;
                    case 1: // Configure Google Cloud TV OAuth Client ID & Secret
                        promptOAuthCreds(false);
                        m_audio.play(SoundId::Select);
                        break;
                    case 2: { // Import Browser Cookie from SD (yt_cookie.txt / browser.json)
                        std::string msg;
                        bool ok = m_ytMusic.importCookieFromFile(msg);
                        showToast(msg, 3.0f);
                        m_audio.play(ok ? SoundId::Select : SoundId::Back);
                        break;
                    }
                    case 3: // Paste Browser Cookie / Token via keyboard
                        openKeyboard("Cookie music.youtube.com с __Secure-3PAPISID...",
                                     [this](const std::string& raw) {
                            if (raw.empty()) return;
                            m_ytMusic.signInWithCookie(raw);
                            showToast("Проверка cookie YouTube Music...", 2.2f);
                        });
                        m_audio.play(SoundId::Select);
                        break;
                    case 4: // Import Playlist by URL / ID
                        promptImportPlaylistUrl();
                        m_audio.play(SoundId::Select);
                        break;
                }
            } else {
                switch (idx) {
                    case 0: // Load My Liked Songs
                        m_musicTab = 0;
                        m_musicCursor = 0;
                        m_ytMusic.requestLikedSongs();
                        showToast("Загрузка понравившихся треков YouTube...", 2.2f);
                        m_audio.play(SoundId::Select);
                        break;
                    case 1: // Sync All YouTube Playlists & Speed Dial -> jump straight to Playlists tab!
                        m_musicTab = 3;
                        m_musicCursor = 0;
                        m_musicOpenPlaylist = -1;
                        m_ytMusic.requestAutoSyncAccount();
                        showToast("Синхронизация отметок, плейлистов и быстрого доступа...", 2.4f);
                        m_audio.play(SoundId::Select);
                        break;
                    case 2: // Refresh Personalized Home Feed
                        m_musicTab = 0;
                        m_musicCursor = 0;
                        m_ytMusic.requestHomeFeed();
                        showToast("Обновление рекомендаций...", 2.0f);
                        m_audio.play(SoundId::Select);
                        break;
                    case 3: // Import Playlist by URL / ID
                        promptImportPlaylistUrl();
                        m_audio.play(SoundId::Select);
                        break;
                    case 4: // Sign Out
                        openConfirmModal(
                            "Выйти из YouTube Music?",
                            "Отключить \"" + snap.account.accountName +
                                "\" от Chrysalis? Локальные плейлисты и скачанные треки сохранятся.",
                            "Выйти", true,
                            [this]() {
                                m_ytMusic.signOut();
                                showToast("Вы вышли из YouTube Music", 2.0f);
                            });
                        m_audio.play(SoundId::Select);
                        break;
                }
            }
        }
    };

    // [R3] Context-smart Save to Playlist / Save YT Playlist / Remove from Playlist!
    if (in.isDown(nxui::Button::RStick)) {
        if (m_musicTab == 0) {
            if (loadingBrowse) return;
            if (!snap.browsePlaylistId.empty() && !snap.browseItems.empty()) {
                int idx = m_ytMusic.saveTracksAsPlaylist(snap.browseTitle, snap.browseItems,
                                                         snap.browsePlaylistId, snap.browsePlaylistCover);
                if (idx >= 0) {
                    showToast("Сохранён плейлист \"" + snap.browseTitle + "\" (" +
                              std::to_string(snap.browseItems.size()) + " тр.)!", 2.4f);
                    m_audio.play(SoundId::Select);
                }
                return;
            }
            if (n > 0) {
                const auto& item = snap.browseItems[std::clamp(m_musicCursor, 0, n - 1)];
                if (item.isPlaylist) {
                    m_ytMusic.saveRemotePlaylist(item.id, item.title, item.imageUrl);
                    showToast("Сохранение плейлиста YouTube \"" + item.title + "\"...", 2.2f);
                    m_audio.play(SoundId::Select);
                } else if (!item.isArtist) {
                    openPickerForTrack(item);
                }
                return;
            }
        } else if (m_musicTab == 1 && n > 0) {
            openPickerForTrack(snap.queue[std::clamp(m_musicCursor, 0, n - 1)]);
            return;
        } else if (m_musicTab == 2 && n > 0) {
            openPickerForTrack(snap.recent[std::clamp(m_musicCursor, 0, n - 1)]);
            return;
        } else if (m_musicTab == 3) {
            if (m_musicOpenPlaylist < 0) {
                if (m_musicCursor >= 1 && m_musicCursor - 1 < static_cast<int>(snap.playlists.size())) {
                    int delIdx = m_musicCursor - 1;
                    const auto& targetPl = snap.playlists[delIdx];
                    if (targetPl.id == "liked" || targetPl.browseId == "VLLM") {
                        showToast("Плейлист «Понравившиеся» нельзя удалить", 1.8f);
                        return;
                    }
                    std::string delName = targetPl.name;
                    const bool syncedRemote = !targetPl.browseId.empty() && snap.account.signedIn;
                    std::string warnMsg = syncedRemote
                        ? ("Безвозвратно удалить \"" + delName + "\" из Chrysalis и из аккаунта YouTube?")
                        : ("Удалить локальный плейлист \"" + delName + "\" (" +
                           std::to_string(targetPl.tracks.size()) + " тр.)?");
                    openConfirmModal(
                        syncedRemote ? "Удалить плейлист с YouTube?" : "Удалить сохранённый плейлист?",
                        warnMsg,
                        "Удалить плейлист", true,
                        [this, delIdx, delName]() {
                            if (m_ytMusic.deletePlaylist(delIdx)) {
                                m_musicCursor = std::max(0, m_musicCursor - 1);
                                showToast("Удалён плейлист \"" + delName + "\"", 2.0f);
                            }
                        });
                }
                return;
            } else if (n > 0) {
                int trIdx = std::clamp(m_musicCursor, 0, n - 1);
                std::string trName = snap.playlists[m_musicOpenPlaylist].tracks[trIdx].title;
                if (m_ytMusic.removeTrackFromPlaylist(m_musicOpenPlaylist, trIdx)) {
                    showToast("Удалено: \"" + trName + "\" из плейлиста", 1.8f);
                    m_audio.play(SoundId::Back);
                }
                return;
            }
        }
        // Fallback: save currently playing track!
        if (!snap.current.id.empty()) {
            openPickerForTrack(snap.current);
        }
        return;
    }

    if (n > 0) {
        m_musicCursor = std::clamp(m_musicCursor, 0, n - 1);
        if (nav.up) {
            if (m_musicCursor > 0) {
                --m_musicCursor;
                m_audio.play(SoundId::Move);
            } else if (speedDialShown) {
                m_musicSpeedDialFocused = true;
                m_audio.play(SoundId::Move);
            }
        } else if (nav.down && m_musicCursor + 1 < n) {
            ++m_musicCursor;
            m_audio.play(SoundId::Move);
        }

        if (in.isDown(nxui::Button::A)) {
            activateIndex(m_musicCursor);
            return;
        }
        if (in.isDown(nxui::Button::Plus)) {
            if (m_musicTab == 0) {
                const auto& item = snap.browseItems[m_musicCursor];
                if (!item.isPlaylist && !item.isArtist) {
                    m_ytMusic.addToQueue(item);
                    showToast("В очереди: " + item.title, 1.8f);
                    m_audio.play(SoundId::Select);
                }
            } else if (m_musicTab == 1) {
                // On Up Next tab, [+] saves entire queue as a playlist!
                openSaveQueuePrompt();
            } else if (m_musicTab == 2) {
                const auto& item = snap.recent[m_musicCursor];
                m_ytMusic.addToQueue(item);
                showToast("В очереди: " + item.title, 1.8f);
                m_audio.play(SoundId::Select);
            } else if (m_musicTab == 3 && m_musicOpenPlaylist >= 0) {
                const auto& item = snap.playlists[m_musicOpenPlaylist].tracks[m_musicCursor];
                m_ytMusic.addToQueue(item);
                showToast("В очереди: " + item.title, 1.8f);
                m_audio.play(SoundId::Select);
            }
            return;
        }
    }

    // Touch controls (C8 FIX: exact cached rects, zero overlap!)
    if (in.touchUp() && in.touchDuration() < 0.35f) {
        const float tx = in.touchX(), ty = in.touchY();
        // Top Music Service Switcher pill (YT Music | Spotify)
        if (m_musicServicePillRects[0].contains(tx, ty)) {
            switchMusicService(0);
            return;
        }
        if (m_musicServicePillRects[1].contains(tx, ty)) {
            switchMusicService(1);
            return;
        }
        // Media Volume slider tap / commit (decoupled from HOME BGM!)
        if (m_musicVolBarRect.width > 20.f &&
            tx >= m_musicVolBarRect.x - 8.f && tx <= m_musicVolBarRect.right() + 8.f &&
            ty >= m_musicVolBarRect.y - 10.f && ty <= m_musicVolBarRect.bottom() + 10.f) {
            const float trackX = m_musicVolBarRect.x + 9.f;
            const float trackW = std::max(24.f, m_musicVolBarRect.width - 74.f);
            const float nv = std::clamp((tx - trackX) / trackW, 0.f, 1.f);
            const bool up = nv >= m_cfg.mediaVolume;
            m_cfg.mediaVolume = nv;
            m_audio.setMediaVolume(m_cfg.mediaVolume);
            m_videoPlayer.setVolume(m_cfg.mediaVolume);
            m_cfg.save();
            m_audio.play(up ? SoundId::SliderUp : SoundId::SliderDown);
            triggerHapticTick(0.05f, 10);
            return;
        }
        // Progress / Seek bar tap (V1-L12: online streams are non-seekable; only offline tracks seek)
        if (m_musicProgBarRect.width > 10.f && snap.durationMs > 0 && snap.playing &&
            tx >= m_musicProgBarRect.x && tx <= m_musicProgBarRect.right() &&
            ty >= m_musicProgBarRect.y - 12.f && ty <= m_musicProgBarRect.bottom() + 12.f) {
            if (!snap.offline) {
                showToast("Перемотка доступна для скачанных треков", 1.8f);
                return;
            }
            float frac = std::clamp((tx - m_musicProgBarRect.x) / m_musicProgBarRect.width, 0.f, 0.99f);
            uint32_t targetMs = static_cast<uint32_t>(frac * static_cast<float>(snap.durationMs));
            m_ytMusic.seekTo(targetMs);
            m_audio.play(SoundId::Tab);
            return;
        }
        // Left Now Playing transport buttons (Prev | Play/Pause | Next)
        if (m_musicTransportRects[0].contains(tx, ty)) {
            m_ytMusic.prev();
            m_audio.play(SoundId::Tab);
            return;
        }
        if (m_musicTransportRects[1].contains(tx, ty)) {
            m_ytMusic.togglePause();
            m_audio.play(SoundId::Select);
            return;
        }
        if (m_musicTransportRects[2].contains(tx, ty)) {
            m_ytMusic.next();
            m_audio.play(SoundId::Tab);
            return;
        }
        // Left Secondary Row 1: Repeat | Shuffle | Save Song
        if (m_musicRepBtnRect.contains(tx, ty)) {
            YtRepeatMode m = m_ytMusic.cycleRepeatMode();
            showToast(std::string("YouTube Music ") + repeatToastLabel(m), 1.8f);
            m_audio.play(m == YtRepeatMode::Off ? SoundId::ToggleOff : SoundId::ToggleOn);
            return;
        }
        if (m_musicShuffleBtnRect.contains(tx, ty)) {
            bool on = m_ytMusic.toggleShuffle();
            showToast(on ? "В случайном порядке" : "По порядку", 1.6f);
            m_audio.play(on ? SoundId::ToggleOn : SoundId::ToggleOff);
            return;
        }
        if (m_musicSaveNowRect.contains(tx, ty)) {
            if (!snap.current.id.empty()) openPickerForTrack(snap.current);
            else showToast("Сначала включите трек, чтобы добавить его в плейлист", 2.0f);
            return;
        }
        // Left Secondary Row 2: Offline Download | Stop (V1-M25: stop active offline file & guard concurrent downloads!)
        if (m_musicDlBtnRect.contains(tx, ty)) {
            if (!snap.current.id.empty()) {
                if (m_ytMusic.isTrackDownloaded(snap.current.id)) {
                    const std::string delId = snap.current.id;
                    const std::string delTitle = snap.current.title;
                    if (snap.offline) {
                        m_ytMusic.stop();
                        m_audio.setExternalMusicActive(false);
                    }
                    if (m_ytMusic.deleteDownloadedTrack(delId)) {
                        showToast("Локальная копия удалена: " + delTitle, 2.0f);
                        m_audio.play(SoundId::Back);
                    } else {
                        showToast("Не удалось удалить локальную копию", 2.0f);
                        m_audio.play(SoundId::Back);
                    }
                    m_musicCurDlRev = ~0ULL;
                } else if (snap.downloading) {
                    showToast("Дождитесь загрузки текущего трека", 1.8f);
                } else {
                    m_ytMusic.downloadTrack(snap.current);
                    m_musicCurDlRev = ~0ULL;
                    showToast("Сохранение на microSD: " + snap.current.title, 2.2f);
                    m_audio.play(SoundId::Select);
                }
            } else {
                showToast("Сначала включите трек для скачивания", 2.0f);
            }
            return;
        }
        if (m_musicStopBtnRect.contains(tx, ty)) {
            m_ytMusic.stop();
            m_audio.setExternalMusicActive(false);
            showToast("YouTube Music остановлен. Снова играет музыка HOME", 2.0f);
            m_audio.play(SoundId::Back);
            return;
        }

        // Right Search filter pill tap (cycles All -> Songs -> Playlists)
        if (m_musicSearchFilterRect.contains(tx, ty)) {
            m_musicSearchFilter = (m_musicSearchFilter + 1) % 3;
            showToast(std::string("Фильтр поиска: ") + searchFilterLabel(m_musicSearchFilter), 1.6f);
            m_audio.play(SoundId::Tab);
            return;
        }
        // Right Search bar tap
        if (tx >= 510.f && tx <= 1244.f && ty >= 24.f && ty <= 82.f) {
            std::string prompt = std::string("Поиск в YouTube Music (") + searchFilterLabel(m_musicSearchFilter) + ")...";
            openKeyboard(prompt, [this](const std::string& q) {
                m_musicTab = 0;
                m_musicCursor = 0;
                m_ytMusic.requestSearch(q, toYtSearchFilter(m_musicSearchFilter));
                showToast("Поиск в YouTube Music: " + q, 2.0f);
            });
            return;
        }
        // Right Tab pills tap (Browse | Up Next | Recent | Playlists | Account)
        for (int t = 0; t < 5; ++t) {
            if (m_musicTabRects[t].contains(tx, ty)) {
                m_musicTab = t;
                m_musicCursor = 0;
                m_musicOpenPlaylist = -1;
                m_audio.play(SoundId::Tab);
                return;
            }
        }
        // Tab 4 Account touch hits (QR Cancel or Action rows)
        if (m_musicTab == 4) {
            if (snap.account.oauthPolling) {
                if (m_musicAccountCancelRect.width > 0.f && m_musicAccountCancelRect.contains(tx, ty)) {
                    activateIndex(0);
                    return;
                }
            } else {
                for (int r = 0; r < 5; ++r) {
                    if (m_musicAccountRowRects[r].width > 0.f && m_musicAccountRowRects[r].contains(tx, ty)) {
                        m_musicCursor = r;
                        activateIndex(r);
                        return;
                    }
                }
            }
        }
        // Optional contextual banner button inside List Box
        if (m_musicBannerBtnRect.width > 0.f && m_musicBannerBtnRect.contains(tx, ty)) {
            if (m_musicTab == 0 && !snap.loadingFeed && !snap.browsePlaylistId.empty() && !snap.browseItems.empty()) {
                int idx = m_ytMusic.saveTracksAsPlaylist(snap.browseTitle, snap.browseItems,
                                                         snap.browsePlaylistId, snap.browsePlaylistCover);
                if (idx >= 0) {
                    showToast("Сохранён плейлист \"" + snap.browseTitle + "\"!", 2.2f);
                    m_audio.play(SoundId::Select);
                }
            } else if (m_musicTab == 1) {
                openSaveQueuePrompt();
            } else if (m_musicTab == 3 && m_musicOpenPlaylist >= 0) {
                m_musicOpenPlaylist = -1;
                m_musicCursor = 0;
                m_audio.play(SoundId::Back);
            }
            return;
        }
        if (m_musicBannerRightBtnRect.width > 0.f && m_musicBannerRightBtnRect.contains(tx, ty)) {
            if (m_musicTab == 3 && m_musicOpenPlaylist >= 0 &&
                m_musicOpenPlaylist < static_cast<int>(snap.playlists.size())) {
                const auto& pl = snap.playlists[m_musicOpenPlaylist];
                if (!pl.tracks.empty()) {
                    m_ytMusic.playFromPlaylist(m_musicOpenPlaylist, 0);
                    m_audio.setExternalMusicActive(true);
                    m_audio.play(SoundId::Select);
                }
            }
            return;
        }

        // Speed Dial tile touch hits on Home Feed!
        if (speedDialShown) {
            const int sdCount = std::min(5, static_cast<int>(snap.speedDial.size()));
            for (int s = 0; s < sdCount; ++s) {
                if (m_musicSpeedDialRects[s].width > 0.f && m_musicSpeedDialRects[s].contains(tx, ty)) {
                    const auto& card = snap.speedDial[s];
                    m_musicSpeedDialCursor = s;
                    m_ytMusic.playFromSpeedDial(s);
                    if (!card.isPlaylist) m_audio.setExternalMusicActive(true);
                    else { m_musicSpeedDialFocused = false; m_musicCursor = 0; }
                    m_audio.play(card.isPlaylist ? SoundId::Folder : SoundId::Select);
                    return;
                }
            }
        }

        // Tapping a track/playlist row inside the list box
        const bool hasBanner = (m_musicTab == 0 && !snap.browsePlaylistId.empty()) ||
                               (m_musicTab == 1 && !snap.queue.empty()) ||
                               (m_musicTab == 3 && m_musicOpenPlaylist >= 0);
        const float topOffset = hasBanner ? 48.f : (speedDialShown ? 148.f : 0.f);
        const float rowsTop = 148.f + topOffset;
        if (m_musicTab != 4 && n > 0 && tx >= 514.f && tx <= 1240.f && ty >= rowsTop && ty <= 662.f) {
            constexpr float rowH = 66.f;
            const float listH = (kScreenH - 36.f - 160.f) - topOffset;
            const int maxVis = std::max(1, static_cast<int>(listH / rowH));
            const int startIdx = std::clamp(m_musicCursor - maxVis + 2, 0,
                                            std::max(0, n - maxVis));
            const int visRow = static_cast<int>((ty - rowsTop) / rowH);
            const int idx = startIdx + visRow;
            if (idx >= 0 && idx < n) {
                if (idx == m_musicCursor || (m_musicTab == 3 && m_musicOpenPlaylist < 0)) {
                    m_musicCursor = idx;
                    activateIndex(idx);
                } else {
                    m_musicCursor = idx;
                    m_audio.play(SoundId::Move);
                }
                return;
            }
        }
    }
}

void ChrysalisApp::renderMusicOverlay(nxui::Renderer& ren) {
    if (m_musicService == 1) {
        renderSpotifyOverlay(ren);
        return;
    }
    const auto& pal = m_theme.palette();
    m_ytMusic.refreshSnapshot(m_musicSnapCache, m_musicSnapRev);
    const auto& snap = m_musicSnapCache;

    ren.drawRect({0.f, 0.f, kScreenW, kScreenH}, nxui::Color(0.f, 0.f, 0.f, 0.54f * m_musicSlide));

    const float offset = (1.f - m_musicSlide) * 140.f;

    // ── Left Chrysalis Card: Now Playing & Transport Controls ───────────────────
    const nxui::Rect leftCard{20.f - offset, 18.f, 456.f, kScreenH - 36.f};
    draw::drawShadow(ren, leftCard, 28.f, 0.32f * m_musicSlide);
    ren.drawRoundedRect(leftCard, pal.cardBg, 28.f);
    ren.drawRoundedRectOutline(leftCard, nxui::Color(0xFF4258AAu), 28.f, 1.5f);

    // Header: YT Music | Spotify Switcher + Status Badge
    drawMusicServiceSwitcher(ren, leftCard);
    std::string stateBadge = snap.loadingPlay ? "Буферизация..."
                           : (snap.playing ? (snap.paused ? "Пауза" : (snap.offline ? "С SD" : "Трансляция")) : "Ожидание");
    nxui::Vec2 sbsz = m_fonts.micro.measure(stateBadge);
    const nxui::Rect sbPill{leftCard.right() - sbsz.x - 36.f, leftCard.y + 22.f, sbsz.x + 20.f, 26.f};
    ren.drawRoundedRect(sbPill, snap.playing ? pal.accentMint.withAlpha(0.22f) : pal.cardSubtle, 13.f);
    ren.drawText(stateBadge, {sbPill.center().x - sbsz.x * 0.5f, sbPill.center().y - sbsz.y * 0.5f},
                 &m_fonts.micro, snap.playing ? pal.accentMint : pal.textMuted);

    // Album Art Square + Live 32-Band FFT Spectrum Visualizer (behind & beneath album art!)
    const bool showFft = m_cfg.showFftVisualizer;
    const float artSz = showFft ? 176.f : 196.f;
    const nxui::Rect artRect{leftCard.center().x - artSz * 0.5f, leftCard.y + 60.f, artSz, artSz};

    // Subtle mirrored ambient FFT spectrum aura glowing behind the album art
    if (showFft && (m_fftActive || (snap.playing && !snap.paused))) {
        const nxui::Rect auraRect{leftCard.x + 22.f, artRect.y + 18.f, leftCard.width - 44.f, artRect.height - 36.f};
        draw::drawFftVisualizer(ren, m_theme, auraRect, m_fftBands,
                                AudioService::kSpectrumBands, 0.30f * m_musicSlide, true);
    }

    draw::drawShadow(ren, artRect, 24.f, 0.28f);
    if (!snap.current.imageUrl.empty()) {
        if (const auto* tex = m_social.getAvatarTexture(snap.current.imageUrl)) {
            draw::drawTextureCoverRounded(ren, tex, artRect, 22.f);
        } else {
            ren.drawRoundedRect(artRect, pal.cardSubtle, 22.f);
            draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kMusic, artRect.center(),
                                    nxui::Color(0xFF4258FFu), 52.f);
        }
    } else {
        ren.drawGradientRect(artRect, nxui::Color(0xFF4258DDu), nxui::Color(0x5865F2DDu));
        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kMusic, artRect.center(),
                                nxui::Color::white(), 58.f);
    }
    ren.drawRoundedRectOutline(artRect, pal.surfacePillBorder, 22.f, 1.5f);

    float infoTopY = artRect.bottom() + 12.f;

    // Live 32-Band FFT Spectrum Visualizer Strip beneath Album Art
    if (showFft) {
        const nxui::Rect fftCard{leftCard.x + 28.f, artRect.bottom() + 10.f, leftCard.width - 56.f, 34.f};
        ren.drawRoundedRect(fftCard, pal.isDark ? nxui::Color(0x13161ED8u) : nxui::Color(0xE6ECF5E8u), 12.f);
        ren.drawRoundedRectOutline(fftCard, pal.accentMint.withAlpha(0.32f), 12.f, 1.f);
        const nxui::Rect fftInner{fftCard.x + 6.f, fftCard.y + 5.f, fftCard.width - 12.f, fftCard.height - 10.f};
        draw::drawFftVisualizer(ren, m_theme, fftInner, m_fftBands,
                                AudioService::kSpectrumBands, 0.96f * m_musicSlide, false);
        infoTopY = fftCard.bottom() + 10.f;
    }

    // Track Title & Artist
    std::string nowTitle = snap.current.title.empty() ? "Выберите трек" : snap.current.title;
    std::string nowArtist = snap.current.artist.empty()
        ? "Воспользуйтесь поиском или откройте плейлисты справа"
        : snap.current.artist;
    nowTitle = draw::ellipsize(nowTitle, m_fonts.heading, leftCard.width - 48.f);
    nowArtist = draw::ellipsize(nowArtist, m_fonts.small, leftCard.width - 48.f);
    nxui::Vec2 ntsz = m_fonts.heading.measure(nowTitle);
    nxui::Vec2 nasz = m_fonts.small.measure(nowArtist);
    ren.drawText(nowTitle, {leftCard.center().x - ntsz.x * 0.5f, infoTopY},
                 &m_fonts.heading, pal.textPrimary);
    ren.drawText(nowArtist, {leftCard.center().x - nasz.x * 0.5f, infoTopY + 27.f},
                 &m_fonts.small, pal.textSecondary);

    // Live Touchable Progress / Seek Bar
    const float barY = infoTopY + 58.f;
    const nxui::Rect progBg{leftCard.x + 28.f, barY, leftCard.width - 56.f, 8.f};
    m_musicProgBarRect = progBg;
    ren.drawRoundedRect(progBg, pal.cardSubtle, 4.f);
    float frac = (snap.durationMs > 0)
        ? std::clamp(static_cast<float>(snap.positionMs) / static_cast<float>(snap.durationMs), 0.f, 1.f)
        : 0.f;
    if (frac > 0.005f) {
        const float fw = std::max(8.f, progBg.width * frac);
        ren.drawRoundedRect({progBg.x, progBg.y, fw, progBg.height},
                            nxui::Color(0xFF4258FFu), 4.f);
        ren.drawCircle({progBg.x + fw, progBg.center().y}, 6.5f, nxui::Color::white());
        ren.drawCircle({progBg.x + fw, progBg.center().y}, 4.5f, nxui::Color(0xFF4258FFu));
    }
    ren.drawText(fmtMs(snap.positionMs), {progBg.x, progBg.bottom() + 8.f}, &m_fonts.micro, pal.textMuted);
    std::string durStr = snap.durationMs > 0 ? fmtMs(snap.durationMs)
                       : (snap.current.durationStr.empty() ? "0:00" : snap.current.durationStr);
    nxui::Vec2 dsz = m_fonts.micro.measure(durStr);
    ren.drawText(durStr, {progBg.right() - dsz.x, progBg.bottom() + 8.f}, &m_fonts.micro, pal.textMuted);

    // Transport Controls Row: ZL Prev | X Play/Pause | ZR Next (exact cached hit-rects!)
    const float ctrlY = progBg.bottom() + 30.f;
    const float btnW = (leftCard.width - 76.f) / 3.f;
    struct CtrlBtn { const char* lbl; nxui::Color bg; };
    const CtrlBtn ctrls[3] = {
        {"ZL  Назад", pal.cardSubtle},
        {snap.playing && !snap.paused ? "X  Пауза" : "X  Пуск", nxui::Color(0xFF4258FFu)},
        {"ZR  Далее", pal.cardSubtle},
    };
    for (int i = 0; i < 3; ++i) {
        const nxui::Rect br{leftCard.x + 28.f + i * (btnW + 10.f), ctrlY, btnW, 44.f};
        m_musicTransportRects[i] = br;
        ren.drawRoundedRect(br, ctrls[i].bg, 22.f);
        nxui::Vec2 lsz = m_fonts.small.measure(ctrls[i].lbl);
        ren.drawText(ctrls[i].lbl, {br.center().x - lsz.x * 0.5f, br.center().y - lsz.y * 0.5f - 0.5f},
                     &m_fonts.small, (i == 1) ? nxui::Color::white() : pal.textPrimary);
    }

    // Secondary Row 1: L3 Repeat | Shuffle | R3 Save
    const float secY = ctrlY + 52.f;
    const float secW = (leftCard.width - 72.f) / 3.f;
    m_musicRepBtnRect     = {leftCard.x + 28.f, secY, secW, 36.f};
    m_musicShuffleBtnRect = {m_musicRepBtnRect.right() + 8.f, secY, secW, 36.f};
    m_musicSaveNowRect    = {m_musicShuffleBtnRect.right() + 8.f, secY, secW, 36.f};

    const bool repOn = (snap.repeatMode != YtRepeatMode::Off);
    const nxui::Color repBg = repOn
        ? (snap.repeatMode == YtRepeatMode::One ? pal.accentMint.withAlpha(0.24f) : nxui::Color(0xFF425836u))
        : pal.cardSubtle;
    const nxui::Color repOut = repOn
        ? (snap.repeatMode == YtRepeatMode::One ? pal.accentMint : nxui::Color(0xFF4258FFu))
        : pal.cardDivider;
    const nxui::Color repCol = repOn
        ? (snap.repeatMode == YtRepeatMode::One ? pal.accentMint : nxui::Color(0xFF5A70FFu))
        : pal.textSecondary;
    ren.drawRoundedRect(m_musicRepBtnRect, repBg, 18.f);
    ren.drawRoundedRectOutline(m_musicRepBtnRect, repOut, 18.f, repOn ? 1.6f : 1.0f);
    draw::drawGlyphCentered(ren, m_fonts.icons,
                            snap.repeatMode == YtRepeatMode::One ? draw::icon::kRepeatOne : draw::icon::kRepeat,
                            {m_musicRepBtnRect.x + 17.f, m_musicRepBtnRect.center().y}, repCol, 16.f);
    ren.drawText(repeatShortLabel(snap.repeatMode),
                 {m_musicRepBtnRect.x + 31.f, m_musicRepBtnRect.center().y - 7.5f}, &m_fonts.small, repCol);

    // Shuffle button
    const bool shufOn = snap.shuffle;
    ren.drawRoundedRect(m_musicShuffleBtnRect, shufOn ? pal.accentMint.withAlpha(0.22f) : pal.cardSubtle, 18.f);
    ren.drawRoundedRectOutline(m_musicShuffleBtnRect, shufOn ? pal.accentMint : pal.cardDivider, 18.f, shufOn ? 1.6f : 1.0f);
    draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kShuffle,
                            {m_musicShuffleBtnRect.x + 18.f, m_musicShuffleBtnRect.center().y},
                            shufOn ? pal.accentMint : pal.textSecondary, 16.f);
    ren.drawText(shufOn ? "Случайно" : "Перемешать",
                 {m_musicShuffleBtnRect.x + 33.f, m_musicShuffleBtnRect.center().y - 7.5f},
                 &m_fonts.small, shufOn ? pal.accentMint : pal.textSecondary);

    // Save Now Playing button
    ren.drawRoundedRect(m_musicSaveNowRect, pal.accentMint.withAlpha(0.16f), 18.f);
    ren.drawRoundedRectOutline(m_musicSaveNowRect, pal.accentMint.withAlpha(0.75f), 18.f, 1.3f);
    draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kPlaylistAdd,
                            {m_musicSaveNowRect.x + 18.f, m_musicSaveNowRect.center().y}, pal.accentMint, 17.f);
    ren.drawText("R3 Сохранить", {m_musicSaveNowRect.x + 33.f, m_musicSaveNowRect.center().y - 7.5f},
                 &m_fonts.small, pal.textPrimary);

    // Secondary Row 2: Offline Download | - Stop
    const float sec2Y = secY + 44.f;
    const float halfW = (leftCard.width - 66.f) * 0.5f;
    m_musicDlBtnRect   = {leftCard.x + 28.f, sec2Y, halfW, 36.f};
    m_musicStopBtnRect = {m_musicDlBtnRect.right() + 10.f, sec2Y, halfW, 36.f};

    // V1-M30: Cache isTrackDownloaded() per (track id, snapshot rev) — zero per-frame stat()/mutex!
    if (m_musicCurDlId != snap.current.id || m_musicCurDlRev != m_musicSnapRev) {
        m_musicCurDlId = snap.current.id;
        m_musicCurDlRev = m_musicSnapRev;
        m_musicCurDlState = !snap.current.id.empty() && m_ytMusic.isTrackDownloaded(snap.current.id);
    }
    const bool isSavedOff = m_musicCurDlState;
    ren.drawRoundedRect(m_musicDlBtnRect, isSavedOff ? pal.accentMint.withAlpha(0.22f) : pal.cardSubtle, 18.f);
    ren.drawRoundedRectOutline(m_musicDlBtnRect, isSavedOff ? pal.accentMint : pal.cardDivider, 18.f, isSavedOff ? 1.5f : 1.0f);
    draw::drawGlyphCentered(ren, m_fonts.icons,
                            isSavedOff ? draw::icon::kCheckCircle : draw::icon::kDownload,
                            {m_musicDlBtnRect.x + 20.f, m_musicDlBtnRect.center().y},
                            isSavedOff ? pal.accentMint : pal.textSecondary, 17.f);
    const std::string dlLbl = snap.downloading ? "Запись..."
                            : (isSavedOff ? "Скачано" : "Скачать");
    ren.drawText(dlLbl, {m_musicDlBtnRect.x + 36.f, m_musicDlBtnRect.center().y - 7.5f},
                 &m_fonts.small, isSavedOff ? pal.accentMint : pal.textPrimary);

    // Stop button
    ren.drawRoundedRect(m_musicStopBtnRect, pal.cardSubtle, 18.f);
    ren.drawRoundedRectOutline(m_musicStopBtnRect, pal.cardDivider, 18.f, 1.0f);
    const std::string stopTxt = "-  Остановить";
    nxui::Vec2 stsz = m_fonts.small.measure(stopTxt);
    ren.drawText(stopTxt, {m_musicStopBtnRect.center().x - stsz.x * 0.5f,
                           m_musicStopBtnRect.center().y - stsz.y * 0.5f - 0.5f},
                 &m_fonts.small, pal.textSecondary);

    // Dedicated Media / YouTube Music Volume Slider (decoupled from HOME BGM!)
    const float volY = sec2Y + 46.f;
    const nxui::Rect volCard{leftCard.x + 28.f, volY, leftCard.width - 56.f, 34.f};
    ren.drawRoundedRect(volCard, pal.cardSubtle.withAlpha(0.72f), 17.f);
    draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kVolume,
                            {volCard.x + 18.f, volCard.center().y}, pal.accentMint, 17.f);
    ren.drawText("Медиа", {volCard.x + 32.f, volCard.center().y - 7.5f}, &m_fonts.micro, pal.textSecondary);
    m_musicVolBarRect = {volCard.x + 76.f, volCard.y + 4.f, volCard.width - 84.f, volCard.height - 8.f};
    draw::drawSliderBar(ren, m_fonts.micro, m_theme, m_musicVolBarRect, m_cfg.mediaVolume, nullptr, false);

    // Status / Error line
    std::string foot = !snap.errorText.empty() ? snap.errorText
                     : (!snap.statusText.empty() ? snap.statusText
                     : "Шкала: перемотка   •   R-стик: громкость   •   B: скрыть");
    foot = draw::ellipsize(foot, m_fonts.micro, leftCard.width - 40.f);
    nxui::Vec2 fsz = m_fonts.micro.measure(foot);
    ren.drawText(foot, {leftCard.center().x - fsz.x * 0.5f, leftCard.bottom() - 22.f},
                 &m_fonts.micro, !snap.errorText.empty() ? nxui::Color(0xF25C68FFu) : pal.textMuted);

    // ── Right Chrysalis Card: Search, Browse, Queue, Recent & Saved Playlists ──
    const nxui::Rect rightCard{492.f + offset, 18.f, 768.f, kScreenH - 36.f};
    draw::drawShadow(ren, rightCard, 28.f, 0.32f * m_musicSlide);
    ren.drawRoundedRect(rightCard, pal.cardBg, 28.f);
    ren.drawRoundedRectOutline(rightCard, pal.surfacePillBorder, 28.f, 1.4f);

    // Top Search Pill ([Y] Search YouTube Music... + clickable Search Filter badge)
    const nxui::Rect searchPill{rightCard.x + 18.f, rightCard.y + 16.f, rightCard.width - 36.f, 48.f};
    ren.drawRoundedRect(searchPill, pal.cardSubtle, 24.f);
    ren.drawRoundedRectOutline(searchPill, pal.cardDivider, 24.f, 1.2f);
    draw::drawButtonChip(ren, searchPill.x + 14.f, searchPill.center().y, "Y", pal, m_fonts);
    ren.drawText("Поиск в YouTube Music (треки, исполнители, плейлисты, OST)...",
                 {searchPill.x + 52.f, searchPill.center().y - 9.5f}, &m_fonts.body, pal.textSecondary);

    // Search Filter Toggle Pill on right side of Search Bar (All / Songs / Playlists)
    std::string fLbl = std::string("Фильтр: ") + searchFilterLabel(m_musicSearchFilter);
    nxui::Vec2 flsz = m_fonts.small.measure(fLbl);
    m_musicSearchFilterRect = {searchPill.right() - flsz.x - 32.f, searchPill.y + 7.f, flsz.x + 24.f, 34.f};
    ren.drawRoundedRect(m_musicSearchFilterRect, pal.accentMint.withAlpha(0.18f), 17.f);
    ren.drawRoundedRectOutline(m_musicSearchFilterRect, pal.accentMint.withAlpha(0.70f), 17.f, 1.2f);
    ren.drawText(fLbl, {m_musicSearchFilterRect.center().x - flsz.x * 0.5f,
                        m_musicSearchFilterRect.center().y - flsz.y * 0.5f - 0.5f},
                 &m_fonts.small, pal.accentMint);

    // 5-Tab Switcher Row (Browse | Up Next | Recent | Playlists | Account)
    const float tabY = searchPill.bottom() + 12.f;
    const float tabX0 = rightCard.x + 18.f;
    m_musicTabRects[0] = {tabX0,         tabY, 144.f, 38.f};
    m_musicTabRects[1] = {tabX0 + 151.f, tabY, 138.f, 38.f};
    m_musicTabRects[2] = {tabX0 + 296.f, tabY, 132.f, 38.f};
    m_musicTabRects[3] = {tabX0 + 435.f, tabY, 144.f, 38.f};
    m_musicTabRects[4] = {tabX0 + 586.f, tabY, 146.f, 38.f};

    auto drawTabPill = [&](int idx, const std::string& label, const nxui::Color& activeCol, bool showGreenDot = false) {
        const bool act = (m_musicTab == idx);
        ren.drawRoundedRect(m_musicTabRects[idx], act ? activeCol : pal.cardSubtle, 19.f);
        if (!act && showGreenDot) {
            ren.drawRoundedRectOutline(m_musicTabRects[idx], pal.accentMint.withAlpha(0.65f), 19.f, 1.2f);
        }
        const float dotPad = showGreenDot ? 14.f : 0.f;
        std::string ell = draw::ellipsize(label, m_fonts.small, m_musicTabRects[idx].width - 16.f - dotPad);
        nxui::Vec2 sz = m_fonts.small.measure(ell);
        const float totalW = sz.x + dotPad;
        const float startX = m_musicTabRects[idx].center().x - totalW * 0.5f;
        if (showGreenDot) {
            ren.drawCircle({startX + 4.f, m_musicTabRects[idx].center().y}, 4.5f,
                           act ? nxui::Color::white() : pal.accentMint);
        }
        ren.drawText(ell, {startX + dotPad, m_musicTabRects[idx].center().y - sz.y * 0.5f - 0.5f},
                     &m_fonts.small, act ? nxui::Color::white() : pal.textPrimary);
    };

    // Keep internal feed/search markers unchanged for navigation.
    std::string browseLabel = snap.browseTitle;
    if (snap.browsePlaylistId.empty()) {
        if (browseLabel == "Home Feed") browseLabel = "Главная";
        else if (browseLabel.rfind("Search:", 0) == 0) browseLabel.replace(0, 7, "Поиск:");
    }
    drawTabPill(0, browseLabel, nxui::Color(0xFF4258FFu));
    drawTabPill(1, "Далее (" + std::to_string(snap.queue.size()) + ")", pal.accentMint);
    drawTabPill(2, "Недавние (" + std::to_string(snap.recent.size()) + ")", pal.badgeSessions);
    drawTabPill(3, "Плейлисты (" + std::to_string(snap.playlists.size()) + ")", pal.badgeTrophy);
    std::string acctLbl = snap.account.signedIn
        ? (snap.account.accountName.empty() ? "Подключено" : snap.account.accountName)
        : "Войти";
    drawTabPill(4, acctLbl, pal.accentMint, snap.account.signedIn);

    // Track / Playlist List Container
    const nxui::Rect listBox{rightCard.x + 18.f, tabY + 48.f, rightCard.width - 36.f, rightCard.height - 160.f};
    ren.drawRoundedRect(listBox, pal.isDark ? nxui::Color(0x1B1E24FFu) : nxui::Color(0xF5F7FAFFu), 20.f);
    ren.drawRoundedRectOutline(listBox, pal.cardDivider, 20.f, 1.f);

    m_musicBannerBtnRect = {};
    m_musicBannerRightBtnRect = {};
    for (auto& r : m_musicSpeedDialRects) r = {};
    float contentTopY = listBox.y;

    // Speed Dial Visual Tile Strip at the top of Home Feed!
    const bool showSpeedDial = (!snap.loadingFeed && m_musicTab == 0 && snap.browsePlaylistId.empty() &&
                                snap.browseTitle.rfind("Search:", 0) != 0 &&
                                !snap.speedDial.empty());
    if (showSpeedDial) {
        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kSparkle,
                                {listBox.x + 22.f, listBox.y + 18.f}, pal.accentMint, 16.f);
        std::string sdHdr = snap.account.signedIn && !snap.account.accountName.empty()
            ? ("Быстрый доступ  •  " + snap.account.accountName)
            : "Быстрый доступ";
        ren.drawText(draw::ellipsize(sdHdr, m_fonts.small, listBox.width - 210.f),
                     {listBox.x + 34.f, listBox.y + 10.f}, &m_fonts.small, pal.textPrimary);
        const std::string sdHint = m_musicSpeedDialFocused ? "←/→ + A: пуск" : "↑ / касание: быстрый доступ";
        nxui::Vec2 hsz = m_fonts.micro.measure(sdHint);
        ren.drawText(sdHint, {listBox.right() - hsz.x - 14.f, listBox.y + 11.f},
                     &m_fonts.micro, m_musicSpeedDialFocused ? pal.accentMint : pal.textMuted);

        const int sdCount = std::min(5, static_cast<int>(snap.speedDial.size()));
        const float padX = 12.f;
        const float gapX = 10.f;
        const float tileW = (listBox.width - padX * 2.f - gapX * 4.f) / 5.f;
        const float tileH = 106.f;
        const float tileY = listBox.y + 32.f;
        for (int i = 0; i < sdCount; ++i) {
            const auto& card = snap.speedDial[i];
            const nxui::Rect tr{listBox.x + padX + i * (tileW + gapX), tileY, tileW, tileH};
            m_musicSpeedDialRects[i] = tr;
            const bool sel = m_musicSpeedDialFocused && (m_musicSpeedDialCursor == i);

            if (const auto* tex = m_social.getAvatarTexture(card.imageUrl)) {
                draw::drawTextureCoverRounded(ren, tex, tr, 14.f);
            } else {
                ren.drawGradientRect(tr, card.isPlaylist ? pal.badgeTrophy : nxui::Color(0xFF4258DDu),
                                     nxui::Color(0x232836FFu));
                draw::drawGlyphCentered(ren, m_fonts.icons,
                                        card.isPlaylist ? draw::icon::kQueueMusic : draw::icon::kMusic,
                                        {tr.center().x, tr.center().y - 10.f}, nxui::Color::white(), 28.f);
            }
            // Bottom scrim + title overlay (YouTube Music Speed Dial look!)
            ren.drawGradientRect({tr.x, tr.y + tileH * 0.36f, tr.width, tileH * 0.64f},
                                 nxui::Color(0.f, 0.f, 0.f, 0.f), nxui::Color(0.f, 0.f, 0.f, 0.84f));
            if (card.isPlaylist) {
                const nxui::Rect tag{tr.x + 6.f, tr.y + 6.f, 54.f, 18.f};
                ren.drawRoundedRect(tag, nxui::Color(0x10141CD8u), 9.f);
                ren.drawText("ПЛЕЙЛИСТ", {tag.x + 6.f, tag.y + 3.f}, &m_fonts.micro, pal.accentMint);
            }
            ren.drawText(draw::ellipsize(card.title, m_fonts.micro, tr.width - 12.f),
                         {tr.x + 7.f, tr.bottom() - 21.f}, &m_fonts.micro, nxui::Color::white());
            if (sel) {
                ren.drawRoundedRectOutline(tr, pal.accentMint, 14.f, 2.6f);
            } else {
                ren.drawRoundedRectOutline(tr, nxui::Color(1.f, 1.f, 1.f, 0.18f), 14.f, 1.0f);
            }
        }
        ren.drawRect({listBox.x + 12.f, listBox.y + 144.f, listBox.width - 24.f, 1.f}, pal.cardDivider);
        contentTopY += 148.f;
    }

    // Contextual Top Action Banner inside List Box
    if (!showSpeedDial && m_musicTab == 0 && !snap.browsePlaylistId.empty() && !snap.loadingFeed && !snap.browseItems.empty()) {
        m_musicBannerBtnRect = {listBox.x + 10.f, listBox.y + 8.f, listBox.width - 20.f, 38.f};
        ren.drawRoundedRect(m_musicBannerBtnRect, pal.accentMint.withAlpha(0.20f), 14.f);
        ren.drawRoundedRectOutline(m_musicBannerBtnRect, pal.accentMint, 14.f, 1.4f);
        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kBookmark,
                                {m_musicBannerBtnRect.x + 22.f, m_musicBannerBtnRect.center().y}, pal.accentMint, 19.f);
        std::string bTxt = "R3 / касание: сохранить \"" + snap.browseTitle + "\" (" +
                           std::to_string(snap.browseItems.size()) + " тр.) в плейлисты";
        ren.drawText(draw::ellipsize(bTxt, m_fonts.small, m_musicBannerBtnRect.width - 54.f),
                     {m_musicBannerBtnRect.x + 42.f, m_musicBannerBtnRect.center().y - 8.f},
                     &m_fonts.small, pal.textPrimary);
        contentTopY += 48.f;
    } else if (m_musicTab == 1 && !snap.queue.empty()) {
        m_musicBannerBtnRect = {listBox.x + 10.f, listBox.y + 8.f, listBox.width - 20.f, 38.f};
        ren.drawRoundedRect(m_musicBannerBtnRect, pal.accentMint.withAlpha(0.16f), 14.f);
        ren.drawRoundedRectOutline(m_musicBannerBtnRect, pal.accentMint.withAlpha(0.75f), 14.f, 1.2f);
        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kPlaylistAdd,
                                {m_musicBannerBtnRect.x + 22.f, m_musicBannerBtnRect.center().y}, pal.accentMint, 20.f);
        ren.drawText("+ / касание: сохранить очередь (" + std::to_string(snap.queue.size()) + " тр.) как плейлист",
                     {m_musicBannerBtnRect.x + 42.f, m_musicBannerBtnRect.center().y - 8.f},
                     &m_fonts.small, pal.textPrimary);
        contentTopY += 48.f;
    } else if (m_musicTab == 3 && m_musicOpenPlaylist >= 0 &&
               m_musicOpenPlaylist < static_cast<int>(snap.playlists.size())) {
        const auto& pl = snap.playlists[m_musicOpenPlaylist];
        const nxui::Rect bar{listBox.x + 10.f, listBox.y + 8.f, listBox.width - 20.f, 38.f};
        ren.drawRoundedRect(bar, pal.cardSubtle, 14.f);
        m_musicBannerBtnRect = {bar.x, bar.y, 118.f, bar.height};
        ren.drawRoundedRect(m_musicBannerBtnRect, pal.cardDivider, 14.f);
        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kBack,
                                {m_musicBannerBtnRect.x + 20.f, m_musicBannerBtnRect.center().y}, pal.textPrimary, 18.f);
        ren.drawText("B  Назад", {m_musicBannerBtnRect.x + 36.f, m_musicBannerBtnRect.center().y - 8.f},
                     &m_fonts.small, pal.textPrimary);

        std::string plHdr = playlistLabel(pl) + "  (" + std::to_string(pl.tracks.size()) + " тр.)";
        ren.drawText(draw::ellipsize(plHdr, m_fonts.body, bar.width - 260.f),
                     {m_musicBannerBtnRect.right() + 14.f, bar.center().y - 9.5f}, &m_fonts.body, pal.textPrimary);

        m_musicBannerRightBtnRect = {bar.right() - 122.f, bar.y + 3.f, 118.f, bar.height - 6.f};
        ren.drawRoundedRect(m_musicBannerRightBtnRect, pal.accentMint, 16.f);
        const std::string pAll = pl.browseId.empty() ? "Слушать всё" : "Пуск / R: синхр.";
        nxui::Vec2 pasz = m_fonts.micro.measure(pAll);
        ren.drawText(pAll, {m_musicBannerRightBtnRect.center().x - pasz.x * 0.5f,
                            m_musicBannerRightBtnRect.center().y - pasz.y * 0.5f},
                     &m_fonts.micro, nxui::Color::white());
        contentTopY += 48.f;
    }

    const nxui::Rect rowsArea{listBox.x, contentTopY, listBox.width, listBox.bottom() - contentTopY};

    m_musicAccountCancelRect = {};
    for (auto& r : m_musicAccountRowRects) r = {};

    // Render Tab 4 (YouTube Music Account: QR OAuth + Browser Cookie)
    if (m_musicTab == 4) {
        const auto& acc = snap.account;
        if (acc.oauthPolling) {
            // ── Active Google OAuth Device Code + QR Screen (mirrors Discord QR Login!) ──
            const nxui::Rect hdr{rowsArea.x + 14.f, rowsArea.y + 14.f, rowsArea.width - 28.f, 64.f};
            ren.drawRoundedRect(hdr, pal.cardSubtle, 16.f);
            draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kTv,
                                    {hdr.x + 32.f, hdr.center().y}, nxui::Color(0xFF4258FFu), 28.f);
            ren.drawText("Вход в Google TV по QR-коду", {hdr.x + 58.f, hdr.y + 10.f}, &m_fonts.heading, pal.textPrimary);
            ren.drawText("Сканируйте QR-код или откройте google.com/device и введите код ниже",
                         {hdr.x + 58.f, hdr.y + 38.f}, &m_fonts.small, pal.textSecondary);

            if (!acc.qrUrl.empty()) {
                if (acc.qrUrl != m_cachedYtQrUrl) {
                    try {
                        const auto qr = qrcodegen::QrCode::encodeText(acc.qrUrl.c_str(), qrcodegen::QrCode::Ecc::LOW);
                        m_cachedYtQrUrl = acc.qrUrl;
                        m_cachedYtQrSize = qr.getSize();
                        m_cachedYtQrModules.assign(static_cast<size_t>(m_cachedYtQrSize * m_cachedYtQrSize), 0);
                        for (int y = 0; y < m_cachedYtQrSize; ++y)
                            for (int x = 0; x < m_cachedYtQrSize; ++x)
                                m_cachedYtQrModules[static_cast<size_t>(y * m_cachedYtQrSize + x)] = qr.getModule(x, y) ? 1 : 0;
                    } catch (...) {
                        m_cachedYtQrUrl = acc.qrUrl;
                        m_cachedYtQrSize = 0;
                        m_cachedYtQrModules.clear();
                    }
                }
                const float qrBox = 224.f;
                const nxui::Rect qrCard{rowsArea.x + 36.f, hdr.bottom() + 26.f, qrBox + 22.f, qrBox + 22.f};
                draw::drawShadow(ren, qrCard, 18.f, 0.25f);
                ren.drawRoundedRect(qrCard, nxui::Color::white(), 18.f);
                if (m_cachedYtQrSize > 0) {
                    const float cell = qrBox / static_cast<float>(m_cachedYtQrSize);
                    const float ox = qrCard.x + 11.f, oy = qrCard.y + 11.f;
                    for (int y = 0; y < m_cachedYtQrSize; ++y) {
                        for (int x = 0; x < m_cachedYtQrSize; ++x) {
                            if (m_cachedYtQrModules[static_cast<size_t>(y * m_cachedYtQrSize + x)]) {
                                ren.drawRect({ox + x * cell, oy + y * cell, cell + 0.45f, cell + 0.45f},
                                             nxui::Color::black());
                            }
                        }
                    }
                }

                // Right instructions + giant user code pill
                const float rx = qrCard.right() + 28.f;
                const float rw = rowsArea.right() - rx - 24.f;
                ren.drawText("1. Откройте на телефоне:", {rx, qrCard.y + 6.f}, &m_fonts.small, pal.textSecondary);
                ren.drawText(draw::ellipsize(acc.qrUrl, m_fonts.body, rw),
                             {rx, qrCard.y + 28.f}, &m_fonts.body, pal.accentMint);

                ren.drawText("2. Введите код:", {rx, qrCard.y + 68.f}, &m_fonts.small, pal.textSecondary);
                const nxui::Rect codePill{rx, qrCard.y + 92.f, rw, 58.f};
                ren.drawRoundedRect(codePill, pal.accentMint.withAlpha(0.16f), 16.f);
                ren.drawRoundedRectOutline(codePill, pal.accentMint, 16.f, 2.0f);
                nxui::Vec2 csz = m_fonts.title.measure(acc.qrUserCode);
                ren.drawText(acc.qrUserCode,
                             {codePill.center().x - csz.x * 0.5f, codePill.center().y - csz.y * 0.5f - 1.f},
                             &m_fonts.title, pal.textPrimary);

                ren.drawText("Подтвердите вход на телефоне...",
                             {rx, codePill.bottom() + 16.f}, &m_fonts.small, pal.textSecondary);

                m_musicAccountCancelRect = {rx, codePill.bottom() + 48.f, 210.f, 44.f};
                ren.drawRoundedRect(m_musicAccountCancelRect, pal.cardSubtle, 22.f);
                ren.drawRoundedRectOutline(m_musicAccountCancelRect, nxui::Color(0xF25C68FFu), 22.f, 1.5f);
                nxui::Vec2 bsz = m_fonts.small.measure("B / касание: отмена");
                ren.drawText("B / касание: отмена",
                             {m_musicAccountCancelRect.center().x - bsz.x * 0.5f,
                              m_musicAccountCancelRect.center().y - bsz.y * 0.5f},
                             &m_fonts.small, nxui::Color(0xF25C68FFu));
            } else {
                const std::string waitTxt = "Подключение к Google OAuth...";
                nxui::Vec2 wsz = m_fonts.heading.measure(waitTxt);
                ren.drawText(waitTxt, {rowsArea.center().x - wsz.x * 0.5f, rowsArea.center().y - 12.f},
                             &m_fonts.heading, pal.textSecondary);
            }
        } else {
            // ── Header Banner (Signed Out Prompt OR Connected Profile Card) ──
            const nxui::Rect hdr{rowsArea.x + 12.f, rowsArea.y + 10.f, rowsArea.width - 24.f, 78.f};
            if (acc.signedIn) {
                ren.drawRoundedRect(hdr, pal.accentMint.withAlpha(0.12f), 18.f);
                ren.drawRoundedRectOutline(hdr, pal.accentMint.withAlpha(0.80f), 18.f, 1.5f);
                const nxui::Rect av{hdr.x + 14.f, hdr.center().y - 26.f, 52.f, 52.f};
                if (!acc.avatarUrl.empty()) {
                    if (const auto* tex = m_social.getAvatarTexture(acc.avatarUrl)) {
                        draw::drawTextureCoverRounded(ren, tex, av, 26.f);
                    } else {
                        ren.drawRoundedRect(av, nxui::Color(0xFF4258FFu), 26.f);
                        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kPerson, av.center(), nxui::Color::white(), 26.f);
                    }
                } else {
                    ren.drawRoundedRect(av, nxui::Color(0xFF4258FFu), 26.f);
                    draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kPerson, av.center(), nxui::Color::white(), 26.f);
                }
                std::string dispName = acc.accountName.empty() ? "Аккаунт YouTube" : acc.accountName;
                ren.drawText(draw::ellipsize(dispName, m_fonts.heading, hdr.width - 230.f),
                             {av.right() + 14.f, hdr.y + 14.f}, &m_fonts.heading, pal.textPrimary);
                std::string subLine = (acc.mode == switube::YtAuthMode::Cookie)
                    ? "Вход по cookie (лента, отметки и плейлисты)"
                    : "Вход через Google OAuth (отметки и плейлисты)";
                if (!acc.accountHandle.empty()) subLine = acc.accountHandle + "  •  " + subLine;
                ren.drawText(draw::ellipsize(subLine, m_fonts.small, hdr.width - 230.f),
                             {av.right() + 14.f, hdr.y + 44.f}, &m_fonts.small, pal.textSecondary);

                const std::string badge = acc.busy ? "Синхронизация..." : "Подключено";
                nxui::Vec2 bsz = m_fonts.micro.measure(badge);
                const nxui::Rect bp{hdr.right() - bsz.x - 32.f, hdr.center().y - 14.f, bsz.x + 20.f, 28.f};
                ren.drawRoundedRect(bp, pal.accentMint, 14.f);
                ren.drawText(badge, {bp.center().x - bsz.x * 0.5f, bp.center().y - bsz.y * 0.5f},
                             &m_fonts.micro, nxui::Color::white());
            } else {
                ren.drawRoundedRect(hdr, pal.cardSubtle, 18.f);
                ren.drawRoundedRectOutline(hdr, nxui::Color(0xFF425888u), 18.f, 1.3f);
                const nxui::Rect av{hdr.x + 14.f, hdr.center().y - 24.f, 48.f, 48.f};
                ren.drawRoundedRect(av, nxui::Color(0xFF4258FFu), 24.f);
                draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kPerson, av.center(), nxui::Color::white(), 26.f);
                ren.drawText("Подключите YouTube Music",
                             {av.right() + 14.f, hdr.y + 14.f}, &m_fonts.heading, pal.textPrimary);
                ren.drawText("Войдите по QR-коду (Google OAuth) или cookie, чтобы загрузить плейлисты и понравившиеся треки",
                             {av.right() + 14.f, hdr.y + 44.f}, &m_fonts.small, pal.textSecondary);
            }

            struct AcctRow { uint32_t glyph; nxui::Color badgeCol; std::string title; std::string sub; std::string tag; };
            std::vector<AcctRow> rows;
            if (!acc.signedIn) {
                rows = {
                    {draw::icon::kTv, nxui::Color(0xFF4258FFu),
                     "Вход по QR-коду (Google TV OAuth)",
                     acc.oauthClientId.empty()
                         ? "Сканируйте код на телефоне через google.com/device. Нужен TV OAuth Client ID"
                         : "Client ID задан. Нажмите для показа QR-кода и подтвердите вход на телефоне",
                     "QR"},
                    {draw::icon::kCode, pal.badgeSessions,
                     "Ввести Client ID и Secret Google OAuth",
                     acc.oauthClientId.empty()
                         ? "Необязательно: данные OAuth Google Cloud для TVs & Limited Input"
                         : ("Задано: " + draw::ellipsize(acc.oauthClientId, m_fonts.small, 320.f)),
                     acc.oauthClientId.empty() ? "Настроить" : "Изменить"},
                    {draw::icon::kSdStorage, pal.accentMint,
                     "Импорт cookie с SD (yt_cookie.txt)",
                     "Поместите cookie music.youtube.com в /switch/ChrysalisNX/yt_cookie.txt через MTP",
                     "Совет"},
                    {draw::icon::kSave, pal.badgeTime,
                     "Ввести cookie или токен с клавиатуры",
                     "Cookie music.youtube.com должен содержать __Secure-3PAPISID или SAPISID",
                     "Токен"},
                    {draw::icon::kQueueMusic, pal.badgeTrophy,
                     "Импорт плейлиста YouTube по ссылке или ID",
                     "Укажите ссылку на открытый или доступный по ссылке плейлист PL... Вход не нужен",
                     "Ссылка"}
                };
            } else {
                rows = {
                    {draw::icon::kFavorite, nxui::Color(0xFF4258FFu),
                     "Понравившиеся треки YouTube Music",
                     "Синхронизировать отметки с локальным плейлистом «Понравившиеся»",
                     "Синхр."},
                    {draw::icon::kQueueMusic, pal.badgeTrophy,
                     "Синхронизация плейлистов и быстрого доступа",
                     "Загрузить все плейлисты YouTube и обновить быстрый доступ",
                     "Синхр."},
                    {draw::icon::kRefresh, pal.accentMint,
                     "Обновить рекомендации",
                     "Загрузить ленту аккаунта и перейти к обзору",
                     "Главная"},
                    {draw::icon::kBookmark, pal.badgeTime,
                     "Импорт плейлиста YouTube по ссылке или ID",
                     "Вставьте ссылку YouTube / YouTube Music или ID вида PL...",
                     "Ссылка"},
                    {draw::icon::kPower, nxui::Color(0xE04858FFu),
                     "Выйти из аккаунта",
                     "Удалить данные входа YouTube. Локальные плейлисты и скачанные треки сохранятся",
                     "Выйти"}
                };
            }

            const float rowTop = hdr.bottom() + 12.f;
            constexpr float rowH = 66.f;
            for (int i = 0; i < static_cast<int>(rows.size()) && i < 5; ++i) {
                const nxui::Rect r{rowsArea.x + 12.f, rowTop + i * rowH, rowsArea.width - 24.f, rowH - 6.f};
                m_musicAccountRowRects[i] = r;
                const bool sel = (m_musicCursor == i);
                if (sel) {
                    ren.drawRoundedRect(r, pal.accentMint.withAlpha(0.18f), 14.f);
                    ren.drawRoundedRectOutline(r, pal.accentMint, 14.f, 1.6f);
                } else {
                    ren.drawRoundedRect(r, pal.cardSubtle.withAlpha(0.75f), 14.f);
                }
                const nxui::Rect ic{r.x + 10.f, r.center().y - 21.f, 42.f, 42.f};
                ren.drawRoundedRect(ic, rows[i].badgeCol, 12.f);
                draw::drawGlyphCentered(ren, m_fonts.icons, rows[i].glyph, ic.center(), nxui::Color::white(), 22.f);

                ren.drawText(draw::ellipsize(rows[i].title, m_fonts.body, r.width - 148.f),
                             {ic.right() + 14.f, r.y + 8.f}, &m_fonts.body, pal.textPrimary);
                ren.drawText(draw::ellipsize(rows[i].sub, m_fonts.small, r.width - 148.f),
                             {ic.right() + 14.f, r.y + 33.f}, &m_fonts.small, pal.textSecondary);

                nxui::Vec2 tsz = m_fonts.micro.measure(rows[i].tag);
                const nxui::Rect tp{r.right() - tsz.x - 28.f, r.center().y - 12.f, tsz.x + 18.f, 24.f};
                ren.drawRoundedRect(tp, sel ? pal.accentMint : pal.cardDivider, 12.f);
                ren.drawText(rows[i].tag, {tp.center().x - tsz.x * 0.5f, tp.center().y - tsz.y * 0.5f},
                             &m_fonts.micro, sel ? nxui::Color::white() : pal.textSecondary);
            }

            // Bottom inline auth status / error line
            std::string afoot = !acc.authError.empty() ? acc.authError : acc.authStatus;
            if (!afoot.empty()) {
                afoot = draw::ellipsize(afoot, m_fonts.small, rowsArea.width - 36.f);
                ren.drawText(afoot, {rowsArea.x + 18.f, rowsArea.bottom() - 26.f}, &m_fonts.small,
                             !acc.authError.empty() ? nxui::Color(0xF25C68FFu) : pal.accentMint);
            }
        }
    } else if (m_musicTab == 3 && m_musicOpenPlaylist < 0) {
        const int totalRows = 1 + static_cast<int>(snap.playlists.size());
        ren.pushClipRect(rowsArea);
        constexpr float rowH = 66.f;
        const int maxVis = std::max(1, static_cast<int>(rowsArea.height / rowH));
        const int startIdx = std::clamp(m_musicCursor - maxVis + 2, 0, std::max(0, totalRows - maxVis));
        for (int i = 0; i < maxVis + 1; ++i) {
            int idx = startIdx + i;
            if (idx >= totalRows) break;
            const nxui::Rect row{rowsArea.x + 8.f, rowsArea.y + 6.f + i * rowH, rowsArea.width - 16.f, rowH - 6.f};
            const bool sel = (idx == m_musicCursor);

            if (sel) {
                ren.drawRoundedRect(row, pal.accentMint.withAlpha(0.18f), 14.f);
                ren.drawRoundedRectOutline(row, pal.accentMint, 14.f, 1.6f);
            } else if (idx == 0) {
                ren.drawRoundedRect(row, pal.accentMint.withAlpha(0.08f), 14.f);
            }

            const nxui::Rect th{row.x + 8.f, row.center().y - 23.f, 46.f, 46.f};
            if (idx == 0) {
                ren.drawRoundedRect(th, pal.accentMint, 12.f);
                draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kAdd, th.center(), nxui::Color::white(), 26.f);
                ren.drawText("Создать плейлист", {th.right() + 14.f, row.y + 8.f}, &m_fonts.body, pal.accentMint);
                ren.drawText("Дайте плейлисту имя и добавляйте треки кнопкой R3",
                             {th.right() + 14.f, row.y + 33.f}, &m_fonts.small, pal.textSecondary);
            } else {
                const auto& pl = snap.playlists[idx - 1];
                if (!pl.coverUrl.empty()) {
                    if (const auto* tex = m_social.getAvatarTexture(pl.coverUrl)) {
                        draw::drawTextureCoverRounded(ren, tex, th, 10.f);
                    } else {
                        ren.drawRoundedRect(th, pal.badgeTrophy, 10.f);
                        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kQueueMusic, th.center(),
                                                nxui::Color::white(), 24.f);
                    }
                } else {
                    ren.drawRoundedRect(th, pl.id == "liked" ? nxui::Color(0xFF4258FFu) : pal.badgeTrophy, 10.f);
                    draw::drawGlyphCentered(ren, m_fonts.icons,
                                            pl.id == "liked" ? draw::icon::kFavorite : draw::icon::kQueueMusic,
                                            th.center(), nxui::Color::white(), 24.f);
                }

                ren.drawText(draw::ellipsize(playlistLabel(pl), m_fonts.body, row.width - 176.f),
                             {th.right() + 14.f, row.y + 8.f}, &m_fonts.body, pal.textPrimary);
                const int dispCount = std::max<int>(static_cast<int>(pl.tracks.size()), pl.remoteTrackCount);
                std::string sub = std::to_string(dispCount) +
                                  countForm(dispCount, " трек", " трека", " треков") +
                                  (pl.browseId.empty() ? "  •  Мой плейлист" : "  •  Из YouTube");
                ren.drawText(sub, {th.right() + 14.f, row.y + 33.f}, &m_fonts.small, pal.textSecondary);

                const std::string tag = sel && pl.id != "liked" && pl.browseId != "VLLM"
                    ? "A: открыть  •  R3: удалить" : "Открыть";
                nxui::Vec2 tsz = m_fonts.micro.measure(tag);
                ren.drawText(tag, {row.right() - tsz.x - 14.f, row.center().y - tsz.y * 0.5f},
                             &m_fonts.micro, sel ? pal.accentMint : pal.textMuted);
            }
        }
        ren.popClipRect();
    } else {
        const std::vector<switube::YtTrack>* listPtr = &snap.browseItems;
        if (m_musicTab == 1) listPtr = &snap.queue;
        else if (m_musicTab == 2) listPtr = &snap.recent;
        else if (m_musicTab == 3 && m_musicOpenPlaylist >= 0 &&
                 m_musicOpenPlaylist < static_cast<int>(snap.playlists.size())) {
            listPtr = &snap.playlists[m_musicOpenPlaylist].tracks;
        }
        const auto& list = *listPtr;

        if ((m_musicTab == 0 && snap.loadingFeed) || (m_musicTab == 3 && m_musicOpenPlaylist >= 0 && snap.syncingPlaylist && list.empty())) {
            const std::string loadMsg = (m_musicTab == 3) ? "Загрузка плейлиста YouTube..." : "Загрузка YouTube Music...";
            nxui::Vec2 lsz = m_fonts.heading.measure(loadMsg);
            ren.drawText(loadMsg, {rowsArea.center().x - lsz.x * 0.5f, rowsArea.center().y - 10.f},
                         &m_fonts.heading, pal.textSecondary);
        } else if (list.empty()) {
            const char* emptyTitle = (m_musicTab == 0) ? "Треки не загружены"
                                   : (m_musicTab == 1) ? "Очередь пуста"
                                   : (m_musicTab == 2) ? "История пуста"
                                                       : "Плейлист пуст";
            const char* emptySub   = (m_musicTab == 0)
                ? "Найдите трек, исполнителя, саундтрек или загрузите ленту."
                : (m_musicTab == 1)
                    ? "Включите трек в обзоре, истории или плейлистах."
                    : (m_musicTab == 2)
                        ? "Здесь появятся прослушанные треки."
                        : "Добавьте треки из обзора или очереди.";
            const char* emptyHint  = (m_musicTab == 0) ? "Y: поиск   •   R: лента"
                                   : (m_musicTab == 3) ? "R3 на треке — добавить сюда"
                                                       : "L / D-Pad: вкладки";
            const nxui::Rect card{rowsArea.center().x - 240.f, rowsArea.center().y - 102.f, 480.f, 204.f};
            draw::drawEmptyStateCard(ren, m_fonts.body, m_theme, card, emptyTitle, emptySub, emptyHint);
        } else {
            ren.pushClipRect(rowsArea);
            constexpr float rowH = 66.f;
            const int maxVis = std::max(1, static_cast<int>(rowsArea.height / rowH));
            const int startIdx = std::clamp(m_musicCursor - maxVis + 2, 0,
                                            std::max(0, static_cast<int>(list.size()) - maxVis));
            for (int i = 0; i < maxVis + 1; ++i) {
                int idx = startIdx + i;
                if (idx >= static_cast<int>(list.size())) break;
                const auto& tr = list[idx];
                const nxui::Rect row{rowsArea.x + 8.f, rowsArea.y + 6.f + i * rowH, rowsArea.width - 16.f, rowH - 6.f};
                const bool sel = (!m_musicSpeedDialFocused && idx == m_musicCursor);
                const bool isNow = (!snap.current.id.empty() && tr.id == snap.current.id);

                if (sel) {
                    ren.drawRoundedRect(row, pal.accentMint.withAlpha(0.18f), 14.f);
                    ren.drawRoundedRectOutline(row, pal.accentMint, 14.f, 1.6f);
                } else if (isNow) {
                    ren.drawRoundedRect(row, nxui::Color(0xFF425824u), 14.f);
                    ren.drawRoundedRectOutline(row, nxui::Color(0xFF425899u), 14.f, 1.2f);
                }

                // Square Album Thumbnail
                const nxui::Rect th{row.x + 8.f, row.center().y - 23.f, 46.f, 46.f};
                if (const auto* tex = m_social.getAvatarTexture(tr.imageUrl)) {
                    draw::drawTextureCoverRounded(ren, tex, th, 10.f);
                } else {
                    ren.drawRoundedRect(th, tr.isPlaylist ? pal.badgeTime : nxui::Color(0xFF4258CCu), 10.f);
                    draw::drawGlyphCentered(ren, m_fonts.icons,
                                            tr.isPlaylist ? draw::icon::kQueueMusic : draw::icon::kMusic,
                                            th.center(), nxui::Color::white(), 22.f);
                }

                ren.drawText(draw::ellipsize(tr.title, m_fonts.body, row.width - 178.f),
                             {th.right() + 14.f, row.y + 8.f}, &m_fonts.body,
                             isNow ? nxui::Color(0xFF5A70FFu) : pal.textPrimary);

                std::string sub = tr.isPlaylist ? "Плейлист / альбом YouTube  •  R3: сохранить"
                                : (tr.artist.empty() ? "YouTube Music" : tr.artist);
                ren.drawText(draw::ellipsize(sub, m_fonts.small, row.width - 178.f),
                             {th.right() + 14.f, row.y + 33.f}, &m_fonts.small, pal.textSecondary);

                std::string rightTag = isNow ? "ИГРАЮ"
                                     : (tr.isPlaylist ? "ПЛЕЙЛИСТ" : tr.durationStr);
                if (!rightTag.empty()) {
                    nxui::Vec2 rtsz = m_fonts.micro.measure(rightTag);
                    ren.drawText(rightTag, {row.right() - rtsz.x - 14.f, row.center().y - rtsz.y * 0.5f},
                                 &m_fonts.micro, isNow ? pal.accentMint : (tr.isPlaylist ? pal.badgeTime : pal.textMuted));
                }
            }
            ren.popClipRect();
        }
    }

    std::string bottomHint = (m_musicTab == 4)
        ? "A / касание: выбор   •   R: лента   •   L/D-Pad: вкладки   •   B: назад / закрыть"
        : (m_musicTab == 3 && m_musicOpenPlaylist >= 0)
            ? "A: пуск   •   +: в очередь   •   R3: убрать   •   R: синхр. YT   •   B: к плейлистам"
            : (m_musicTab == 3)
                ? "A: открыть / создать   •   R3: удалить   •   L/D-Pad: вкладки   •   B: закрыть"
                : "A: пуск   •   R3: в плейлист   •   +: в очередь   •   Y: поиск   •   R: лента   •   L/D-Pad: вкладки";
    ren.drawText(bottomHint, {rightCard.x + 22.f, rightCard.bottom() - 24.f}, &m_fonts.micro, pal.textMuted);

    // ── Floating "Save to Playlist" Picker Modal ─────────────────────────────
    if (m_playlistPickerOpen) {
        ren.drawRect({0.f, 0.f, kScreenW, kScreenH}, nxui::Color(0.f, 0.f, 0.f, 0.56f));
        const nxui::Rect card{340.f, 120.f, 600.f, 480.f};
        draw::drawShadow(ren, card, 26.f, 0.36f);
        ren.drawRoundedRect(card, pal.cardBg, 26.f);
        ren.drawRoundedRectOutline(card, pal.accentMint, 26.f, 2.0f);

        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kPlaylistAdd,
                                {card.x + 36.f, card.y + 40.f}, pal.accentMint, 28.f);
        ren.drawText("В плейлист", {card.x + 60.f, card.y + 24.f}, &m_fonts.heading, pal.textPrimary);
        std::string trSub = m_playlistPickerTrack.title +
                            (m_playlistPickerTrack.artist.empty() ? "" : ("  •  " + m_playlistPickerTrack.artist));
        ren.drawText(draw::ellipsize(trSub, m_fonts.small, card.width - 84.f),
                     {card.x + 60.f, card.y + 52.f}, &m_fonts.small, pal.textSecondary);
        ren.drawRect({card.x + 22.f, card.y + 84.f, card.width - 44.f, 1.f}, pal.cardDivider);

        const int totalOpts = 1 + static_cast<int>(snap.playlists.size());
        if (m_playlistPickerCacheRev != m_musicSnapRev ||
            m_playlistPickerHasTrack.size() != snap.playlists.size()) {
            m_playlistPickerCacheRev = m_musicSnapRev;
            m_playlistPickerHasTrack.resize(snap.playlists.size(), 0);
            for (size_t pi = 0; pi < snap.playlists.size(); ++pi) {
                m_playlistPickerHasTrack[pi] = playlistHasTrack(snap.playlists[pi], m_playlistPickerTrack.id) ? 1 : 0;
            }
        }
        constexpr float rowH = 54.f;
        const float listTop = card.y + 100.f;
        const int maxVis = 6;
        const int startIdx = std::clamp(m_playlistPickerCursor - maxVis + 2, 0,
                                        std::max(0, totalOpts - maxVis));

        for (int vis = 0; vis < maxVis; ++vis) {
            int opt = startIdx + vis;
            if (opt >= totalOpts) break;
            const nxui::Rect rr{card.x + 22.f, listTop + vis * rowH, card.width - 44.f, rowH - 6.f};
            const bool sel = (opt == m_playlistPickerCursor);

            if (sel) {
                ren.drawRoundedRect(rr, pal.accentMint.withAlpha(0.20f), 14.f);
                ren.drawRoundedRectOutline(rr, pal.accentMint, 14.f, 1.8f);
            } else {
                ren.drawRoundedRect(rr, pal.cardSubtle, 14.f);
            }

            if (opt == 0) {
                draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kAdd,
                                        {rr.x + 26.f, rr.center().y}, pal.accentMint, 22.f);
                ren.drawText("Создать плейлист и сохранить", {rr.x + 50.f, rr.center().y - 9.5f},
                             &m_fonts.body, pal.accentMint);
            } else {
                const auto& pl = snap.playlists[opt - 1];
                const bool hasIt = (static_cast<size_t>(opt - 1) < m_playlistPickerHasTrack.size())
                                       ? (m_playlistPickerHasTrack[static_cast<size_t>(opt - 1)] != 0)
                                       : false;
                draw::drawGlyphCentered(ren, m_fonts.icons,
                                        hasIt ? draw::icon::kPlaylistOk : draw::icon::kQueueMusic,
                                        {rr.x + 26.f, rr.center().y},
                                        hasIt ? pal.accentMint : pal.textSecondary, 22.f);
                ren.drawText(draw::ellipsize(playlistLabel(pl), m_fonts.body, rr.width - 170.f),
                             {rr.x + 50.f, rr.center().y - 9.5f}, &m_fonts.body, pal.textPrimary);
                std::string rightStr = hasIt ? "Сохранено" : (std::to_string(pl.tracks.size()) + " тр.");
                nxui::Vec2 rsz = m_fonts.small.measure(rightStr);
                ren.drawText(rightStr, {rr.right() - rsz.x - 16.f, rr.center().y - rsz.y * 0.5f},
                             &m_fonts.small, hasIt ? pal.accentMint : pal.textSecondary);
            }
        }

        ren.drawText("A / касание: добавить трек   •   B: отмена",
                     {card.x + 28.f, card.bottom() - 28.f}, &m_fonts.micro, pal.textMuted);
    }
}

// ═════════════════════════════════════════════════════════════════════════════
// SPOTIFY CONNECT REMOTE — INPUT & RENDERER
// ═════════════════════════════════════════════════════════════════════════════

void ChrysalisApp::handleSpotifyInput(const NavDirs& nav, float dt) {
    auto& in = app().input();
    m_spotify.refreshSnapshot(m_spotifySnap, m_spotifySnapRev);
    const auto& sp = m_spotifySnap;

    // Right-Stick horizontal smoothly adjusts Spotify active device volume (fractional accumulator, debounced 0.28s)
    if (sp.signedIn && sp.now.active) {
        const float rx = in.rightStickX();
        if (std::abs(rx) > 0.35f) {
            m_spotifyStickVolAccum += rx * dt * 80.f;
            int delta = static_cast<int>(std::trunc(m_spotifyStickVolAccum));
            if (delta != 0) {
                m_spotifyStickVolAccum -= static_cast<float>(delta);
                int curVol = (m_spotifyVolPending >= 0) ? m_spotifyVolPending
                                                        : (sp.now.volume >= 0 ? sp.now.volume : 50);
                int nextVol = std::clamp(curVol + delta, 0, 100);
                if (nextVol != curVol) {
                    m_spotifyVolPending = nextVol;
                    m_spotifyVolSendTimer = 0.28f;
                    app().requestRedraw();
                }
            }
        } else {
            m_spotifyStickVolAccum = 0.f;
        }
    } else {
        m_spotifyStickVolAccum = 0.f;
    }

    if (in.isDown(nxui::Button::B)) {
        if (sp.loginState == SpotifyLoginState::Waiting) {
            m_spotify.cancelQrLogin();
            showToast("Вход в Spotify по QR-коду отменён", 1.8f);
            m_audio.play(SoundId::Back);
        } else {
            m_musicOpen = false;
            m_cfg.save();
            m_audio.play(SoundId::Back);
        }
        return;
    }

    if (in.isDown(nxui::Button::L)) {
        switchMusicService(0);
        return;
    }

    // [Y] Search Spotify tracks (when signed in)
    if (in.isDown(nxui::Button::Y)) {
        if (!sp.signedIn) {
            showToast("Сначала войдите в Spotify", 2.0f);
            return;
        }
        openKeyboard("Поиск треков в Spotify...", [this](const std::string& q) {
            m_spotifyTab = 2;
            m_spotifyCursor = 0;
            m_spotify.requestSearch(q);
            showToast("Поиск в Spotify: " + q, 2.0f);
        });
        return;
    }

    // Transport controls
    if (in.isDown(nxui::Button::X) && sp.signedIn) {
        m_spotify.togglePlayPause();
        m_audio.play(SoundId::Select);
        return;
    }
    if (in.isDown(nxui::Button::ZL) && sp.signedIn) {
        m_spotify.prevTrack();
        m_audio.play(SoundId::Tab);
        return;
    }
    if (in.isDown(nxui::Button::ZR) && sp.signedIn) {
        m_spotify.nextTrack();
        m_audio.play(SoundId::Tab);
        return;
    }
    if (in.isDown(nxui::Button::LStick) && sp.signedIn) {
        m_spotify.cycleRepeat();
        m_audio.play(SoundId::ToggleOn);
        return;
    }
    if (in.isDown(nxui::Button::R) && sp.signedIn) {
        m_spotify.requestRefreshAll();
        showToast("Обновление данных плеера и устройств Spotify...", 1.8f);
        m_audio.play(SoundId::Tab);
        return;
    }

    const bool showQrView = (!sp.signedIn || m_spotifyTab == 4) &&
                            (sp.loginState == SpotifyLoginState::Waiting ||
                             sp.loginState == SpotifyLoginState::Exchanging);
    const bool showAccountMenu = (!sp.signedIn || m_spotifyTab == 4) && !showQrView;

    // Tab switching / QR horizontal button navigation with D-Left / D-Right (V1-M30)
    if (showQrView) {
        if (nav.left && m_spotifyCursor > 0) {
            m_spotifyCursor = 0;
            m_audio.play(SoundId::Move);
            return;
        }
        if (nav.right && m_spotifyCursor < 1) {
            m_spotifyCursor = 1;
            m_audio.play(SoundId::Move);
            return;
        }
    } else if (sp.signedIn) {
        if (nav.right) {
            m_spotifyTab = (m_spotifyTab + 1) % 5;
            m_spotifyCursor = 0;
            m_audio.play(SoundId::Tab);
            return;
        }
        if (nav.left) {
            m_spotifyTab = (m_spotifyTab + 4) % 5;
            m_spotifyCursor = 0;
            m_audio.play(SoundId::Tab);
            return;
        }
    } else {
        m_spotifyTab = 4;
    }

    auto startQrFlow = [this]() {
        std::string err;
        std::string url = m_spotify.beginQrLogin(err);
        if (url.empty()) {
            showToast(err.empty() ? "Не удалось запустить сервер входа Spotify" : err, 2.8f);
        } else {
            m_spotifyTab = 4;
            m_spotifyCursor = 0;
            showToast("Сканируйте QR-код для подключения Spotify", 2.4f);
        }
        m_audio.play(SoundId::Select);
    };

    auto promptClientId = [this, &sp]() {
        openKeyboard("Client ID Spotify (32 шестнадцатеричных знака)...", [this](const std::string& rawCid) {
            std::string cid;
            cid.reserve(rawCid.size());
            for (unsigned char ch : rawCid) {
                if (!std::isspace(ch)) cid.push_back(static_cast<char>(ch));
            }
            if (cid.empty()) return;
            bool validHex = (cid.size() == 32);
            for (unsigned char ch : cid) {
                if (!std::isxdigit(ch)) { validHex = false; break; }
            }
            if (!validHex) {
                showToast("Client ID Spotify должен содержать 32 шестнадцатеричных знака", 2.8f);
                m_audio.play(SoundId::Back);
                return;
            }
            m_spotify.setClientId(cid);
            showToast("Client ID сохранён. Войдите по QR-коду", 2.4f);
        });
        m_kbdText = sp.clientId;
    };

    auto promptCallbackUrl = [this]() {
        openKeyboard("Вставьте URL http://127.0.0.1:8955/callback?code=...", [this](const std::string& raw) {
            if (raw.empty()) return;
            m_spotify.submitCallbackInput(raw);
            showToast("Подключение Spotify...", 2.2f);
        });
    };

    int n = 0;
    if (showQrView) n = 2; // 0 = Paste Callback URL on Switch, 1 = Cancel
    else if (showAccountMenu) n = sp.signedIn ? 4 : 3;
    else if (m_spotifyTab == 0) n = static_cast<int>(sp.playlists.size());
    else if (m_spotifyTab == 1) n = static_cast<int>(sp.recent.size());
    else if (m_spotifyTab == 2) n = static_cast<int>(sp.searchResults.size());
    else if (m_spotifyTab == 3) n = static_cast<int>(sp.devices.size());

    auto activateRow = [&](int idx) {
        if (idx < 0 || idx >= n) return;
        if (showQrView) {
            if (idx == 0) promptCallbackUrl();
            else {
                m_spotify.cancelQrLogin();
                m_audio.play(SoundId::Back);
            }
            return;
        }
        if (showAccountMenu) {
            if (!sp.signedIn) {
                if (idx == 0) startQrFlow();
                else if (idx == 1) promptClientId();
                else if (idx == 2) switchMusicService(0);
            } else {
                if (idx == 0) {
                    m_spotify.requestRefreshAll();
                    showToast("Обновление Spotify...", 1.8f);
                    m_audio.play(SoundId::Select);
                } else if (idx == 1) {
                    startQrFlow();
                } else if (idx == 2) {
                    promptClientId();
                } else if (idx == 3) {
                    m_spotify.signOut();
                    m_spotifyCoverTex = nxui::Texture{};
                    showToast("Вы вышли из Spotify", 2.0f);
                    m_audio.play(SoundId::Back);
                }
            }
            return;
        }
        if (m_spotifyTab == 0) {
            const auto& pl = sp.playlists[idx];
            m_spotify.playContextUri(pl.uri);
            showToast("Играет плейлист: " + pl.name, 2.0f);
            m_audio.play(SoundId::Select);
        } else if (m_spotifyTab == 1) {
            const auto& tr = sp.recent[idx];
            m_spotify.playTrackUri(tr.uri);
            showToast("Играет: " + tr.title, 2.0f);
            m_audio.play(SoundId::Select);
        } else if (m_spotifyTab == 2) {
            const auto& tr = sp.searchResults[idx];
            m_spotify.playTrackUri(tr.uri);
            showToast("Играет: " + tr.title, 2.0f);
            m_audio.play(SoundId::Select);
        } else if (m_spotifyTab == 3) {
            const auto& dev = sp.devices[idx];
            m_spotify.transferToDevice(dev.id);
            showToast("Переключение Spotify на " + dev.name, 2.2f);
            m_audio.play(SoundId::Select);
        }
    };

    if (n > 0) {
        m_spotifyCursor = std::clamp(m_spotifyCursor, 0, n - 1);
        if (nav.up && m_spotifyCursor > 0) {
            --m_spotifyCursor;
            m_audio.play(SoundId::Move);
        } else if (nav.down && m_spotifyCursor + 1 < n) {
            ++m_spotifyCursor;
            m_audio.play(SoundId::Move);
        }
        if (in.isDown(nxui::Button::A)) {
            activateRow(m_spotifyCursor);
            return;
        }
    }

    // Touch controls
    if (in.touchUp() && in.touchDuration() < 0.35f) {
        const float tx = in.touchX(), ty = in.touchY();
        if (m_musicServicePillRects[0].contains(tx, ty)) {
            switchMusicService(0);
            return;
        }
        if (m_musicServicePillRects[1].contains(tx, ty)) {
            switchMusicService(1);
            return;
        }
        if (sp.signedIn && sp.now.active && m_musicVolBarRect.width > 20.f &&
            tx >= m_musicVolBarRect.x - 8.f && tx <= m_musicVolBarRect.right() + 8.f &&
            ty >= m_musicVolBarRect.y - 10.f && ty <= m_musicVolBarRect.bottom() + 10.f) {
            const float trackX = m_musicVolBarRect.x + 9.f;
            const float trackW = std::max(24.f, m_musicVolBarRect.width - 74.f);
            const int nv = std::clamp(static_cast<int>(std::round(((tx - trackX) / trackW) * 100.f)), 0, 100);
            m_spotifyVolPending = -1;
            m_spotify.setVolume(nv);
            m_audio.play(SoundId::SliderUp);
            return;
        }
        if (sp.signedIn && sp.now.active && sp.now.durationMs > 0 && m_musicProgBarRect.width > 10.f &&
            tx >= m_musicProgBarRect.x && tx <= m_musicProgBarRect.right() &&
            ty >= m_musicProgBarRect.y - 12.f && ty <= m_musicProgBarRect.bottom() + 12.f) {
            const float frac = std::clamp((tx - m_musicProgBarRect.x) / m_musicProgBarRect.width, 0.f, 0.99f);
            m_spotify.seekTo(static_cast<uint32_t>(frac * static_cast<float>(sp.now.durationMs)));
            m_audio.play(SoundId::Tab);
            return;
        }
        if (sp.signedIn) {
            if (m_musicTransportRects[0].contains(tx, ty)) { m_spotify.prevTrack(); m_audio.play(SoundId::Tab); return; }
            if (m_musicTransportRects[1].contains(tx, ty)) { m_spotify.togglePlayPause(); m_audio.play(SoundId::Select); return; }
            if (m_musicTransportRects[2].contains(tx, ty)) { m_spotify.nextTrack(); m_audio.play(SoundId::Tab); return; }
            if (m_musicRepBtnRect.contains(tx, ty))       { m_spotify.cycleRepeat(); m_audio.play(SoundId::ToggleOn); return; }
            if (m_musicShuffleBtnRect.contains(tx, ty))   { m_spotify.toggleShuffle(); m_audio.play(SoundId::ToggleOn); return; }
            if (m_musicSaveNowRect.contains(tx, ty))      { m_spotify.requestRefreshAll(); showToast("Обновление Spotify...", 1.6f); m_audio.play(SoundId::Tab); return; }
        }
        // Right search bar tap
        if (sp.signedIn && tx >= 510.f && tx <= 1244.f && ty >= 24.f && ty <= 82.f) {
            openKeyboard("Поиск треков в Spotify...", [this](const std::string& q) {
                m_spotifyTab = 2;
                m_spotifyCursor = 0;
                m_spotify.requestSearch(q);
                showToast("Поиск в Spotify: " + q, 2.0f);
            });
            return;
        }
        for (int t = 0; t < 5; ++t) {
            if (m_spotifyTabRects[t].width > 0.f && m_spotifyTabRects[t].contains(tx, ty)) {
                if (!sp.signedIn && t != 4) {
                    m_spotifyTab = 4;
                    showToast("Сначала войдите в Spotify", 1.8f);
                    m_audio.play(SoundId::Back);
                    return;
                }
                m_spotifyTab = t;
                m_spotifyCursor = 0;
                m_audio.play(SoundId::Tab);
                return;
            }
        }
        if (showQrView || showAccountMenu) {
            for (int r = 0; r < 4; ++r) {
                if (m_spotifyActionRects[r].width > 0.f && m_spotifyActionRects[r].contains(tx, ty)) {
                    m_spotifyCursor = r;
                    activateRow(r);
                    return;
                }
            }
        } else if (n > 0) {
            constexpr int kMaxVis = 7;
            const int startIdx = std::clamp(m_spotifyCursor - kMaxVis + 2, 0, std::max(0, n - kMaxVis));
            for (int v = 0; v < kMaxVis; ++v) {
                if (m_spotifyRowRects[v].width > 0.f && m_spotifyRowRects[v].contains(tx, ty)) {
                    const int idx = startIdx + v;
                    if (idx >= 0 && idx < n) {
                        m_spotifyCursor = idx;
                        activateRow(idx);
                    }
                    return;
                }
            }
        }
    }
}

void ChrysalisApp::renderSpotifyOverlay(nxui::Renderer& ren) {
    const auto& pal = m_theme.palette();
    m_spotify.refreshSnapshot(m_spotifySnap, m_spotifySnapRev);
    const auto& sp = m_spotifySnap;
    const nxui::Color spGreen(0x1ED760FFu);

    ren.drawRect({0.f, 0.f, kScreenW, kScreenH}, nxui::Color(0.f, 0.f, 0.f, 0.54f * m_musicSlide));
    const float offset = (1.f - m_musicSlide) * 140.f;

    // ── Left Card: Spotify Connect Now Playing & Remote Controls ──────────────
    const nxui::Rect leftCard{20.f - offset, 18.f, 456.f, kScreenH - 36.f};
    draw::drawShadow(ren, leftCard, 28.f, 0.32f * m_musicSlide);
    ren.drawRoundedRect(leftCard, pal.cardBg, 28.f);
    ren.drawRoundedRectOutline(leftCard, spGreen.withAlpha(0.75f), 28.f, 1.5f);

    drawMusicServiceSwitcher(ren, leftCard);
    std::string badge = !sp.signedIn ? "Нужен Premium"
                      : (sp.now.active ? (sp.now.playing ? "Играю" : "Пауза") : "Подключено");
    nxui::Vec2 bsz = m_fonts.micro.measure(badge);
    const nxui::Rect bPill{leftCard.right() - bsz.x - 36.f, leftCard.y + 22.f, bsz.x + 20.f, 26.f};
    const nxui::Color spAmber(0xF5B942FFu);
    ren.drawRoundedRect(bPill,
                        !sp.signedIn ? spAmber.withAlpha(0.18f)
                                     : ((sp.now.playing) ? spGreen.withAlpha(0.24f) : pal.cardSubtle),
                        13.f);
    ren.drawText(badge, {bPill.center().x - bsz.x * 0.5f, bPill.center().y - bsz.y * 0.5f},
                 &m_fonts.micro,
                 !sp.signedIn ? spAmber : ((sp.now.playing) ? spGreen : pal.textMuted));

    // Album Art
    const float artSz = 196.f;
    const nxui::Rect artRect{leftCard.center().x - artSz * 0.5f, leftCard.y + 64.f, artSz, artSz};
    draw::drawShadow(ren, artRect, 24.f, 0.28f);
    if (m_spotifyCoverTex.valid() && sp.signedIn && sp.now.active) {
        draw::drawTextureCoverRounded(ren, &m_spotifyCoverTex, artRect, 22.f);
    } else {
        ren.drawGradientRect(artRect, nxui::Color(0x1ED760DDu), nxui::Color(0x0E3A24EEu));
        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kMusic, artRect.center(),
                                nxui::Color::white(), 60.f);
    }
    ren.drawRoundedRectOutline(artRect, spGreen.withAlpha(0.45f), 22.f, 1.5f);

    // Track Title, Artist & Active Connect Device pill
    float infoY = artRect.bottom() + 14.f;
    std::string title = !sp.signedIn ? "Подключить Spotify"
                      : (sp.now.active && !sp.now.track.empty() ? sp.now.track : "Ничего не играет");
    std::string artist = !sp.signedIn ? "Для прослушивания нужен Spotify Premium"
                       : (sp.now.active && !sp.now.artist.empty()
                              ? sp.now.artist
                              : "Запустите Spotify на телефоне, ПК или колонке");
    title  = draw::ellipsize(title, m_fonts.heading, leftCard.width - 48.f);
    artist = draw::ellipsize(artist, m_fonts.small, leftCard.width - 48.f);
    nxui::Vec2 tsz = m_fonts.heading.measure(title);
    nxui::Vec2 asz = m_fonts.small.measure(artist);
    ren.drawText(title, {leftCard.center().x - tsz.x * 0.5f, infoY}, &m_fonts.heading, pal.textPrimary);
    ren.drawText(artist, {leftCard.center().x - asz.x * 0.5f, infoY + 27.f}, &m_fonts.small,
                 !sp.signedIn ? spAmber : pal.textSecondary);

    // Device pill
    std::string devText = (sp.now.active && !sp.now.deviceName.empty())
                              ? ("Spotify Connect • " + sp.now.deviceName)
                              : "Spotify Connect • Нужен Premium (YT Music бесплатно)";
    devText = draw::ellipsize(devText, m_fonts.micro, leftCard.width - 68.f);
    nxui::Vec2 dvsz = m_fonts.micro.measure(devText);
    const nxui::Rect devPill{leftCard.center().x - (dvsz.x + 30.f) * 0.5f, infoY + 52.f, dvsz.x + 30.f, 24.f};
    ren.drawRoundedRect(devPill, sp.now.active ? spGreen.withAlpha(0.16f) : pal.cardSubtle, 12.f);
    draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kCast,
                            {devPill.x + 13.f, devPill.center().y}, sp.now.active ? spGreen : pal.textMuted, 14.f);
    ren.drawText(devText, {devPill.x + 24.f, devPill.center().y - dvsz.y * 0.5f - 0.5f},
                 &m_fonts.micro, sp.now.active ? spGreen : pal.textMuted);

    // Smoothly interpolated Progress Bar (touchable to seek)
    const float barY = devPill.bottom() + 18.f;
    const nxui::Rect progBg{leftCard.x + 28.f, barY, leftCard.width - 56.f, 8.f};
    m_musicProgBarRect = progBg;
    ren.drawRoundedRect(progBg, pal.cardSubtle, 4.f);
    const uint32_t curMs = sp.now.interpolatedProgressMs(SpotifyService::steadyNowMs());
    const float frac = (sp.now.active && sp.now.durationMs > 0)
                           ? std::clamp(static_cast<float>(curMs) / static_cast<float>(sp.now.durationMs), 0.f, 1.f)
                           : 0.f;
    if (frac > 0.005f) {
        const float fw = std::max(8.f, progBg.width * frac);
        ren.drawRoundedRect({progBg.x, progBg.y, fw, progBg.height}, spGreen, 4.f);
        ren.drawCircle({progBg.x + fw, progBg.center().y}, 6.5f, nxui::Color::white());
        ren.drawCircle({progBg.x + fw, progBg.center().y}, 4.5f, spGreen);
    }
    ren.drawText(fmtMs(curMs), {progBg.x, progBg.bottom() + 8.f}, &m_fonts.micro, pal.textMuted);
    const std::string durStr = fmtMs(sp.now.durationMs);
    nxui::Vec2 dsz = m_fonts.micro.measure(durStr);
    ren.drawText(durStr, {progBg.right() - dsz.x, progBg.bottom() + 8.f}, &m_fonts.micro, pal.textMuted);

    // Transport Row: ZL Prev | X Play/Pause | ZR Next
    const float ctrlY = progBg.bottom() + 30.f;
    const float btnW = (leftCard.width - 76.f) / 3.f;
    const char* labels[3] = {
        "ZL  Назад",
        (sp.now.active && sp.now.playing) ? "X  Пауза" : "X  Пуск",
        "ZR  Далее",
    };
    for (int i = 0; i < 3; ++i) {
        const nxui::Rect br{leftCard.x + 28.f + i * (btnW + 10.f), ctrlY, btnW, 44.f};
        m_musicTransportRects[i] = br;
        ren.drawRoundedRect(br, (i == 1) ? spGreen : pal.cardSubtle, 22.f);
        nxui::Vec2 lsz = m_fonts.small.measure(labels[i]);
        ren.drawText(labels[i], {br.center().x - lsz.x * 0.5f, br.center().y - lsz.y * 0.5f - 0.5f},
                     &m_fonts.small, (i == 1) ? nxui::Color(0x07130BFFu) : pal.textPrimary);
    }

    // Secondary Row: L3 Repeat | Shuffle | R Refresh
    const float secY = ctrlY + 54.f;
    const float secW = (leftCard.width - 72.f) / 3.f;
    m_musicRepBtnRect     = {leftCard.x + 28.f, secY, secW, 38.f};
    m_musicShuffleBtnRect = {m_musicRepBtnRect.right() + 8.f, secY, secW, 38.f};
    m_musicSaveNowRect    = {m_musicShuffleBtnRect.right() + 8.f, secY, secW, 38.f};

    const bool repOn = sp.now.repeat > 0;
    ren.drawRoundedRect(m_musicRepBtnRect, repOn ? spGreen.withAlpha(0.20f) : pal.cardSubtle, 19.f);
    ren.drawRoundedRectOutline(m_musicRepBtnRect, repOn ? spGreen : pal.cardDivider, 19.f, repOn ? 1.5f : 1.0f);
    draw::drawGlyphCentered(ren, m_fonts.icons,
                            sp.now.repeat == 2 ? draw::icon::kRepeatOne : draw::icon::kRepeat,
                            {m_musicRepBtnRect.x + 17.f, m_musicRepBtnRect.center().y},
                            repOn ? spGreen : pal.textSecondary, 16.f);
    const char* repTxt = (sp.now.repeat == 2) ? "Повт.: 1" : (sp.now.repeat == 1 ? "Повт.: все" : "Без повт.");
    ren.drawText(repTxt, {m_musicRepBtnRect.x + 31.f, m_musicRepBtnRect.center().y - 7.5f},
                 &m_fonts.small, repOn ? spGreen : pal.textSecondary);

    const bool shufOn = sp.now.shuffle;
    ren.drawRoundedRect(m_musicShuffleBtnRect, shufOn ? spGreen.withAlpha(0.20f) : pal.cardSubtle, 19.f);
    ren.drawRoundedRectOutline(m_musicShuffleBtnRect, shufOn ? spGreen : pal.cardDivider, 19.f, shufOn ? 1.5f : 1.0f);
    draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kShuffle,
                            {m_musicShuffleBtnRect.x + 18.f, m_musicShuffleBtnRect.center().y},
                            shufOn ? spGreen : pal.textSecondary, 16.f);
    ren.drawText(shufOn ? "Случайно" : "Перемешать",
                 {m_musicShuffleBtnRect.x + 33.f, m_musicShuffleBtnRect.center().y - 7.5f},
                 &m_fonts.small, shufOn ? spGreen : pal.textSecondary);

    ren.drawRoundedRect(m_musicSaveNowRect, pal.cardSubtle, 19.f);
    ren.drawRoundedRectOutline(m_musicSaveNowRect, pal.cardDivider, 19.f, 1.0f);
    draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kRefresh,
                            {m_musicSaveNowRect.x + 18.f, m_musicSaveNowRect.center().y}, spGreen, 16.f);
    ren.drawText("R Синхр.", {m_musicSaveNowRect.x + 33.f, m_musicSaveNowRect.center().y - 7.5f},
                 &m_fonts.small, pal.textPrimary);

    // Device Volume Slider (R-Stick / touch -> active Spotify Connect device volume)
    const float volY = secY + 50.f;
    const nxui::Rect volCard{leftCard.x + 28.f, volY, leftCard.width - 56.f, 36.f};
    ren.drawRoundedRect(volCard, pal.cardSubtle.withAlpha(0.72f), 18.f);
    draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kVolume,
                            {volCard.x + 18.f, volCard.center().y}, spGreen, 17.f);
    ren.drawText("Устройство", {volCard.x + 32.f, volCard.center().y - 7.5f}, &m_fonts.micro, pal.textSecondary);
    m_musicVolBarRect = {volCard.x + 80.f, volCard.y + 4.f, volCard.width - 88.f, volCard.height - 8.f};
    const int dispVol = (m_spotifyVolPending >= 0) ? m_spotifyVolPending
                                                   : (sp.now.volume >= 0 ? sp.now.volume : 50);
    draw::drawSliderBar(ren, m_fonts.micro, m_theme, m_musicVolBarRect,
                        static_cast<float>(dispVol) / 100.f, nullptr, false);

    // Footer status / error
    std::string foot = !sp.errorText.empty() ? sp.errorText
                     : (!sp.statusText.empty() ? sp.statusText
                     : "L: YT Music  •  R-стик: громкость устройства  •  B: скрыть");
    foot = draw::ellipsize(foot, m_fonts.micro, leftCard.width - 40.f);
    nxui::Vec2 fsz = m_fonts.micro.measure(foot);
    ren.drawText(foot, {leftCard.center().x - fsz.x * 0.5f, leftCard.bottom() - 22.f},
                 &m_fonts.micro, !sp.errorText.empty() ? nxui::Color(0xF25C68FFu) : pal.textMuted);

    // ── Right Card: Playlists, Recent, Search, Devices & Account / QR Sign In ─
    const nxui::Rect rightCard{492.f + offset, 18.f, 768.f, kScreenH - 36.f};
    draw::drawShadow(ren, rightCard, 28.f, 0.32f * m_musicSlide);
    ren.drawRoundedRect(rightCard, pal.cardBg, 28.f);
    ren.drawRoundedRectOutline(rightCard, pal.surfacePillBorder, 28.f, 1.4f);

    // Top Search Pill
    const nxui::Rect searchPill{rightCard.x + 18.f, rightCard.y + 16.f, rightCard.width - 36.f, 48.f};
    ren.drawRoundedRect(searchPill, pal.cardSubtle, 24.f);
    ren.drawRoundedRectOutline(searchPill, pal.cardDivider, 24.f, 1.2f);
    draw::drawButtonChip(ren, searchPill.x + 14.f, searchPill.center().y, "Y", pal, m_fonts);
    std::string spSearchLbl = sp.searchQuery.empty()
                                  ? "Поиск треков Spotify для активного устройства..."
                                  : ("Поиск Spotify: " + sp.searchQuery);
    ren.drawText(draw::ellipsize(spSearchLbl, m_fonts.body, searchPill.width - 76.f),
                 {searchPill.x + 52.f, searchPill.center().y - 9.5f}, &m_fonts.body, pal.textSecondary);

    // 5-Tab Switcher
    const float tabY = searchPill.bottom() + 12.f;
    const float tabX0 = rightCard.x + 18.f;
    const float tabW = (rightCard.width - 36.f - 4.f * 8.f) / 5.f;
    const std::string tabNames[5] = {
        "Плейлисты (" + std::to_string(sp.playlists.size()) + ")",
        "Недавние (" + std::to_string(sp.recent.size()) + ")",
        "Поиск (" + std::to_string(sp.searchResults.size()) + ")",
        "Устройства (" + std::to_string(sp.devices.size()) + ")",
        sp.signedIn ? "Подключено" : "Войти",
    };
    for (int t = 0; t < 5; ++t) {
        m_spotifyTabRects[t] = {tabX0 + t * (tabW + 8.f), tabY, tabW, 38.f};
        const bool act = (m_spotifyTab == t);
        ren.drawRoundedRect(m_spotifyTabRects[t], act ? spGreen : pal.cardSubtle, 19.f);
        if (!act && t == 4 && sp.signedIn) {
            ren.drawRoundedRectOutline(m_spotifyTabRects[t], spGreen.withAlpha(0.65f), 19.f, 1.2f);
        }
        std::string ell = draw::ellipsize(tabNames[t], m_fonts.small, tabW - 16.f);
        nxui::Vec2 tms = m_fonts.small.measure(ell);
        ren.drawText(ell, {m_spotifyTabRects[t].center().x - tms.x * 0.5f,
                           m_spotifyTabRects[t].center().y - tms.y * 0.5f - 0.5f},
                     &m_fonts.small, act ? nxui::Color(0x07130BFFu) : pal.textPrimary);
    }

    const nxui::Rect listBox{rightCard.x + 18.f, tabY + 48.f, rightCard.width - 36.f, rightCard.height - 160.f};
    ren.drawRoundedRect(listBox, pal.isDark ? nxui::Color(0x1B1E24FFu) : nxui::Color(0xF5F7FAFFu), 20.f);
    ren.drawRoundedRectOutline(listBox, pal.cardDivider, 20.f, 1.f);

    for (auto& r : m_spotifyRowRects) r = {};
    for (auto& r : m_spotifyActionRects) r = {};

    const bool showQrView = (!sp.signedIn || m_spotifyTab == 4) &&
                            (sp.loginState == SpotifyLoginState::Waiting ||
                             sp.loginState == SpotifyLoginState::Exchanging);
    const bool showAccountMenu = (!sp.signedIn || m_spotifyTab == 4) && !showQrView;

    if (showQrView) {
        // Encode QR once per URL
        if (!sp.loginUrl.empty() && sp.loginUrl != m_cachedSpQrUrl) {
            m_cachedSpQrUrl = sp.loginUrl;
            m_cachedSpQrModules.clear();
            m_cachedSpQrSize = 0;
            try {
                auto qr = qrcodegen::QrCode::encodeText(sp.loginUrl.c_str(), qrcodegen::QrCode::Ecc::LOW);
                m_cachedSpQrSize = qr.getSize();
                m_cachedSpQrModules.resize(static_cast<size_t>(m_cachedSpQrSize * m_cachedSpQrSize), 0);
                for (int y = 0; y < m_cachedSpQrSize; ++y) {
                    for (int x = 0; x < m_cachedSpQrSize; ++x) {
                        m_cachedSpQrModules[static_cast<size_t>(y * m_cachedSpQrSize + x)] =
                            qr.getModule(x, y) ? 1 : 0;
                    }
                }
            } catch (...) {}
        }

        const nxui::Rect qrBox{listBox.x + 24.f, listBox.y + 34.f, 224.f, 224.f};
        ren.drawRoundedRect(qrBox, nxui::Color::white(), 16.f);
        if (m_cachedSpQrSize > 0) {
            const float pad = 14.f;
            const float cell = (qrBox.width - pad * 2.f) / static_cast<float>(m_cachedSpQrSize);
            for (int y = 0; y < m_cachedSpQrSize; ++y) {
                for (int x = 0; x < m_cachedSpQrSize; ++x) {
                    if (m_cachedSpQrModules[static_cast<size_t>(y * m_cachedSpQrSize + x)]) {
                        ren.drawRect({qrBox.x + pad + x * cell, qrBox.y + pad + y * cell,
                                      cell + 0.35f, cell + 0.35f},
                                     nxui::Color(0x0B0F14FFu));
                    }
                }
            }
        }

        const float rx = qrBox.right() + 24.f;
        const float rw = listBox.right() - rx - 20.f;
        ren.drawText("Сканируйте код в той же сети Wi-Fi", {rx, listBox.y + 32.f}, &m_fonts.heading, spGreen);
        ren.drawText(draw::ellipsize(sp.loginUrl, m_fonts.body, rw), {rx, listBox.y + 66.f}, &m_fonts.body, pal.textPrimary);
        ren.drawText("1. Откройте developer.spotify.com/dashboard → Create App", {rx, listBox.y + 106.f}, &m_fonts.small, pal.textSecondary);
        ren.drawText("2. Укажите Redirect URI: http://127.0.0.1:8955/callback", {rx, listBox.y + 130.f}, &m_fonts.small, pal.accentMint);
        ren.drawText("3. На телефоне: Client ID → разрешить → вставить URL", {rx, listBox.y + 154.f}, &m_fonts.small, pal.textSecondary);
        ren.drawText("Для управления нужен Spotify Premium. Free — только просмотр.", {rx, listBox.y + 180.f}, &m_fonts.small, spAmber);
        if (!sp.loginStatus.empty()) {
            ren.drawText(draw::ellipsize(sp.loginStatus, m_fonts.small, rw),
                         {rx, listBox.y + 206.f}, &m_fonts.small, spGreen);
        }
        if (!sp.loginError.empty()) {
            ren.drawText(draw::ellipsize(sp.loginError, m_fonts.small, rw),
                         {rx, listBox.y + 230.f}, &m_fonts.small, nxui::Color(0xF25C68FFu));
        }

        const char* actLbls[2] = {"Вставить URL ответа на Switch", "Отменить вход по QR-коду"};
        for (int i = 0; i < 2; ++i) {
            const nxui::Rect br{listBox.x + 24.f + i * 336.f, listBox.bottom() - 70.f, 320.f, 46.f};
            m_spotifyActionRects[i] = br;
            const bool sel = (m_spotifyCursor == i);
            ren.drawRoundedRect(br, sel ? spGreen.withAlpha(0.22f) : pal.cardSubtle, 16.f);
            ren.drawRoundedRectOutline(br, sel ? spGreen : pal.cardDivider, 16.f, sel ? 1.8f : 1.0f);
            nxui::Vec2 lsz = m_fonts.small.measure(actLbls[i]);
            ren.drawText(actLbls[i], {br.center().x - lsz.x * 0.5f, br.center().y - lsz.y * 0.5f},
                         &m_fonts.small, sel ? spGreen : pal.textPrimary);
        }
    } else if (showAccountMenu) {
        const float px = listBox.x + 22.f;
        const float pw = listBox.width - 44.f;
        ren.drawText(sp.signedIn ? "Spotify Connect — вход выполнен" : "Подключить Spotify (нужен Premium)",
                     {px, listBox.y + 20.f}, &m_fonts.heading, sp.signedIn ? spGreen : pal.textPrimary);
        std::string sub = sp.signedIn
            ? ("Управление Spotify Connect (нужен Premium) • Client ID: " +
               (sp.clientId.size() >= 8 ? (sp.clientId.substr(0, 8) + "...") : sp.clientId))
            : "Spotify Free разрешает только просмотр, управление недоступно.";
        ren.drawText(draw::ellipsize(sub, m_fonts.small, pw), {px, listBox.y + 52.f}, &m_fonts.small,
                     sp.signedIn ? pal.textSecondary : spAmber);
        if (!sp.loginError.empty()) {
            ren.drawText(draw::ellipsize(sp.loginError, m_fonts.small, pw),
                         {px, listBox.y + 76.f}, &m_fonts.small, nxui::Color(0xF25C68FFu));
        } else if (!sp.signedIn) {
            ren.drawText(draw::ellipsize("Нажмите L для бесплатного прослушивания в YouTube Music", m_fonts.small, pw),
                         {px, listBox.y + 76.f}, &m_fonts.small, pal.textSecondary);
        }

        struct ActRow { const char* title; const char* desc; uint32_t glyph; };
        std::vector<ActRow> rows;
        if (!sp.signedIn) {
            rows.push_back({"Войти по QR-коду с телефона", "Открыть локальную страницу Switch (порт 8955) для настройки Spotify PKCE", draw::icon::kCast});
            rows.push_back({"Ввести Client ID Spotify на Switch", sp.clientId.empty() ? "Не задан (32 знака с developer.spotify.com/dashboard)" : "Client ID сохранён. Нажмите для изменения", draw::icon::kKey});
            rows.push_back({"Перейти в YouTube Music", "Бесплатное прослушивание и скачивание на консоль без DRM", draw::icon::kMusic});
        } else {
            rows.push_back({"Обновить плеер, плейлисты и устройства", "Синхронизировать данные Spotify Connect", draw::icon::kRefresh});
            rows.push_back({"Снова войти по QR-коду", "Повторите вход Spotify PKCE после изменения разрешений", draw::icon::kCast});
            rows.push_back({"Изменить Client ID Spotify", "Обновить Client ID приложения Spotify Developer", draw::icon::kKey});
            rows.push_back({"Выйти из Spotify", "Удалить токены из sdmc:/switch/ChrysalisNX/spotify.json", draw::icon::kClose});
        }

        const float rowY0 = listBox.y + 108.f;
        for (size_t i = 0; i < rows.size() && i < 4; ++i) {
            const nxui::Rect rr{px, rowY0 + static_cast<float>(i) * 76.f, pw, 66.f};
            m_spotifyActionRects[i] = rr;
            const bool sel = (m_spotifyCursor == static_cast<int>(i));
            ren.drawRoundedRect(rr, sel ? spGreen.withAlpha(0.18f) : pal.cardBg, 16.f);
            ren.drawRoundedRectOutline(rr, sel ? spGreen : pal.cardDivider, 16.f, sel ? 1.8f : 1.0f);
            draw::drawGlyphCentered(ren, m_fonts.icons, rows[i].glyph,
                                    {rr.x + 28.f, rr.center().y}, sel ? spGreen : pal.textSecondary, 24.f);
            ren.drawText(rows[i].title, {rr.x + 56.f, rr.y + 12.f}, &m_fonts.body, pal.textPrimary);
            ren.drawText(draw::ellipsize(rows[i].desc, m_fonts.small, rr.width - 74.f),
                         {rr.x + 56.f, rr.y + 38.f}, &m_fonts.small, pal.textMuted);
        }
    } else {
        // Tab 0: Playlists | Tab 1: Recent | Tab 2: Search | Tab 3: Devices
        int total = 0;
        if (m_spotifyTab == 0) total = static_cast<int>(sp.playlists.size());
        else if (m_spotifyTab == 1) total = static_cast<int>(sp.recent.size());
        else if (m_spotifyTab == 2) total = static_cast<int>(sp.searchResults.size());
        else if (m_spotifyTab == 3) total = static_cast<int>(sp.devices.size());

        if (total == 0) {
            const char* titleTxt = (m_spotifyTab == 0) ? (sp.libraryLoading ? "Загрузка плейлистов..." : "Плейлистов пока нет")
                                 : (m_spotifyTab == 1) ? (sp.libraryLoading ? "Загрузка истории..." : "История пуста")
                                 : (m_spotifyTab == 2) ? (sp.searchLoading ? "Поиск в Spotify..." : "Поиск в Spotify")
                                                       : "Устройства Spotify не найдены";
            const char* bodyTxt  = (m_spotifyTab == 2) ? "Нажмите Y или коснитесь строки поиска вверху."
                                 : (m_spotifyTab == 3) ? "Откройте Spotify на телефоне, ПК или колонке и нажмите R."
                                                       : "Нажмите R для синхронизации со Spotify.";
            draw::drawEmptyStateCard(ren, m_fonts.body, m_theme,
                                     {listBox.x + 54.f, listBox.y + 96.f, listBox.width - 108.f, 220.f},
                                     titleTxt, bodyTxt, "R  Обновить");
        } else {
            constexpr int kMaxVis = 7;
            constexpr float rowH = 68.f;
            const int startIdx = std::clamp(m_spotifyCursor - kMaxVis + 2, 0, std::max(0, total - kMaxVis));
            for (int v = 0; v < kMaxVis; ++v) {
                const int idx = startIdx + v;
                if (idx >= total) break;
                const nxui::Rect rr{listBox.x + 12.f, listBox.y + 12.f + v * rowH, listBox.width - 24.f, rowH - 8.f};
                m_spotifyRowRects[v] = rr;
                const bool sel = (idx == m_spotifyCursor);

                ren.drawRoundedRect(rr, sel ? spGreen.withAlpha(0.18f) : pal.cardBg.withAlpha(0.86f), 14.f);
                ren.drawRoundedRectOutline(rr, sel ? spGreen : pal.cardDivider, 14.f, sel ? 1.8f : 1.0f);

                std::string mainLbl, subLbl, rightLbl;
                uint32_t glyph = draw::icon::kMusic;
                bool activeMark = false;
                if (m_spotifyTab == 0) {
                    const auto& pl = sp.playlists[idx];
                    mainLbl = pl.name;
                    subLbl  = pl.owner.empty() ? "Плейлист Spotify" : ("Автор: " + pl.owner);
                    rightLbl = std::to_string(pl.trackCount) + " тр.";
                    glyph = draw::icon::kQueueMusic;
                } else if (m_spotifyTab == 1 || m_spotifyTab == 2) {
                    const auto& tr = (m_spotifyTab == 1) ? sp.recent[idx] : sp.searchResults[idx];
                    mainLbl = tr.title;
                    subLbl  = tr.artist + (tr.album.empty() ? "" : ("  •  " + tr.album));
                    rightLbl = fmtMs(tr.durationMs);
                } else {
                    const auto& dev = sp.devices[idx];
                    mainLbl = dev.name;
                    subLbl  = dev.type.empty() ? "Устройство Spotify Connect" : dev.type;
                    rightLbl = dev.active ? "Активно" : (dev.volume >= 0 ? (std::to_string(dev.volume) + "%") : "Выбрать");
                    glyph = draw::icon::kCast;
                    activeMark = dev.active;
                }

                draw::drawGlyphCentered(ren, m_fonts.icons, glyph,
                                        {rr.x + 26.f, rr.center().y},
                                        (sel || activeMark) ? spGreen : pal.textSecondary, 22.f);
                ren.drawText(draw::ellipsize(mainLbl, m_fonts.body, rr.width - 170.f),
                             {rr.x + 52.f, rr.y + 10.f}, &m_fonts.body, pal.textPrimary);
                ren.drawText(draw::ellipsize(subLbl, m_fonts.small, rr.width - 170.f),
                             {rr.x + 52.f, rr.y + 34.f}, &m_fonts.small, pal.textSecondary);
                nxui::Vec2 rsz = m_fonts.small.measure(rightLbl);
                ren.drawText(rightLbl, {rr.right() - rsz.x - 16.f, rr.center().y - rsz.y * 0.5f},
                             &m_fonts.small, activeMark ? spGreen : pal.textMuted);
            }
        }
    }

    // Bottom hint strip
    ren.drawText("A / касание: пуск или смена устройства   •   ←/→: вкладки   •   L: YT Music   •   Y: поиск",
                 {rightCard.x + 24.f, rightCard.bottom() - 26.f}, &m_fonts.micro, pal.textMuted);
}

} // namespace chrysalis
