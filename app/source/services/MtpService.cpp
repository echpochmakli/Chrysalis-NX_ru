#include "services/MtpService.hpp"
#include <haze.hpp>
#include <haze/transfer_status.hpp>
#include <switch.h>
#include <switchu/sd_commit.hpp>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <new>

namespace chrysalis {

namespace {

class StopConsumer : public haze::EventConsumer {
public:
    haze::EventReactor* reactor = nullptr;
    void ProcessEvent() override {
        if (reactor)
            reactor->SetResult(haze::ResultStopRequested());
    }
};

// Keep haze state statically allocated (mirrors Atmosphère haze / SwitchU-MTP)
haze::PtpObjectHeap g_heap;
haze::EventReactor  g_reactor;
haze::PtpResponder  g_responder;
StopConsumer        g_stop;
UEvent              g_stopEvent{};
Thread              g_thread{};
std::mutex          g_usbMutex;
std::atomic<bool>   g_running{false};
std::atomic<bool>   g_serving{false};
std::atomic<bool>   g_propsLoaded{false};
std::atomic<u32>    g_lastErr{0};
std::atomic<bool>   g_cachedUsbConnected{false};
std::atomic<u64>    g_lastUsbPollNs{0};

constexpr u64 kUsbPollIntervalNs = 250'000'000ULL; // 250 ms cache (L-01)

} // namespace

void MtpService::threadEntry(void* arg) {
    try {
        static_cast<MtpService*>(arg)->runLoop();
    } catch (const std::bad_alloc&) {
        g_lastErr.store(MAKERESULT(Module_Libnx, LibnxError_OutOfMemory), std::memory_order_release);
        g_serving.store(false, std::memory_order_release);
        g_running.store(false, std::memory_order_release);
    } catch (...) {
        g_lastErr.store(MAKERESULT(Module_Libnx, LibnxError_ShouldNotHappen), std::memory_order_release);
        g_serving.store(false, std::memory_order_release);
        g_running.store(false, std::memory_order_release);
    }
}

void MtpService::runLoop() {
    g_lastErr.store(0, std::memory_order_release);

    if (!g_propsLoaded.load(std::memory_order_acquire)) {
        auto rc = haze::LoadDeviceProperties();
        if (R_FAILED(rc)) {
            g_lastErr.store(rc.GetValue(), std::memory_order_release);
            g_running.store(false, std::memory_order_release);
            return;
        }
        g_propsLoaded.store(true, std::memory_order_release);
    }

    ::haze::Result rc = haze::ResultSuccess();
    try {
        rc = g_responder.Initialize(&g_reactor, &g_heap);
    } catch (const std::bad_alloc&) {
        g_lastErr.store(MAKERESULT(Module_Libnx, LibnxError_OutOfMemory), std::memory_order_release);
        std::lock_guard<std::mutex> lk(g_usbMutex);
        g_responder.Finalize();
        g_running.store(false, std::memory_order_release);
        return;
    }
    if (R_FAILED(rc)) {
        g_lastErr.store(rc.GetValue(), std::memory_order_release);
        std::lock_guard<std::mutex> lk(g_usbMutex);
        g_responder.Finalize();
        g_running.store(false, std::memory_order_release);
        return;
    }

    bool served = false;
    g_stop.reactor = &g_reactor;
    if (g_reactor.AddConsumer(&g_stop, waiterForUEvent(&g_stopEvent))) {
        served = true;
        g_serving.store(true, std::memory_order_release);
        (void)g_responder.LoopProcess();
        {
            std::lock_guard<std::mutex> lk(g_usbMutex);
            g_serving.store(false, std::memory_order_release);
        }
        g_reactor.RemoveConsumer(&g_stop);
    }

    {
        std::lock_guard<std::mutex> lk(g_usbMutex);
        g_serving.store(false, std::memory_order_release);
        g_cachedUsbConnected.store(false, std::memory_order_release);
        g_responder.Finalize();
    }
    // Commit FAT metadata after MTP finalize so received files/renames/deletes are never lost (M-01).
    if (served) {
        switchu::commitSdCard("mtp_stop");
    }
    g_running.store(false, std::memory_order_release);
}

bool MtpService::start() {
    if (m_threadLive) {
        if (g_running.load(std::memory_order_acquire))
            return true;
        // Clean up exited thread before restarting
        threadWaitForExit(&g_thread);
        threadClose(&g_thread);
        m_threadLive = false;
    }

    // Reset per-session transfer counters and cached USB state before starting (L-01).
    {
        auto& ts = haze::GetTransferStatus();
        ts.op.store(haze::TransferOp_None, std::memory_order_release);
        ts.done.store(0, std::memory_order_relaxed);
        ts.total.store(0, std::memory_order_relaxed);
        ts.bytes.store(0, std::memory_order_relaxed);
        ts.received.store(0, std::memory_order_relaxed);
        ts.sent.store(0, std::memory_order_relaxed);
        ts.deleted.store(0, std::memory_order_relaxed);
        ts.name[0] = '\0';
    }
    g_cachedUsbConnected.store(false, std::memory_order_release);
    g_lastUsbPollNs.store(0, std::memory_order_release);

    ueventCreate(&g_stopEvent, false);
    g_reactor.SetResult(haze::ResultSuccess());
    g_lastErr.store(0, std::memory_order_release);
    g_running.store(true, std::memory_order_release);

    Result rc = threadCreate(&g_thread, threadEntry, this, nullptr, 0x10000, 0x2E, 2);
    if (R_FAILED(rc)) {
        rc = threadCreate(&g_thread, threadEntry, this, nullptr, 0x10000, 0x2E, -2);
    }
    if (R_FAILED(rc)) {
        g_running.store(false, std::memory_order_release);
        g_lastErr.store(rc, std::memory_order_release);
        return false;
    }

    rc = threadStart(&g_thread);
    if (R_FAILED(rc)) {
        threadClose(&g_thread);
        g_running.store(false, std::memory_order_release);
        g_lastErr.store(rc, std::memory_order_release);
        return false;
    }

    m_threadLive = true;
    return true;
}

void MtpService::requestStop() {
    if (!m_threadLive) return;
    ueventSignal(&g_stopEvent);
}

void MtpService::stop() {
    if (!m_threadLive) return;
    ueventSignal(&g_stopEvent);
    threadWaitForExit(&g_thread);
    threadClose(&g_thread);
    m_threadLive = false;
    g_running.store(false, std::memory_order_release);
    g_serving.store(false, std::memory_order_release);
    g_cachedUsbConnected.store(false, std::memory_order_release);
    g_lastUsbPollNs.store(0, std::memory_order_release);
}

bool MtpService::toggle() {
    if (isActive()) {
        stop();
        return false;
    }
    return start();
}

bool MtpService::isActive() const {
    return m_threadLive && g_running.load(std::memory_order_acquire);
}

MtpSnapshot MtpService::snapshot() const {
    MtpSnapshot out{};
    out.active = isActive();

    const u32 err = g_lastErr.load(std::memory_order_acquire);
    if (err != 0 && !out.active) {
        char buf[48]{};
        if (err == MAKERESULT(Module_Libnx, LibnxError_OutOfMemory)) {
            std::snprintf(buf, sizeof(buf), "Not enough RAM for MTP");
        } else {
            std::snprintf(buf, sizeof(buf), "USB init err 0x%X", err);
        }
        out.errorText = buf;
    }

    if (!out.active) return out;

    const u64 nowNs = armTicksToNs(armGetSystemTick());
    const u64 lastNs = g_lastUsbPollNs.load(std::memory_order_acquire);
    if (lastNs == 0 || (nowNs >= lastNs && (nowNs - lastNs) >= kUsbPollIntervalNs)) {
        std::unique_lock<std::mutex> lk(g_usbMutex, std::try_to_lock);
        if (lk.owns_lock() && g_serving.load(std::memory_order_acquire)) {
            UsbState st = UsbState_Detached;
            if (R_SUCCEEDED(usbDsGetState(&st))) {
                g_cachedUsbConnected.store(st == UsbState_Configured, std::memory_order_release);
            }
            g_lastUsbPollNs.store(nowNs, std::memory_order_release);
        }
    }
    out.usbConnected = g_cachedUsbConnected.load(std::memory_order_acquire);

    const auto& ts = haze::GetTransferStatus();
    const u32 op = ts.op.load(std::memory_order_acquire);
    switch (op) {
        case haze::TransferOp_Receive: out.op = MtpTransferOp::Receive; break;
        case haze::TransferOp_Send:    out.op = MtpTransferOp::Send;    break;
        case haze::TransferOp_Delete:  out.op = MtpTransferOp::Delete;  break;
        default:                       out.op = MtpTransferOp::None;    break;
    }
    out.doneBytes     = ts.done.load(std::memory_order_relaxed);
    out.totalBytes    = ts.total.load(std::memory_order_relaxed);
    out.receivedCount = ts.received.load(std::memory_order_relaxed);
    out.sentCount     = ts.sent.load(std::memory_order_relaxed);

    if (out.op != MtpTransferOp::None) {
        char nameBuf[128]{};
        if (haze::TransferName(nameBuf, sizeof(nameBuf))) {
            out.currentFile = nameBuf;
        }
    }

    return out;
}

} // namespace chrysalis
