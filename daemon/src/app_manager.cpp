#include "app_manager.hpp"

#include <switchu/control_cache.hpp>
#include <switchu/file_log.hpp>

#include <atomic>
#include <memory>
#include <new>

namespace switchu::daemon::app {
namespace {

// After RequestExit returns, wait this long for a graceful StateChanged before
// forcing terminate. Keep this short — Close Software used to freeze HOME for
// tens of seconds waiting on wedged titles (USB/HDD, homebrew hard-exit).
constexpr std::uint64_t kGracefulExitTimeoutNs = 5'000'000'000ULL;
constexpr std::uint64_t kShutdownExitTimeoutNs = 5'000'000'000ULL;
// appletApplicationRequestExit can block for a very long time on stuck titles
// (serving's Nexus USB logs showed ~80s). Cap the stall, then force-terminate.
constexpr std::uint64_t kRequestExitStallNs = 2'000'000'000ULL;

bool startupUserRequiresInteractiveSelection(std::uint8_t account, std::uint8_t option) {
    return account == 2 || (account == 1 && option == 0);
}

void ensureSaveData(std::uint64_t applicationId,
                    std::uint64_t ownerId,
                    AccountUid userId,
                    FsSaveDataType type,
                    FsSaveDataSpaceId spaceId,
                    std::uint64_t saveSize,
                    std::uint64_t journalSize) {
    if (saveSize == 0)
        return;

    FsSaveDataAttribute attribute{};
    attribute.application_id = applicationId;
    attribute.uid = userId;
    attribute.save_data_type = type;
    attribute.save_data_rank = FsSaveDataRank_Primary;

    FsSaveDataCreationInfo creation{};
    creation.save_data_size = static_cast<s64>(saveSize);
    creation.journal_size = static_cast<s64>(journalSize);
    creation.available_size = 0x4000;
    creation.owner_id = ownerId;
    creation.save_data_space_id = static_cast<u8>(spaceId);

    FsSaveDataMetaInfo meta{};
    meta.size = type == FsSaveDataType_Bcat ? 0 : 0x40060;
    meta.type = type == FsSaveDataType_Bcat ? FsSaveDataMetaType_None
                                            : FsSaveDataMetaType_Thumbnail;

    FsFileSystem filesystem{};
    if (R_SUCCEEDED(fsOpenSaveDataFileSystem(&filesystem, spaceId, &attribute))) {
        fsFsClose(&filesystem);
        return;
    }

    const Result rc = fsCreateSaveDataFileSystem(&attribute, &creation, &meta);
    if (R_FAILED(rc)) {
        switchu::FileLog::log("[app] ensureSaveData type=%d FAIL: 0x%X",
                              static_cast<int>(type), rc);
    }
}

struct LaunchMetadata {
    bool acceptsUser = true;
    bool needsUser = true;
    std::uint8_t startupUserAccount = 1;
    std::uint8_t startupUserAccountOption = 0;
};

LaunchMetadata ensureApplicationSaveData(std::uint64_t titleId, AccountUid uid) {
    LaunchMetadata launch{};
    switchu::control_cache::Meta meta{};
    if (!switchu::control_cache::readMeta(titleId, meta)) {
        switchu::FileLog::log(
            "[app] control cache missing for 0x%016lX; save data not precreated",
            titleId);
        return launch;
    }

    launch.startupUserAccount = meta.startup_user_account;
    launch.startupUserAccountOption = meta.startup_user_account_option;
    launch.acceptsUser = launch.startupUserAccount != 0;
    launch.needsUser = startupUserRequiresInteractiveSelection(
        launch.startupUserAccount, launch.startupUserAccountOption);

    ensureSaveData(titleId, meta.save_data_owner_id, uid,
                   FsSaveDataType_Account, FsSaveDataSpaceId_User,
                   meta.user_account_save_data_size,
                   meta.user_account_save_data_journal_size);

    const AccountUid emptyUid{};
    ensureSaveData(titleId, meta.save_data_owner_id, emptyUid,
                   FsSaveDataType_Device, FsSaveDataSpaceId_User,
                   meta.device_save_data_size,
                   meta.device_save_data_journal_size);
    ensureSaveData(titleId, meta.save_data_owner_id, emptyUid,
                   FsSaveDataType_Temporary, FsSaveDataSpaceId_Temporary,
                   meta.temporary_storage_size, 0);
    ensureSaveData(titleId, meta.save_data_owner_id, emptyUid,
                   FsSaveDataType_Cache, FsSaveDataSpaceId_User,
                   meta.cache_storage_size,
                   meta.cache_storage_journal_size);
    ensureSaveData(titleId, 0x010000000000000C, emptyUid,
                   FsSaveDataType_Bcat, FsSaveDataSpaceId_User,
                   meta.bcat_delivery_cache_storage_size, 0x200000);
    return launch;
}

ApplicationSession g_session;

} // namespace

struct ApplicationSession::RequestExitWorker {
    std::shared_ptr<AppletApplication> app;
    Result rc = 0;
    std::atomic<bool> done{false};
    Thread thread{};
    bool threadCreated = false;
    bool ownsAppClose = false;

