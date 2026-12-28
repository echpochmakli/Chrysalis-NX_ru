#include <nxui/Application.hpp>
#include <nxui/Activity.hpp>
#include <nxui/core/Animation.hpp>
#include <nxui/core/GpuDevice.hpp>
#include <nxui/core/Renderer.hpp>
#include <nxui/core/Input.hpp>
#include <nxui/focus/FocusManager.hpp>
#include <switch.h>
#include <algorithm>
#include <cmath>
#include <exception>
#include <new>

namespace nxui {

namespace {

constexpr float    kIdleCalmSec        = 2.5f;   // > 2.5s quiet → ~20 Hz software-paced (swapInterval stays 1)
constexpr float    kIdleDeepSec        = 25.f;   // > 25s quiet  → ~0.1 Hz fallback present, ~20 Hz poll (wakes on requestRedraw)
constexpr float    kDeepIdlePresentSec = 10.0f;  // fallback periodic refresh in Deep Idle (events wake immediately via requestRedraw)
constexpr uint64_t kDeepIdlePollNs     = 50'000'000ULL; // ~20 Hz responsive input/update poll in Deep Idle
constexpr uint64_t kCalmFrameNs        = 16'666'667ULL; // 1 vblank (~16.67 ms) for CardsNX software Calm pacing

constexpr uint64_t kAsleepTickNs     = 50'000'000ULL;
constexpr uint64_t kAsleepMaxWaitNs  = 500'000'000ULL;
constexpr uint64_t kAsleepInstantNs  = 1'000'000ULL;
constexpr int      kAsleepInstantMax = 3;

// Daemon messages (the wake notification among them) arrive as interactive
// in-data; the system signals this event while one is waiting and clears it
// once the activity has popped the last one.
Event g_inDataEvent{};
bool  g_inDataEventTried = false;
bool  g_inDataEventOk = false;
int   g_inDataInstantCount = 0;

// Park the asleep loop until the next daemon message instead of waking 20
// times a second. Falls back to the 50 ms tick when the event is unavailable
// (not a library applet) or keeps returning at once with nothing popped.
void waitWhileAsleep() {
    if (!g_inDataEventTried) {
        g_inDataEventTried = true;
        g_inDataEventOk = appletGetAppletType() == AppletType_LibraryApplet
            && R_SUCCEEDED(appletGetPopInteractiveInDataEvent(&g_inDataEvent));
    }
    if (g_inDataEventOk && g_inDataInstantCount < kAsleepInstantMax) {
        const uint64_t start = armGetSystemTick();
        const Result rc = eventWait(&g_inDataEvent, kAsleepMaxWaitNs);
        const bool instant = R_SUCCEEDED(rc)
            && armTicksToNs(armGetSystemTick() - start) < kAsleepInstantNs;
        g_inDataInstantCount = instant ? g_inDataInstantCount + 1 : 0;
        return;
    }
    g_inDataInstantCount = 0;
    svcSleepThread(kAsleepTickNs);
}

void closeSleepWaitEvent() {
    if (g_inDataEventOk)
        eventClose(&g_inDataEvent);
    g_inDataEventOk = false;
    g_inDataEventTried = false;
}

} // namespace

Application::~Application() {
    shutdown();
}

void Application::setActivity(std::unique_ptr<Activity> activity) {
    m_activity = std::move(activity);
    if (m_activity) m_activity->m_app = this;
}

void Application::requestActivity(std::unique_ptr<Activity> activity) {
    m_pendingActivity = std::move(activity);
    if (m_pendingActivity)
        m_pendingActivity->m_app = this;
}

bool Application::applyPendingActivity() {
    if (!m_pendingActivity)
        return true;

    AnimationManager::instance().clear();
    if (m_activity && m_activityCreated)
        m_activity->onDestroy();
    m_activityCreated = false;

    m_activity = std::move(m_pendingActivity);
    m_navHeldMask = 0;
    m_navHeldFrames = 0;
    m_navRepeatCountdown = 0;

    if (m_activity) {
        m_activity->m_rootBox->setRect({0, 0, (float)m_gpu.width(), (float)m_gpu.height()});
        requestRedraw();
        const bool ok = m_activity->onCreate();
        m_activityCreated = ok;
        return ok;
    }
    return true;
}

bool Application::initialize() {
    m_activityCreated = false;
    if (!m_gpu.initialize()) return false;

    m_renderer = std::make_unique<Renderer>(m_gpu);
    if (!m_renderer->initialize()) return false;

    m_input.initialize();

    if (m_activity) {
        // Set the root box to cover the entire screen before initial paint
        // so presentInitialFrame() sees the final layout bounds.
        m_activity->m_rootBox->setRect({0, 0, (float)m_gpu.width(), (float)m_gpu.height()});
    }

    // Present one clean frame immediately so that stale framebuffer
    // content from a previous process is never visible on screen.
    // Activities may replace the default clear with a seamless return-from-game
    // capture (via gpu().captureLastApplicationRgba()) or leave-frame splash.
    if (m_gpu.beginFrame() >= 0) {
        m_renderer->beginFrame();
        if (m_activity)
            m_activity->presentInitialFrame(*m_renderer);
        m_renderer->endFrame();
        m_gpu.endFrame();
    }

    if (m_activity) {
        if (!m_activity->onCreate()) {
            m_activityCreated = false;
            return false;
        }
        m_activityCreated = true;
    }
    return true;
}

// ══════════════════════════════════════════════════════════════════════════════
// Automatic input dispatch
// ══════════════════════════════════════════════════════════════════════════════

void Application::dispatchInput() {
    if (!m_activity) return;

    Widget* root = m_activity->focusRoot();
    if (!root) return;      // nullptr = all input blocked this frame

    auto& fm = m_activity->focusManager();

    // Keep focus constrained to the currently active input root.
    // Without this, stale focus from another UI layer (e.g. home grid while
    // settings/dialog is active) can still receive A/button dispatches.
    auto isUnderRoot = [root](Widget* w) {
        for (Widget* it = w; it != nullptr; it = it->parent()) {
            if (it == root) return true;
        }
        return false;
    };
    Widget* curFocus = fm.current();
    if (!curFocus || !isUnderRoot(curFocus)) {
        if (root->isFocusable()) {
            fm.setFocus(root);
        } else {
            std::vector<Widget*> focusables;
            root->collectFocusable(focusables);
            if (!focusables.empty())
                fm.setFocus(focusables[0]);
        }
    }

    // Debounced D-pad and stick navigation.
    // For each direction: if the focused widget has an action for that
    // D-pad/stick button, fire it (consumed). Otherwise navigate spatially.
    constexpr uint64_t kNavMask =
        static_cast<uint64_t>(Button::DLeft)   | static_cast<uint64_t>(Button::DRight)  |
        static_cast<uint64_t>(Button::DUp)     | static_cast<uint64_t>(Button::DDown)   |
        static_cast<uint64_t>(Button::LStickL) | static_cast<uint64_t>(Button::LStickR) |
        static_cast<uint64_t>(Button::LStickU) | static_cast<uint64_t>(Button::LStickD) |
        static_cast<uint64_t>(Button::RStickL) | static_cast<uint64_t>(Button::RStickR) |
        static_cast<uint64_t>(Button::RStickU) | static_cast<uint64_t>(Button::RStickD);
    uint64_t heldMask = 0;
    uint64_t pressedMask = 0;
    for (Button button : {Button::DLeft, Button::DRight, Button::DUp, Button::DDown,
                          Button::LStickL, Button::LStickR, Button::LStickU, Button::LStickD,
                          Button::RStickL, Button::RStickR, Button::RStickU, Button::RStickD}) {
        const uint64_t bit = static_cast<uint64_t>(button);
        if (m_input.isHeld(button)) heldMask |= bit;
        if (m_input.isDown(button)) pressedMask |= bit;
    }

    constexpr uint64_t kStickMask =
        static_cast<uint64_t>(Button::LStickL) | static_cast<uint64_t>(Button::LStickR) |
        static_cast<uint64_t>(Button::LStickU) | static_cast<uint64_t>(Button::LStickD) |
        static_cast<uint64_t>(Button::RStickL) | static_cast<uint64_t>(Button::RStickR) |
        static_cast<uint64_t>(Button::RStickU) | static_cast<uint64_t>(Button::RStickD);
    // Circling the stick changes the held direction every few frames and each
    // change used to be an immediate step. For the stick alone, a direction
    // change only moves again after a short gap since the last step.
    constexpr int kStickMinStepFrames = 10;
    if (m_navSinceStepFrames < 1000) ++m_navSinceStepFrames;
    const bool stickOnly = heldMask != 0 && (heldMask & ~kStickMask) == 0;

    bool dispatchNavigation = false;
    if (heldMask == 0) {
        m_navHeldMask = 0;
        m_navHeldFrames = 0;
        m_navRepeatCountdown = 0;
    } else if ((pressedMask != 0 || heldMask != m_navHeldMask) && stickOnly &&
               m_navSinceStepFrames < kStickMinStepFrames) {
        m_navHeldMask = heldMask;
    } else if (pressedMask != 0 || heldMask != m_navHeldMask) {
        // The first step is immediate, followed by a deliberate pause. This
        // keeps a normal press precise and makes the start of a hold calmer.
        m_navHeldMask = heldMask;
        m_navHeldFrames = 0;
        {
            Widget* cur = fm.current();
            const bool fast = cur && cur->wantsFastNavRepeat();
            // Sliders: short pause then snappy ticks. Lists keep the calmer cadence.
            m_navRepeatCountdown = fast ? 8 : 28;
        }
        dispatchNavigation = true;
    } else {
        ++m_navHeldFrames;
        if (m_navRepeatCountdown > 0)
            --m_navRepeatCountdown;
        if (m_navRepeatCountdown == 0) {
            dispatchNavigation = true;
            Widget* cur = fm.current();
            const bool fast = cur && cur->wantsFastNavRepeat();
            if (fast) {
                // ~12→30 Hz (D-pad) / ~8→20 Hz (stick) while a slider owns focus.
                m_navRepeatCountdown = (heldMask & ~kStickMask) == 0
                    ? std::clamp(8 - m_navHeldFrames / 40, 3, 8)
                    : std::clamp(5 - m_navHeldFrames / 40, 2, 5);
            } else {
                // Accelerate one step per second from ~5 moves/s to ~10 moves/s.
                // A held analog stick repeats about 1.6x slower (~4 to ~7 moves/s).
                m_navRepeatCountdown = (heldMask & ~kStickMask) == 0
                    ? std::clamp(19 - m_navHeldFrames / 60, 10, 19)
                    : std::clamp(12 - m_navHeldFrames / 60, 6, 12);
            }
        }
    }

    if (dispatchNavigation) {
        m_navSinceStepFrames = 0;

        Widget* cur = fm.current();

        // Hardware stick "buttons" light up on mild diagonals. Prefer the
        // dominant axis from the analog sample so a mostly-horizontal flick
        // with a little upward drift does not also step into top chrome.
        // D-pad is unaffected (always deliberate).
        // Ratio > 1 means vertical must clearly beat horizontal to count as UP.
        constexpr float kStickAxisDominance = 1.55f;
        const float lx = m_input.leftStickX();
        const float ly = m_input.leftStickY();
        const float rx = m_input.rightStickX();
        const float ry = m_input.rightStickY();
        const float ax = (std::abs(lx) >= std::abs(rx)) ? lx : rx;
        const float ay = (std::abs(ly) >= std::abs(ry)) ? ly : ry;
        const float absX = std::abs(ax);
        const float absY = std::abs(ay);
        const bool stickHorizOk = absX >= absY / kStickAxisDominance;
        const bool stickVertOk  = absY >= absX * kStickAxisDominance;

        auto tryDir = [&](Button dpad, Button leftStick, Button rightStick, FocusDirection dir) {
            bool dpadDown  = m_input.isHeld(dpad);
            bool leftStickDown = m_input.isHeld(leftStick);
            bool rightStickDown = m_input.isHeld(rightStick);

            const bool vertical = (dir == FocusDirection::UP || dir == FocusDirection::DOWN);
            if (vertical) {
                if (!stickVertOk) {
                    leftStickDown = false;
                    rightStickDown = false;
                }
            } else if (!stickHorizOk) {
                leftStickDown = false;
                rightStickDown = false;
            }

            if (!dpadDown && !leftStickDown && !rightStickDown) return;

            // Focused widget's action takes priority (no bubbling for D-pad)
            if (cur) {
                if (dpadDown && cur->fireAction(static_cast<uint64_t>(dpad))) return;
                if (leftStickDown && cur->fireAction(static_cast<uint64_t>(leftStick))) return;
                if (rightStickDown && cur->fireAction(static_cast<uint64_t>(rightStick))) return;
            }
            // Activity may swallow spatial D-pad steps during HOME overlay chords
            // (Ultrahand L+R+Y+D-pad) without delaying solo stick browsing.
            if (dpadDown && m_activity && !m_activity->allowDpadFocusNavigation(dpad))
                dpadDown = false;
            if (!dpadDown && !leftStickDown && !rightStickDown) return;
            fm.navigate(dir, root);
        };

        tryDir(Button::DLeft,  Button::LStickL, Button::RStickL, FocusDirection::LEFT);
        tryDir(Button::DRight, Button::LStickR, Button::RStickR, FocusDirection::RIGHT);
        tryDir(Button::DUp,    Button::LStickU, Button::RStickU, FocusDirection::UP);
        tryDir(Button::DDown,  Button::LStickD, Button::RStickD, FocusDirection::DOWN);
    }

    // Dispatch non-D-pad actions with parent bubbling.
    // Exclude D-pad buttons so they aren't fired a second time.
    constexpr uint64_t kA = static_cast<uint64_t>(Button::A);
    uint64_t actionExcludeMask = kNavMask;

    uint64_t consumed = fm.dispatchActions(m_input, actionExcludeMask);

    // Auto-activate with A.
    // If the focused widget didn't register an explicit addAction(A, ...),
    // fall through to the legacy activate() / setOnActivate() mechanism.
    if (!(consumed & kA) && m_input.isDown(Button::A)) {
        if (auto* w = fm.current())
            w->activate();
    }

    // Touch-based focus navigation.
    // Some screens own richer touch handling locally (drag/scroll/menus) and
    // should not also receive the generic focus-manager tap model.
    if (root->frameworkTouchEnabled())
        fm.handleTouch(m_input, root);
}

// ══════════════════════════════════════════════════════════════════════════════
// Main loop
// ══════════════════════════════════════════════════════════════════════════════

void Application::run() {
    uint64_t prevTick = armGetSystemTick();
    uint64_t lastPresentTick = prevTick;
    uint64_t presentStartTick = prevTick;
    int      calmTurnsSincePresent = 0;
    float idleSeconds = 0.f;
    float deepIdleSincePresent = 0.f;
    bool wasDeepIdle = false;

    constexpr float kFrameStatsWindowSec = 10.f;
    constexpr float kSlowFrameWorkMs = 25.f;   // update + render past this is a visible hitch
    const float tickToMs = 1000.f / static_cast<float>(armGetSystemTickFreq());
    FrameStats window{};
    float windowIntervalSumMs = 0.f;
    uint64_t lastSlowReport = 0;

    while (m_running) {
#ifndef CHRYSALIS_QLAUNCH
        // In standalone NRO mode, let libnx pump applet messages (Home / Sleep / Exit)
        // so the console can never lock up on sleep or exit requests.
        if (!appletMainLoop()) {
            m_running = false;
            break;
        }
#endif
        uint64_t nowTick = armGetSystemTick();
        const float rawDt = static_cast<float>(nowTick - prevTick)
                          / static_cast<float>(armGetSystemTickFreq());
        prevTick = nowTick;
        float dt = rawDt;
        if (dt > 0.1f) dt = 0.016f;

        auto recoverFromException = [&]() {
#ifdef NXUI_BACKEND_DEKO3D
            m_gpu.abortTextureUploadBatch();
            m_gpu.abortFrame();
            m_gpu.waitForTextureUploads();
            m_gpu.waitIdle();
            m_gpu.pumpRetiredImageMemory(true);
            if (m_renderer)
                m_renderer->reclaimReleasedTextureSlotsAfterIdle();
#else
            m_gpu.abortFrame();
            m_gpu.waitIdle();
#endif
            svcSleepThread(16'000'000LL);
        };

        if (m_sleeping) {
            // The console is asleep: nothing is on screen, so stop submitting
            // frames and stop touching input. The activity still gets a slow
            // tick because that is where the sleep/wake notification from the
            // daemon is read; anything else it does is skipped on its side.
            m_deepIdle = false;
            wasDeepIdle = false;
            if (m_activity) {
                try {
                    m_activity->onUpdate(dt);
                } catch (const std::bad_alloc&) {
                    recoverFromException();
                } catch (const std::exception&) {
                    recoverFromException();
                }
            }
            if (!m_running) break;
            // If onUpdate cleared sleeping (wake), fall through and present
            // immediately — don't burn another 50ms before the first frame.
            if (m_sleeping) {
                waitWhileAsleep();
                prevTick = armGetSystemTick();
                lastPresentTick = prevTick;
                continue;
            }
            idleSeconds = 0.f;
            deepIdleSincePresent = 0.f;
            calmTurnsSincePresent = 0;
            requestRedraw();
            prevTick = armGetSystemTick();
            lastPresentTick = prevTick;
            presentStartTick = prevTick;
        }

        m_input.update();
        const bool anyButtonHeld =
            m_input.isHeld(Button::DLeft)  || m_input.isHeld(Button::DRight) ||
            m_input.isHeld(Button::DUp)    || m_input.isHeld(Button::DDown)  ||
            m_input.isHeld(Button::A)      || m_input.isHeld(Button::B)      ||
            m_input.isHeld(Button::X)      || m_input.isHeld(Button::Y)      ||
            m_input.isHeld(Button::L)      || m_input.isHeld(Button::R)      ||
            m_input.isHeld(Button::ZL)     || m_input.isHeld(Button::ZR);
        const bool userActive = m_input.hasUserActivity() || anyButtonHeld;
        if (userActive) {
            idleSeconds = 0.f;
            deepIdleSincePresent = 0.f;
            calmTurnsSincePresent = 0;
        }

        if (m_activity) {
            try {
            dispatchInput();
            m_activity->onUpdate(dt);
            if (m_sleeping || !m_running) {
                m_deepIdle = false;
                wasDeepIdle = false;
                calmTurnsSincePresent = 0;
                prevTick = armGetSystemTick();
                lastPresentTick = prevTick;
                presentStartTick = prevTick;
                continue;
            }
            const bool activitySwitched = (m_pendingActivity != nullptr);
            if (!applyPendingActivity()) {
                m_running = false;
                break;
            }
            if (activitySwitched) {
                idleSeconds = 0.f;
                deepIdleSincePresent = 0.f;
                calmTurnsSincePresent = 0;
            }
            m_activity->m_rootBox->update(dt);

            if (m_renderEnabled) {
                // 3-tier battery-saving render cadence (CardsNX software-paced pattern):
                //   Tier 1 (Active):    input / animation / wantsActiveFrameRate() → 60 Hz
                //   Tier 2 (Calm):      > 2.5s quiet → ~20 Hz (1 drawn turn in 3, software sleep)
                //   Tier 3 (Deep Idle): > 25s quiet  → ~20 Hz input/update poll with ZERO GPU
                //                       submissions between 10s fallback refreshes, waking immediately
                //                       on any input or Application::requestRedraw().
                // Swapchain interval stays permanently at 1 — never toggles live via
                // nwindowSetSwapInterval (prevents Horizon VI binder queue desync 2359-0001).
                const bool moving = AnimationManager::instance().anyMoving()
                                 || m_activity->wantsActiveFrameRate();
                if (!userActive && !moving) {
                    idleSeconds += std::min(rawDt, 0.25f);
                } else if (userActive) {
                    idleSeconds = 0.f;
                }

                const bool redrawRequested =
                    m_redrawRequested.exchange(false, std::memory_order_acq_rel);
                const bool calm = !moving && idleSeconds >= kIdleCalmSec;
                const bool deepIdle = calm && idleSeconds >= kIdleDeepSec;
                m_deepIdle = deepIdle;

                if (deepIdle) {
                    calmTurnsSincePresent = 0;
                    deepIdleSincePresent += std::min(rawDt, 1.0f);
                    const bool shouldPresent =
                        redrawRequested || (deepIdleSincePresent >= kDeepIdlePresentSec);
                    if (!shouldPresent) {
                        if (m_frameStatsSink)
                            window.seconds += std::min(rawDt, 1.0f);
                        wasDeepIdle = true;
                        svcSleepThread(kDeepIdlePollNs);
                        continue;
                    }
                    deepIdleSincePresent = 0.f;
                } else if (calm && !redrawRequested) {
                    deepIdleSincePresent = 0.f;
                    if (calmTurnsSincePresent < 2) {
                        ++calmTurnsSincePresent;
                        if (m_frameStatsSink)
                            window.seconds += std::min(rawDt, 1.0f);
                        const uint64_t target = presentStartTick
                            + armNsToTicks(kCalmFrameNs * static_cast<uint64_t>(calmTurnsSincePresent + 1));
                        const uint64_t now = armGetSystemTick();
                        svcSleepThread(target > now + armNsToTicks(1'000'000ULL)
                                       ? static_cast<s64>(armTicksToNs(target - now))
                                       : 1'000'000LL);
                        continue;
                    }
                } else {
                    deepIdleSincePresent = 0.f;
                }

                const uint64_t updateEnd = armGetSystemTick();
                if (m_gpu.beginFrame() < 0) {
                    svcSleepThread(16'000'000LL);
                    lastPresentTick = armGetSystemTick();
                    presentStartTick = lastPresentTick;
                    calmTurnsSincePresent = 0;
                    continue;
                }
                presentStartTick = nowTick;
                calmTurnsSincePresent = 0;
                const uint64_t renderStart = armGetSystemTick();
                m_renderer->beginFrame();
                m_activity->m_rootBox->render(*m_renderer);
                m_activity->onRender(*m_renderer);
                m_renderer->endFrame();
                m_gpu.endFrame();
                m_activity->onAfterPresent(*m_renderer);
                const uint64_t renderEnd = armGetSystemTick();

                if (m_frameStatsSink) {
                    const float updateMs = static_cast<float>(updateEnd - nowTick) * tickToMs;
                    const float renderMs = static_cast<float>(renderEnd - renderStart) * tickToMs;
                    const float presentIntervalMs =
                        static_cast<float>(renderEnd - lastPresentTick) * tickToMs;
                    const float intervalMs = (deepIdle || calm) ? presentIntervalMs : (rawDt * 1000.f);
                    const uint32_t expectedVblanks = (calm && !deepIdle) ? 3u : 1u;
                    ++window.frames;
                    if (calm) ++window.idleFrames;
                    if (deepIdle) ++window.longIdleFrames;
                    window.seconds += std::min(rawDt, 1.0f);
                    windowIntervalSumMs += intervalMs;
                    window.maxMs = std::max(window.maxMs, intervalMs);
                    window.maxUpdateMs = std::max(window.maxUpdateMs, updateMs);
                    window.maxRenderMs = std::max(window.maxRenderMs, renderMs);
                    // Budget is one vblank per expected frame slot, plus half a vblank of slack.
                    if (!deepIdle && !wasDeepIdle &&
                        intervalMs > 16.7f * static_cast<float>(expectedVblanks) + 8.3f) {
                        ++window.missed;
                    }

                    if (updateMs + renderMs > kSlowFrameWorkMs
                        && static_cast<float>(renderEnd - lastSlowReport) * tickToMs > 1000.f) {
                        lastSlowReport = renderEnd;
                        FrameStats slow{};
                        slow.slowFrame = true;
                        slow.frames = 1;
                        slow.maxMs = intervalMs;
                        slow.maxUpdateMs = updateMs;
                        slow.maxRenderMs = renderMs;
                        m_frameStatsSink(slow);
                    }
                    if (window.seconds >= kFrameStatsWindowSec && window.frames > 0) {
                        window.avgMs = windowIntervalSumMs / static_cast<float>(window.frames);
                        m_frameStatsSink(window);
                        window = {};
                        windowIntervalSumMs = 0.f;
                    }
                }
                lastPresentTick = renderEnd;
                wasDeepIdle = deepIdle;
            } else {
                // Yield CPU while another app owns the foreground.
                m_deepIdle = false;
                wasDeepIdle = false;
                calmTurnsSincePresent = 0;
                svcSleepThread(100000000LL); // 100 ms
                lastPresentTick = armGetSystemTick();
                presentStartTick = lastPresentTick;
            }
            } catch (const std::bad_alloc&) {
                recoverFromException();
            } catch (const std::exception&) {
                recoverFromException();
            }
        }
    }
}

void Application::shutdown() {
    // Wait for GPU to go idle BEFORE tearing down activity/renderer resources
    // (such as m_whiteMemBlock and activity-owned textures).
#ifdef NXUI_BACKEND_DEKO3D
    m_gpu.abortTextureUploadBatch();
    m_gpu.abortFrame();
    m_gpu.waitForTextureUploads();
#endif
    m_gpu.waitIdle();

    // Clear all pending animations before destroying the activity so that
    // tween callbacks don't fire on already-destroyed widgets.
    AnimationManager::instance().clear();

    m_input.shutdown();

    if (m_activity) {
        if (m_activityCreated) {
            m_activity->onDestroy();
            m_activityCreated = false;
        }
        m_activity.reset();
    }
    m_pendingActivity.reset();
    m_renderer.reset();
    m_gpu.shutdown();
    closeSleepWaitEvent();
}

} // namespace nxui
