#pragma once
#include <cstdint>
#include <string>

namespace chrysalis {

enum class MtpTransferOp {
    None,
    Receive,
    Send,
    Delete,
};

struct MtpSnapshot {
    bool active = false;
    bool usbConnected = false;
    MtpTransferOp op = MtpTransferOp::None;
    uint64_t doneBytes = 0;
    uint64_t totalBytes = 0;
    uint32_t receivedCount = 0;
    uint32_t sentCount = 0;
    std::string currentFile;
    std::string errorText;
};

class MtpService {
public:
    ~MtpService() { stop(); }

    bool start();
    // Non-blocking stop signal for parallel exit fan-out (M-01).
    void requestStop();
    void stop();
    bool toggle();

    bool isActive() const;
    MtpSnapshot snapshot() const;

private:
    static void threadEntry(void* arg);
    void runLoop();

    bool m_threadLive = false;
};

} // namespace chrysalis