    static void threadEntry(void* arg) {
        auto* worker = static_cast<RequestExitWorker*>(arg);
        if (worker && worker->app && appletApplicationActive(worker->app.get())) {
            worker->rc = appletApplicationRequestExit(worker->app.get());
        }
        if (worker)
            worker->done.store(true, std::memory_order_release);
    }
};

ApplicationSession::~ApplicationSession() {
    cleanup();
    reapRetiredWorkers();
}

AppletApplication* ApplicationSession::activeApp() const {
    return (m_application && appletApplicationActive(m_application.get()))
        ? m_application.get()
        : nullptr;
}

void ApplicationSession::reapRetiredWorkers() {
    for (auto it = m_retiredWorkers.begin(); it != m_retiredWorkers.end();) {
        auto& worker = *it;
        if (!worker || worker->done.load(std::memory_order_acquire)) {
            if (worker) {
                if (worker->threadCreated) {
                    threadWaitForExit(&worker->thread);
                    threadClose(&worker->thread);
                    worker->threadCreated = false;
                }
                if (worker->ownsAppClose && worker->app &&
                    appletApplicationActive(worker->app.get())) {
                    appletApplicationClose(worker->app.get());
                }
            }
            it = m_retiredWorkers.erase(it);
        } else {
            ++it;
        }
    }
}

bool ApplicationSession::isRunning() const {
    return m_state == SessionState::Started
        || m_state == SessionState::Foreground
        || m_state == SessionState::Suspended
        || m_state == SessionState::Terminating;
}

bool ApplicationSession::hasForeground() const {
    return m_state == SessionState::Foreground;
}

std::uint64_t ApplicationSession::suspendedTitleId() const {
    return isRunning() ? m_titleId : 0;
}

SessionSnapshot ApplicationSession::snapshot() const {
    return {
        .state = m_state,
        .sessionId = m_sessionId,
        .titleId = m_titleId,
        .lastResult = m_lastResult,
        .lastExitReason = m_lastExitReason,
    };
}

Event* ApplicationSession::stateChangedEvent() {
    AppletApplication* app = activeApp();
    return app ? &app->StateChangedEvent : nullptr;
}

void ApplicationSession::closeAccessor() {
    if (m_application) {
        if (appletApplicationActive(m_application.get()))
            appletApplicationClose(m_application.get());
        m_application.reset();
    }
}

void ApplicationSession::resetToIdle() {
    closeAccessor();
    m_state = SessionState::Idle;
    m_titleId = 0;
}

Result ApplicationSession::failTransition(Result rc,
                                          const char* stage,
                                          bool applicationStarted) {
    switchu::FileLog::log(
        "[app] session=%lu transition=%s FAIL rc=0x%X started=%d",
        static_cast<unsigned long>(m_sessionId), stage, rc,
        applicationStarted ? 1 : 0);

    if (applicationStarted) {
        if (AppletApplication* app = activeApp()) {
            m_state = SessionState::Terminating;
            const Result terminateRc = appletApplicationTerminate(app);
            switchu::FileLog::log("[app] rollback terminate rc=0x%X", terminateRc);
            appletApplicationJoin(app);
            m_lastExitReason = appletApplicationGetExitReason(app);
        }
    }

    closeAccessor();
    m_state = SessionState::Error;
    m_lastResult = rc;
    return rc;
}

Result ApplicationSession::stopCurrent(std::uint64_t gracefulTimeoutNs,
                                       const char* reason,
                                       bool requestExitOnCaller) {
    reapRetiredWorkers();

    std::shared_ptr<AppletApplication> app = m_application;
    if (!app || !appletApplicationActive(app.get())) {
        resetToIdle();
        return 0;
    }

    m_state = SessionState::Terminating;
    switchu::FileLog::log(
        "[app] session=%lu stop reason=%s title=0x%016lX%s",
        static_cast<unsigned long>(m_sessionId), reason, m_titleId,
        requestExitOnCaller ? " caller-thread" : "");

    bool requestDoneNow = false;
    Result requestRc = 0;
    std::unique_ptr<RequestExitWorker> worker;

    if (requestExitOnCaller) {
        // 1.5 Close Software issued RequestExit on the daemon main thread.
        // Fast Close keeps that order while HOME stays up.
        switchu::FileLog::log("[app] RequestExit begin caller-thread");
        requestRc = appletApplicationRequestExit(app.get());
        requestDoneNow = true;
    } else {
        // RequestExit on a libnx Thread so a wedged title cannot pin the main
        // loop for a minute+. Never call std::thread::detach() (libnx returns
        // ENOSYS and calls std::terminate()). If the worker stalls, transfer
        // shared_ptr<AppletApplication> ownership to m_retiredWorkers so the
        // session starts fresh with zero UAF/race on AppletApplication.
        worker.reset(new (std::nothrow) RequestExitWorker{});
        if (worker) {
            worker->app = app;
            const Result createRc = threadCreate(
                &worker->thread, RequestExitWorker::threadEntry, worker.get(),
                nullptr, 0x8000, 0x2C, -2);
            if (R_SUCCEEDED(createRc)) {
                const Result startRc = threadStart(&worker->thread);
                if (R_SUCCEEDED(startRc)) {
                    worker->threadCreated = true;
                } else {
                    threadClose(&worker->thread);
                    switchu::FileLog::log("[app] RequestExit threadStart FAIL: 0x%X", startRc);
                }
            } else {
                switchu::FileLog::log("[app] RequestExit threadCreate FAIL: 0x%X", createRc);
            }
        }

        if (worker && worker->threadCreated) {
            const std::uint64_t stallStart = armGetSystemTick();
            while (!worker->done.load(std::memory_order_acquire)) {
                if (armTicksToNs(armGetSystemTick() - stallStart) >= kRequestExitStallNs)
                    break;
                svcSleepThread(10'000'000ULL);
            }
            requestDoneNow = worker->done.load(std::memory_order_acquire);
            if (requestDoneNow) {
                threadWaitForExit(&worker->thread);
                threadClose(&worker->thread);
                worker->threadCreated = false;
                requestRc = worker->rc;
            }
        }
    }

    auto retireStalledWorker = [&]() {
        if (worker && worker->threadCreated) {
            switchu::FileLog::log(
                "[app] retiring stalled RequestExit worker (retired=%zu)",
                m_retiredWorkers.size() + 1);
            worker->ownsAppClose = true;
            m_retiredWorkers.push_back(std::move(worker));
            // Ownership of the AppletApplication handle now belongs exclusively
            // to the retired worker until its IPC unblocks and is reaped.
            m_application.reset();
            return true;
        }
        return false;
    };

    bool forcedTerminate = false;
    if (!requestDoneNow) {
        switchu::FileLog::log(
            "[app] RequestExit stall >%lums; forcing terminate",
            static_cast<unsigned long>(kRequestExitStallNs / 1'000'000ULL));
        forcedTerminate = true;
    } else {
        switchu::FileLog::log("[app] RequestExit rc=0x%X", requestRc);
        Result waitRc = eventWait(&app->StateChangedEvent, gracefulTimeoutNs);
        if (waitRc == KERNELRESULT(TimedOut) || R_FAILED(waitRc)) {
            switchu::FileLog::log(
                "[app] graceful exit unavailable rc=0x%X; forcing terminate", waitRc);
            forcedTerminate = true;
        }
    }

    if (forcedTerminate) {
        const Result terminateRc = appletApplicationTerminate(app.get());
        if (R_FAILED(terminateRc)) {
            switchu::FileLog::log("[app] force terminate FAIL rc=0x%X", terminateRc);
            if (worker && worker->threadCreated) {
                if (worker->done.load(std::memory_order_acquire)) {
                    threadWaitForExit(&worker->thread);
                    threadClose(&worker->thread);
                    worker->threadCreated = false;
                    closeAccessor();
                } else {
                    retireStalledWorker();
                }
            } else {
                closeAccessor();
            }
            m_state = SessionState::Error;
            m_lastResult = terminateRc;
            m_titleId = 0;
            return terminateRc;
        }
        // Brief wait so Join sees the exit after a forced terminate.
        eventWait(&app->StateChangedEvent, 1'000'000'000ULL);
    }

    if (worker && worker->threadCreated) {
        // Terminate normally unblocks a stalled RequestExit IPC immediately;
        // give it a short grace window to finish so we can join cleanly here.
        const std::uint64_t graceStart = armGetSystemTick();
        while (!worker->done.load(std::memory_order_acquire) &&
               armTicksToNs(armGetSystemTick() - graceStart) < 200'000'000ULL) {
            svcSleepThread(10'000'000ULL);
        }
        if (worker->done.load(std::memory_order_acquire)) {
            threadWaitForExit(&worker->thread);
            threadClose(&worker->thread);
            worker->threadCreated = false;
        } else {
            retireStalledWorker();
            m_state = SessionState::Idle;
            m_titleId = 0;
            m_lastResult = 0;
            return 0;
        }
    }

    appletApplicationJoin(app.get());
    m_lastExitReason = appletApplicationGetExitReason(app.get());
    switchu::FileLog::log("[app] joined exitReason=%d forced=%d",
                          static_cast<int>(m_lastExitReason),
                          forcedTerminate ? 1 : 0);
    resetToIdle();

    // RequestExit can fail when the application has already started exiting;
    // a successful join still means the session was cleaned up correctly.
    m_lastResult = 0;
    return 0;
}

Result ApplicationSession::launch(std::uint64_t titleId, AccountUid uid, bool touchNsRecord) {
    reapRetiredWorkers();

    if (activeApp()) {
        const Result stopRc = stopCurrent(kGracefulExitTimeoutNs, "replace-before-launch");
        if (R_FAILED(stopRc))
            return stopRc;
    } else if (m_state != SessionState::Idle || m_application) {
        resetToIdle();
    }

    ++m_sessionId;
    m_titleId = titleId;
    m_lastResult = 0;
    m_lastExitReason = AppletApplicationExitReason_Normal;
    switchu::FileLog::log(
        "[app] session=%lu launch title=0x%016lX uid_valid=%d touch=%d",
        static_cast<unsigned long>(m_sessionId), titleId,
        accountUidIsValid(&uid) ? 1 : 0, touchNsRecord ? 1 : 0);

    if (touchNsRecord) {
        const Result touchRc = nsTouchApplication(titleId);
        if (R_FAILED(touchRc))
            switchu::FileLog::log("[app] nsTouchApplication non-fatal rc=0x%X", touchRc);
    }

    const LaunchMetadata metadata = ensureApplicationSaveData(titleId, uid);
    switchu::FileLog::log(
        "[app] launch metadata startup_user=%u option=%u accepts_user=%d needs_user=%d",
        static_cast<unsigned>(metadata.startupUserAccount),
        static_cast<unsigned>(metadata.startupUserAccountOption),
        metadata.acceptsUser ? 1 : 0, metadata.needsUser ? 1 : 0);

    std::shared_ptr<AppletApplication> newApp(new (std::nothrow) AppletApplication{});
    if (!newApp)
        return failTransition(MAKERESULT(Module_Libnx, LibnxError_OutOfMemory), "alloc", false);

    Result rc = appletCreateApplication(newApp.get(), titleId);
    if (R_FAILED(rc))
        return failTransition(rc, "create", false);
    m_application = std::move(newApp);
    m_state = SessionState::Created;

    struct PreselectedUserArgument {
        u32 magic;
        u8 isSelected;
        u8 padding[3];
        AccountUid uid;
        u8 unused[0x70];
    } userArgument{};
    static_assert(sizeof(userArgument) == 0x88);

    if (metadata.acceptsUser && accountUidIsValid(&uid)) {
        userArgument.magic = 0xC79497CA;
        userArgument.isSelected = 1;
        userArgument.uid = uid;

        AppletStorage storage{};
        rc = appletCreateStorage(&storage, sizeof(userArgument));
        if (R_SUCCEEDED(rc)) {
            rc = appletStorageWrite(&storage, 0, &userArgument, sizeof(userArgument));
            if (R_SUCCEEDED(rc)) {
                rc = appletApplicationPushLaunchParameter(
                    m_application.get(), AppletLaunchParameterKind_PreselectedUser, &storage);
                // PushLaunchParameter consumes the storage on every result.
            } else {
                appletStorageClose(&storage);
            }
        }
        if (R_FAILED(rc)) {
            switchu::FileLog::log("[app] preselected user ignored rc=0x%X", rc);
            // User preselection is an optimization. The title can still show
            // its own account selector, so this is intentionally non-fatal.
        }
    }

    appletUnlockForeground();
    rc = appletApplicationStart(m_application.get());
    if (R_FAILED(rc))
        return failTransition(rc, "start", false);
    m_state = SessionState::Started;

    rc = appletApplicationRequestForApplicationToGetForeground(m_application.get());
    if (R_FAILED(rc))
        return failTransition(rc, "request-foreground", true);

    m_state = SessionState::Foreground;
    m_lastResult = 0;
    switchu::FileLog::log("[app] session=%lu foreground title=0x%016lX",
                          static_cast<unsigned long>(m_sessionId), titleId);
    return 0;
}

Result ApplicationSession::resume() {
    if (m_state != SessionState::Suspended && m_state != SessionState::Started)
        return MAKERESULT(Module_Libnx, 0xFE);
    AppletApplication* app = activeApp();
    if (!app)
        return failTransition(MAKERESULT(Module_Libnx, 0xFD), "resume-inactive", false);

    appletUnlockForeground();
    const Result rc = appletApplicationRequestForApplicationToGetForeground(app);
    if (R_FAILED(rc)) {
        m_lastResult = rc;
        switchu::FileLog::log("[app] session=%lu resume FAIL rc=0x%X",
                              static_cast<unsigned long>(m_sessionId), rc);
        return rc;
    }

    m_state = SessionState::Foreground;
    m_lastResult = 0;
    return 0;
}

Result ApplicationSession::terminate() {
    if (!isRunning() && !activeApp()) {
        resetToIdle();
        return 0;
    }
    return stopCurrent(kGracefulExitTimeoutNs, "explicit-terminate");
}

Result ApplicationSession::terminateInPlace() {
    if (!isRunning() && !activeApp()) {
        resetToIdle();
        return 0;
    }
    return stopCurrent(kGracefulExitTimeoutNs, "fast-close", true);
}

Result ApplicationSession::areLibraryAppletsLeft(bool* out) {
    if (!out)
        return MAKERESULT(Module_Libnx, 0xFC);
    *out = false;
    AppletApplication* app = activeApp();
    if (!isRunning() || !app)
        return 0;
    return appletApplicationAreAnyLibraryAppletsLeft(app, out);
}

Result ApplicationSession::requestExitLibraryAppletOrTerminate(std::uint64_t timeoutNs) {
    AppletApplication* app = activeApp();
    if (!isRunning() || !app)
        return 0;
    return appletApplicationRequestExitLibraryAppletOrTerminate(app, timeoutNs);
}

bool ApplicationSession::checkFinished() {
    reapRetiredWorkers();
    // stopCurrent owns Join while Terminating.
    if (m_state == SessionState::Terminating)
        return false;
    AppletApplication* app = activeApp();
    if (!isRunning() || !app)
        return false;
    if (!appletApplicationCheckFinished(app))
        return false;

    appletApplicationJoin(app);
    m_lastExitReason = appletApplicationGetExitReason(app);
    switchu::FileLog::log("[app] session=%lu finished reason=%d",
                          static_cast<unsigned long>(m_sessionId),
                          static_cast<int>(m_lastExitReason));
    resetToIdle();
    m_lastResult = 0;
    return true;
}

void ApplicationSession::onHomeSuspend() {
    if (m_state == SessionState::Foreground)
        m_state = SessionState::Suspended;
}

void ApplicationSession::cleanup() {
    if (activeApp())
        stopCurrent(kShutdownExitTimeoutNs, "daemon-shutdown");
    else
        resetToIdle();
    reapRetiredWorkers();
}

ApplicationSession& session() { return g_session; }
bool isRunning() { return session().isRunning(); }
bool hasForeground() { return session().hasForeground(); }
std::uint64_t suspendedTitleId() { return session().suspendedTitleId(); }
SessionSnapshot snapshot() { return session().snapshot(); }
Event* stateChangedEvent() { return session().stateChangedEvent(); }
Result launch(std::uint64_t titleId, AccountUid uid, bool touchNsRecord) {
    return session().launch(titleId, uid, touchNsRecord);
}
Result resume() { return session().resume(); }
Result terminate() { return session().terminate(); }
Result terminateInPlace() { return session().terminateInPlace(); }
Result areLibraryAppletsLeft(bool* out) { return session().areLibraryAppletsLeft(out); }
Result requestExitLibraryAppletOrTerminate(std::uint64_t timeoutNs) {
    return session().requestExitLibraryAppletOrTerminate(timeoutNs);
}
bool checkFinished() { return session().checkFinished(); }
void onHomeSuspend() { session().onHomeSuspend(); }
void cleanup() { session().cleanup(); }

} // namespace switchu::daemon::app
