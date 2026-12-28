#pragma once
#include <switchu/smi_protocol.hpp>
#include <switch.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <vector>

namespace switchu::smi {

inline uint64_t nextRequestId() {
    static std::atomic<uint64_t> s_nextId{1};
    return s_nextId.fetch_add(1, std::memory_order_relaxed);
}

class StorageWriter {
public:
    explicit StorageWriter(SystemMessage msg, uint64_t requestId = 0) {
        const uint64_t id = (requestId != 0) ? requestId : nextRequestId();
        m_buf.reserve(64);
        m_buf.resize(sizeof(CommandHeader), 0);
        CommandHeader hdr{kCommandMagic, static_cast<uint32_t>(msg), id};
        std::memcpy(m_buf.data(), &hdr, sizeof(hdr));
        m_pos = sizeof(CommandHeader);
        m_requestId = id;
    }

    explicit StorageWriter(Result rc, uint64_t requestId = 0) {
        m_buf.reserve(64);
        m_buf.resize(sizeof(CommandHeader), 0);
        CommandHeader hdr{kCommandMagic, static_cast<uint32_t>(rc), requestId};
        std::memcpy(m_buf.data(), &hdr, sizeof(hdr));
        m_pos = sizeof(CommandHeader);
        m_requestId = requestId;
    }

    uint64_t requestId() const { return m_requestId; }

    template<typename T>
    void push(const T& val) {
        pushBytes(&val, sizeof(T));
    }

    void pushBytes(const void* data, size_t len) {
        if (!data || len == 0) return;
        if (m_pos + len > kStorageSize) return;
        m_buf.resize(m_pos + len);
        std::memcpy(m_buf.data() + m_pos, data, len);
        m_pos += len;
    }

    Result createStorage(AppletStorage& st) const {
        const size_t total = m_pos;
        if (total == 0 || total > kStorageSize)
            return MAKERESULT(Module_Libnx, LibnxError_BadInput);
        Result rc = appletCreateStorage(&st, total);
        if (R_SUCCEEDED(rc)) {
            rc = appletStorageWrite(&st, 0, m_buf.data(), total);
            if (R_FAILED(rc))
                appletStorageClose(&st);
        }
        return rc;
    }

private:
    std::vector<uint8_t> m_buf;
    size_t m_pos = 0;
    uint64_t m_requestId = 0;
};

class StorageReader {
public:
    explicit StorageReader(AppletStorage& st) {
        s64 sz = 0;
        if (R_SUCCEEDED(appletStorageGetSize(&st, &sz)) && sz > 0) {
            const size_t n = std::min<size_t>(static_cast<size_t>(sz), kStorageSize);
            m_buf.resize(n);
            if (R_FAILED(appletStorageRead(&st, 0, m_buf.data(), n)))
                m_buf.clear();
        }
        appletStorageClose(&st);
        m_pos = sizeof(CommandHeader);
    }

    bool valid() const {
        if (m_buf.size() < sizeof(CommandHeader)) return false;
        CommandHeader hdr;
        std::memcpy(&hdr, m_buf.data(), sizeof(hdr));
        return hdr.magic == kCommandMagic;
    }

    uint32_t messageOrResult() const {
        CommandHeader hdr{};
        if (m_buf.size() >= sizeof(hdr))
            std::memcpy(&hdr, m_buf.data(), sizeof(hdr));
        return hdr.message;
    }

    SystemMessage systemMessage() const {
        return static_cast<SystemMessage>(messageOrResult());
    }

    uint64_t requestId() const {
        CommandHeader hdr{};
        if (m_buf.size() >= sizeof(hdr))
            std::memcpy(&hdr, m_buf.data(), sizeof(hdr));
        return hdr.request_id;
    }

    template<typename T>
    bool tryPop(T& out) {
        if (m_pos + sizeof(T) > m_buf.size())
            return false;
        std::memcpy(&out, m_buf.data() + m_pos, sizeof(T));
        m_pos += sizeof(T);
        return true;
    }

    template<typename T>
    T pop() {
        T val{};
        tryPop(val);
        return val;
    }

    const uint8_t* rawAt(size_t offset) const {
        if (offset >= m_buf.size()) return nullptr;
        return m_buf.data() + offset;
    }

    size_t remaining() const {
        return (m_pos < m_buf.size()) ? m_buf.size() - m_pos : 0;
    }

    size_t position() const { return m_pos; }

private:
    std::vector<uint8_t> m_buf;
    size_t m_pos = 0;
};

using StorageFn = Result(*)(AppletStorage*);

inline Result loopWaitStorage(StorageFn fn, AppletStorage* st, bool wait) {
    if (!wait) return fn(st);
    for (uint32_t i = 0; i < kMaxRetries; ++i) {
        if (R_SUCCEEDED(fn(st))) return 0;
        svcSleepThread(kRetrySleepNs);
    }
    return MAKERESULT(Module_Libnx, 0xFF);
}

}
