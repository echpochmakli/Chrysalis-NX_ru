#include "services/MtpService.hpp"
#include <haze.hpp>
#include <haze/transfer_status.hpp>
#include <switch.h>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>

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

} // namespace

void MtpService::threadEntry(void* arg) {
    static_cast<MtpService*>(arg)->runLoop();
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

    auto rc = g_responder.Initialize(&g_reactor, &g_heap);
    if (R_FAILED(rc)) {
        g_lastErr.store(rc.GetValue(), std::memory_order_release);
        std::lock_guard<std::mutex> lk(g_usbMutex);
        g_responder.Finalize();
        g_running.store(false, std::memory_order_release);
        return;
    }

    g_stop.reactor = &g_reactor;
    if (g_reactor.AddConsumer(&g_stop, waiterForUEvent(&g_stopEvent))) {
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
        g_responder.Finalize();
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

void MtpService::stop() {
    if (!m_threadLive) return;
    ueventSignal(&g_stopEvent);
    threadWaitForExit(&g_thread);
    threadClose(&g_thread);
    m_threadLive = false;
    g_running.store(false, std::memory_order_release);
    g_serving.store(false, std::memory_order_release);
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
        std::snprintf(buf, sizeof(buf), "USB init err 0x%X", err);
        out.errorText = buf;
    }

    if (!out.active) return out;

    {
        std::unique_lock<std::mutex> lk(g_usbMutex, std::try_to_lock);
        if (lk.owns_lock() && g_serving.load(std::memory_order_acquire)) {
            UsbState st = UsbState_Detached;
            if (R_SUCCEEDED(usbDsGetState(&st))) {
                out.usbConnected = (st == UsbState_Configured);
            }
        }
    }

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
