#include "services/SystemInfo.hpp"
#include "core/ClockWrap.hpp"
#include "core/ImageUtil.hpp"
#include "core/WorkerAffinity.hpp"
#include <curl/curl.h>
#include <switch.h>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <set>

namespace fs = std::filesystem;

namespace chrysalis {

namespace {
constexpr uint64_t kNsPerSec  = 1000000000ULL;
constexpr uint64_t kSecPerDay = 86400ULL;

const char* weekdayShort(int wday) {
    static constexpr const char* kNames[7] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    return kNames[(wday >= 0 && wday < 7) ? wday : 0];
}

int parseMonthName(const char* m) {
    static constexpr const char* kM[12] = {
        "Jan","Feb","Mar","Apr","May","Jun","Jul","Aug","Sep","Oct","Nov","Dec"
    };
    for (int i = 0; i < 12; ++i) {
        if (std::strncmp(m, kM[i], 3) == 0) return i + 1;
    }
    return 0;
}

// Parse RFC 7231 HTTP Date header ("Date: Sat, 26 Dec 2026 11:30:00 GMT") -> UTC POSIX seconds
uint64_t parseHttpDateHeader(const std::string& hdr) {
    size_t p = hdr.find("Date:");
    if (p == std::string::npos) p = hdr.find("date:");
    if (p == std::string::npos) return 0;
    p += 5;
    while (p < hdr.size() && (hdr[p] == ' ' || hdr[p] == '\t')) ++p;
    // Skip weekday "Sat, "
    size_t comma = hdr.find(',', p);
    if (comma != std::string::npos && comma - p <= 5) p = comma + 1;
    while (p < hdr.size() && hdr[p] == ' ') ++p;

    int day = 0, year = 0, hour = 0, min = 0, sec = 0;
    char monStr[8]{};
    if (std::sscanf(hdr.c_str() + p, "%d %3s %d %d:%d:%d", &day, monStr, &year, &hour, &min, &sec) != 6)
        return 0;
    int mon = parseMonthName(monStr);
    if (mon < 1 || mon > 12 || year < 2020 || year > 2099 || day < 1 || day > 31) return 0;

    // Civil-to-days (Howard Hinnant algorithm — exact UTC epoch without timezone/timegm issues)
    int y = year - (mon <= 2 ? 1 : 0);
    int era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = static_cast<unsigned>(y - era * 400);
    unsigned doy = (153u * static_cast<unsigned>(mon + (mon > 2 ? -3 : 9)) + 2u) / 5u + static_cast<unsigned>(day) - 1u;
    unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    int64_t days = static_cast<int64_t>(era) * 146097LL + static_cast<int64_t>(doe) - 719468LL;
    if (days < 0) return 0;
    return static_cast<uint64_t>(days) * 86400ULL +
           static_cast<uint64_t>(hour) * 3600ULL +
           static_cast<uint64_t>(min) * 60ULL +
           static_cast<uint64_t>(sec);
}
} // namespace

std::string SystemInfo::formatUidHex(const AccountUid& uid) {
    char buf[36]{};
    std::snprintf(buf, sizeof(buf), "%016llX%016llX",
                  static_cast<unsigned long long>(uid.uid[0]),
                  static_cast<unsigned long long>(uid.uid[1]));
    return buf;
}

void SystemInfo::initialize(nxui::GpuDevice& gpu, nxui::Renderer& ren,
                            const std::string& preferredUidHex) {
    m_stop.store(false);
    loadAllProfiles(gpu, ren, preferredUidHex);
    pollHardware(false);
    pollTelemetry();

    // Query Atmosphère version & EmuNAND status once via spl
    if (R_SUCCEEDED(splInitialize())) {
        u64 ver = 0;
        if (R_SUCCEEDED(splGetConfig(static_cast<SplConfigItem>(65000), &ver))) {
            char vbuf[32]{};
            std::snprintf(vbuf, sizeof(vbuf), "%u.%u.%u",
                          static_cast<unsigned>((ver >> 56) & 0xFF),
                          static_cast<unsigned>((ver >> 48) & 0xFF),
                          static_cast<unsigned>((ver >> 40) & 0xFF));
            m_status.atmosphereVersion = vbuf;
        }
        u64 emu = 0;
        if (R_SUCCEEDED(splGetConfig(static_cast<SplConfigItem>(65007), &emu))) {
            m_status.isEmuNand = (emu != 0);
        }
        splExit();
    }

    float br = 0.7f;
    if (R_SUCCEEDED(lblInitialize())) {
        if (R_SUCCEEDED(lblGetCurrentBrightnessSetting(&br))) {
            m_status.brightness = std::clamp(br, 0.05f, 1.0f);
        }
        lblExit();
    }

    // Scan pdm:qry play events asynchronously on worker core so boot is never blocked!
    scanRecentPlayEventsAsync();
}

void SystemInfo::requestStop() {
    m_stop.store(true);
    m_pdmCv.notify_all();
}

void SystemInfo::shutdown() {
    requestStop();
    if (m_pdmThread.joinable()) m_pdmThread.join();
    m_profileAvatar = nullptr;
    m_accounts.clear();
    m_activeAccountIdx = -1;
}

void SystemInfo::update(float dt, bool use24Hour, bool wantThermal) {
    // Mirror latest background-polled SoC/PCB temperatures into status snapshot (lock-free)
    const float soc = m_socTempC.load(std::memory_order_relaxed);
    if (soc > 0.f) m_status.socTempC = static_cast<int>(soc + 0.5f);
    const float pcb = m_pcbTempC.load(std::memory_order_relaxed);
    if (pcb > 0.f) m_status.pcbTempC = static_cast<int>(pcb + 0.5f);

    m_pollTimer += dt;
    if (m_pollTimer >= 1.5f || use24Hour != m_last24h) {
        m_pollTimer = 0.f;
        m_last24h = use24Hour;
        pollHardware(use24Hour);
    }
    m_telemetryTimer += dt;
    if (m_telemetryTimer >= 3.0f) {
        m_telemetryTimer = 0.f;
        m_status.isDocked = (appletGetOperationMode() == AppletOperationMode_Console);
        if (wantThermal) {
            pollTelemetry();
        }
    }
}

void SystemInfo::pollSocTempScoped() {
    float soc = -1.0f;
    float pcb = -1.0f;
    if (R_SUCCEEDED(tsInitialize())) {
        if (hosversionAtLeast(14, 0, 0)) {
            TsSession s1{};
            if (R_SUCCEEDED(tsOpenSession(&s1, TsDeviceCode_LocationInternal))) {
                float t = 0.f;
                if (R_SUCCEEDED(tsSessionGetTemperature(&s1, &t)) && t > 0.f && t < 150.f) {
                    soc = t;
                }
                tsSessionClose(&s1);
            }
            TsSession s2{};
            if (R_SUCCEEDED(tsOpenSession(&s2, TsDeviceCode_LocationExternal))) {
                float t = 0.f;
                if (R_SUCCEEDED(tsSessionGetTemperature(&s2, &t)) && t > 0.f && t < 150.f) {
                    pcb = t;
                }
                tsSessionClose(&s2);
            }
        } else {
            s32 s = 0, p = 0;
            if (R_SUCCEEDED(tsGetTemperatureMilliC(TsLocation_Internal, &s)) && s > 0) {
                soc = static_cast<float>(s) / 1000.0f;
            }
            if (R_SUCCEEDED(tsGetTemperatureMilliC(TsLocation_External, &p)) && p > 0) {
                pcb = static_cast<float>(p) / 1000.0f;
            }
        }
        tsExit();
    }
    m_socTempC.store(soc, std::memory_order_relaxed);
    if (pcb > 0.f) {
        m_pcbTempC.store(pcb, std::memory_order_relaxed);
    }
}

void SystemInfo::pollTelemetry() {
    m_status.isDocked = (appletGetOperationMode() == AppletOperationMode_Console);

    // GPU clock speed in MHz via clkrst (read-only, strictly scoped open-query-close;
    // SoC/PCB temperature is polled exclusively on m_pdmThread via pollSocTempScoped()).
    if (R_SUCCEEDED(clkrstInitialize())) {
        ClkrstSession sess{};
        if (R_SUCCEEDED(clkrstOpenSession(&sess, PcvModuleId_GPU, 3))) {
            u32 hz = 0;
            if (R_SUCCEEDED(clkrstGetClockRate(&sess, &hz))) {
                m_status.gpuMhz = static_cast<int>(hz / 1000000u);
            }
            clkrstCloseSession(&sess);
        }
        clkrstExit();
    }
}

void SystemInfo::pollHardware(bool use24Hour) {
    u32 charge = 100;
    if (R_SUCCEEDED(psmGetBatteryChargePercentage(&charge))) {
        m_status.batteryPercent = std::clamp(static_cast<int>(charge), 0, 100);
    }
    PsmChargerType charger = PsmChargerType_Unconnected;
    if (R_SUCCEEDED(psmGetChargerType(&charger))) {
        m_status.charging = (charger != PsmChargerType_Unconnected);
    }

    NifmInternetConnectionType connType = NifmInternetConnectionType_WiFi;
    u32 wifiStr = 0;
    NifmInternetConnectionStatus connStatus = NifmInternetConnectionStatus_ConnectingUnknown1;
    if (R_SUCCEEDED(nifmGetInternetConnectionStatus(&connType, &wifiStr, &connStatus))) {
        m_status.wifiConnected = (connStatus == NifmInternetConnectionStatus_Connected);
        m_status.wifiStrength = std::clamp(static_cast<int>(wifiStr), 0, 3);
    } else {
        m_status.wifiConnected = false;
        m_status.wifiStrength = 0;
    }

    const uint64_t nowPosix = chrysalis::clock::nowUtcSec();

    int year = 1970, month = 1, day = 1, hour = 0, minute = 0, second = 0, wday = 0;
    std::tm tmBuf{};
    if (chrysalis::clock::toLocalTm(nowPosix, tmBuf)) {
        year   = tmBuf.tm_year + 1900;
        month  = tmBuf.tm_mon + 1;
        day    = tmBuf.tm_mday;
        hour   = tmBuf.tm_hour;
        minute = tmBuf.tm_min;
        second = tmBuf.tm_sec;
        wday   = tmBuf.tm_wday;
    }

    m_status.localYear   = year;
    m_status.localMonth  = month;
    m_status.localDay    = day;
    m_status.localHour   = hour;
    m_status.localMinute = minute;

    char clk[32]{};
    if (use24Hour) {
        std::snprintf(clk, sizeof(clk), "%02d:%02d", hour, minute);
    } else {
        int hr = hour % 12;
        if (hr == 0) hr = 12;
        const char* ampm = (hour >= 12) ? "PM" : "AM";
        std::snprintf(clk, sizeof(clk), "%d:%02d %s", hr, minute, ampm);
    }
    m_status.clockText = clk;

    char dtBuf[32]{};
    std::snprintf(dtBuf, sizeof(dtBuf), "%02d/%02d/%04d", month, day, year);
    m_status.dateText = dtBuf;

    // Build 7-day labels ending with today (aligned to TRUE local midnight!)
    const uint64_t secsToday = static_cast<uint64_t>(hour) * 3600ULL
                             + static_cast<uint64_t>(minute) * 60ULL
                             + static_cast<uint64_t>(second);
    m_todayMidnightUtc = (nowPosix > secsToday) ? (nowPosix - secsToday) : 0;

    for (int i = 0; i < 7; ++i) {
        int wd = (wday - (6 - i) + 7) % 7;
        m_status.dayLabels[i] = weekdayShort(wd);
    }
}

void SystemInfo::loadAllProfiles(nxui::GpuDevice& gpu, nxui::Renderer& ren,
                                 const std::string& preferredUidHex) {
    m_accounts.clear();
    m_activeAccountIdx = -1;
    m_profileAvatar = nullptr;
    m_profileName = "Player";

    AccountUid list[8]{};
    s32 count = 0;
    if (R_FAILED(accountListAllUsers(list, 8, &count)) || count <= 0) {
        AccountUid single{};
        if (R_SUCCEEDED(accountGetPreselectedUser(&single)) && accountUidIsValid(&single)) {
            list[0] = single;
            count = 1;
        } else if (R_SUCCEEDED(accountGetLastOpenedUser(&single)) && accountUidIsValid(&single)) {
            list[0] = single;
            count = 1;
        }
    }

    AccountUid lastOpened{};
    bool hasLast = (R_SUCCEEDED(accountGetLastOpenedUser(&lastOpened)) && accountUidIsValid(&lastOpened));
    if (!hasLast) {
        hasLast = (R_SUCCEEDED(accountGetPreselectedUser(&lastOpened)) && accountUidIsValid(&lastOpened));
    }

    for (s32 i = 0; i < count; ++i) {
        if (!accountUidIsValid(&list[i])) continue;
        UserAccountInfo acc;
        acc.uid = list[i];
        acc.uidHex = formatUidHex(list[i]);
        acc.nickname = "Player " + std::to_string(i + 1);

        AccountProfile profile{};
        if (R_SUCCEEDED(accountGetProfile(&profile, list[i]))) {
            AccountProfileBase base{};
            AccountUserData udata{};
            if (R_SUCCEEDED(accountProfileGet(&profile, &udata, &base))) {
                base.nickname[sizeof(base.nickname) - 1] = '\0';
                if (base.nickname[0] != '\0') acc.nickname = base.nickname;
            }
            u32 imgSize = 0;
            if (R_SUCCEEDED(accountProfileGetImageSize(&profile, &imgSize)) && imgSize > 0 && imgSize <= 512 * 1024) {
                std::vector<uint8_t> jpeg(imgSize);
                u32 outSize = 0;
                if (R_SUCCEEDED(accountProfileLoadImage(&profile, jpeg.data(), jpeg.size(), &outSize)) && outSize > 0) {
                    auto decoded = img::decodeMemory(jpeg.data(), outSize, 128);
                    if (decoded.valid()) {
                        auto tex = std::make_unique<nxui::Texture>();
                        if (tex->loadFromPixels(gpu, ren, decoded.rgba.data(), decoded.width, decoded.height)) {
                            acc.avatar = std::move(tex);
                        }
                    }
                }
            }
            accountProfileClose(&profile);
        }
        m_accounts.push_back(std::move(acc));
    }

    if (m_accounts.empty()) return;

    int chosen = 0;
    if (!preferredUidHex.empty()) {
        for (int i = 0; i < static_cast<int>(m_accounts.size()); ++i) {
            if (m_accounts[i].uidHex == preferredUidHex) { chosen = i; break; }
        }
    } else if (hasLast) {
        for (int i = 0; i < static_cast<int>(m_accounts.size()); ++i) {
            if (m_accounts[i].uid.uid[0] == lastOpened.uid[0] &&
                m_accounts[i].uid.uid[1] == lastOpened.uid[1]) {
                chosen = i;
                break;
            }
        }
    }
    setActiveAccount(chosen);
}

AccountUid SystemInfo::activeAccountUid() const {
    if (m_activeAccountIdx >= 0 && m_activeAccountIdx < static_cast<int>(m_accounts.size()))
        return m_accounts[m_activeAccountIdx].uid;
    return AccountUid{};
}

std::string SystemInfo::activeAccountUidHex() const {
    if (m_activeAccountIdx >= 0 && m_activeAccountIdx < static_cast<int>(m_accounts.size()))
        return m_accounts[m_activeAccountIdx].uidHex;
    return {};
}

void SystemInfo::setActiveAccount(int idx) {
    if (idx < 0 || idx >= static_cast<int>(m_accounts.size())) return;
    m_activeAccountIdx = idx;
    m_profileName = m_accounts[idx].nickname;
    m_profileAvatar = (m_accounts[idx].avatar && m_accounts[idx].avatar->valid())
                    ? m_accounts[idx].avatar.get() : nullptr;
}

void SystemInfo::setActiveAccountByHex(const std::string& uidHex) {
    for (int i = 0; i < static_cast<int>(m_accounts.size()); ++i) {
        if (m_accounts[i].uidHex == uidHex) {
            setActiveAccount(i);
            return;
        }
    }
}

void SystemInfo::scanRecentPlayEventsAsync() {
    if (m_pdmThread.joinable()) {
        m_stop.store(true);
        m_pdmCv.notify_all();
        m_pdmThread.join();
        m_stop.store(false);
    }
    const uint64_t midnight = m_todayMidnightUtc;
    std::vector<AccountUid> accUids;
    accUids.reserve(m_accounts.size());
    for (const auto& a : m_accounts) {
        if (accountUidIsValid(&a.uid)) accUids.push_back(a.uid);
    }
    m_pdmThread = std::thread([this, midnight, accUids = std::move(accUids)]() {
        moveToWorkerCores();

        // Poll initial SoC temperature immediately (scoped open-query-close) and schedule every ~3s
        pollSocTempScoped();
        auto nextTempPoll = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        auto maybePollTemp = [&]() {
            const auto now = std::chrono::steady_clock::now();
            if (now >= nextTempPoll) {
                pollSocTempScoped();
                nextTempPoll = now + std::chrono::seconds(3);
            }
        };

        auto queryOneTitle = [&](uint64_t tid) -> GameActivityStats {
            GameActivityStats gs{};
            gs.titleId = tid;
            if (tid != 0 && !m_stop.load()) {
                PdmPlayStatistics st{};
                // Pass flag=true on [10.0.0+] so titles logged with PdmPlayLogPolicy_Unknown3 (3)
                // aren't filtered out by Horizon OS! Runs solely on background m_pdmThread.
                Result rc = pdmqryQueryPlayStatisticsByApplicationId(tid, true, &st);
                if (m_stop.load()) return gs;
                if (R_FAILED(rc) || (st.playtime == 0 && st.total_launches == 0)) {
                    PdmPlayStatistics st2{};
                    if (R_SUCCEEDED(pdmqryQueryPlayStatisticsByApplicationId(tid, false, &st2)) &&
                        (st2.playtime > st.playtime || st2.total_launches > st.total_launches)) {
                        st = st2;
                        rc = 0;
                    }
                }
                if (m_stop.load()) return gs;
                // Full account-level fallback: sum lifetime playtime/launches across all console accounts
                // when the system-wide query returns zero/filtered stats.
                if (R_FAILED(rc) || (st.playtime == 0 && st.total_launches == 0)) {
                    PdmPlayStatistics sumAcc{};
                    bool anyAccOk = false;
                    for (const AccountUid& uid : accUids) {
                        if (m_stop.load()) return gs;
                        PdmPlayStatistics st3{};
                        Result arc = pdmqryQueryPlayStatisticsByApplicationIdAndUserAccountId(tid, uid, true, &st3);
                        if (m_stop.load()) return gs;
                        if (R_FAILED(arc) || (st3.playtime == 0 && st3.total_launches == 0)) {
                            PdmPlayStatistics st4{};
                            if (R_SUCCEEDED(pdmqryQueryPlayStatisticsByApplicationIdAndUserAccountId(tid, uid, false, &st4)) &&
                                (st4.playtime > st3.playtime || st4.total_launches > st3.total_launches)) {
                                st3 = st4;
                                arc = 0;
                            }
                        }
                        if (R_SUCCEEDED(arc) && (st3.playtime > 0 || st3.total_launches > 0)) {
                            anyAccOk = true;
                            sumAcc.playtime += st3.playtime;
                            sumAcc.total_launches += st3.total_launches;
                            const u64 f3 = st3.first_timestamp_user ? st3.first_timestamp_user : st3.first_timestamp_network;
                            const u64 l3 = st3.last_timestamp_user  ? st3.last_timestamp_user  : st3.last_timestamp_network;
                            if (f3 > 0 && (sumAcc.first_timestamp_user == 0 || f3 < sumAcc.first_timestamp_user))
                                sumAcc.first_timestamp_user = f3;
                            if (l3 > sumAcc.last_timestamp_user)
                                sumAcc.last_timestamp_user = l3;
                        }
                    }
                    if (anyAccOk) {
                        st = sumAcc;
                        rc = 0;
                    }
                }
                if (R_SUCCEEDED(rc)) {
                    gs.totalPlaySec     = st.playtime / kNsPerSec;
                    gs.timesPlayed      = st.total_launches;
                    gs.avgPlaySec       = (st.total_launches > 0) ? (gs.totalPlaySec / st.total_launches) : 0;
                    gs.firstPlayedPosix = st.first_timestamp_user ? st.first_timestamp_user : st.first_timestamp_network;
                    gs.lastPlayedPosix  = st.last_timestamp_user  ? st.last_timestamp_user  : st.last_timestamp_network;
                    gs.hasData          = (gs.totalPlaySec > 0 || gs.timesPlayed > 0);
                }
            }
            return gs;
        };

        auto drainPriority = [&]() {
            while (!m_stop.load()) {
                uint64_t tid = 0;
                {
                    std::lock_guard<std::mutex> lk(m_pdmMutex);
                    if (m_pdmPriorityQueue.empty()) break;
                    tid = m_pdmPriorityQueue.front();
                    m_pdmPriorityQueue.pop_front();
                    if (m_statsCache.find(tid) != m_statsCache.end()) continue;
                }
                GameActivityStats gs = queryOneTitle(tid);
                {
                    std::lock_guard<std::mutex> lk(m_pdmMutex);
                    auto dit = m_dailyByTid.find(tid);
                    if (dit != m_dailyByTid.end()) {
                        gs.dailyHours = dit->second;
                        for (float h : gs.dailyHours) if (h > 0.001f) gs.hasData = true;
                    }
                    m_statsCache[tid] = gs;
                }
                m_statsRevision.fetch_add(1, std::memory_order_relaxed);
                maybePollTemp();
            }
        };

        // Brief settle so boot & first-frame focus requests get priority immediately
        for (int w = 0; w < 8 && !m_stop.load(); ++w) {
            drainPriority();
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }

        // 1. Discover FULL lifetime Title ID set (installed apps + account play history + applet events)
        std::set<uint64_t> allTids;

        // 1a. All installed Switch applications via already-open ns session (ensures MostPlayed covers entire library!)
        {
            constexpr s32 kNsChunk = 32;
            NsApplicationRecord records[kNsChunk]{};
            s32 offset = 0;
            while (!m_stop.load() && offset < 1024) {
                s32 count = 0;
                if (R_FAILED(nsListApplicationRecord(records, kNsChunk, offset, &count)) || count <= 0) break;
                for (s32 i = 0; i < count; ++i) {
                    if (records[i].application_id != 0) allTids.insert(records[i].application_id);
                }
                offset += count;
                if (count < kNsChunk) break;
            }
        }

        // 1b. Per-account recently played applications via pdm:qry (includes previously played/uninstalled titles!)
        {
            std::vector<u64> recentIds(256);
            for (const AccountUid& uid : accUids) {
                if (m_stop.load()) break;
                s32 got = 0;
                Result rc = pdmqryQueryRecentlyPlayedApplication(uid, true, recentIds.data(),
                                                                 static_cast<s32>(recentIds.size()), &got);
                if (R_FAILED(rc) || got <= 0) {
                    got = 0;
                    rc = pdmqryQueryRecentlyPlayedApplication(uid, false, recentIds.data(),
                                                              static_cast<s32>(recentIds.size()), &got);
                }
                if (R_SUCCEEDED(rc) && got > 0) {
                    for (s32 i = 0; i < got; ++i) {
                        if (recentIds[i] != 0) allTids.insert(recentIds[i]);
                    }
                }
            }
        }

        // 1c. 7-day recent play-event scan + broader lifetime TID discovery across available applet events
        if (midnight != 0 && !m_stop.load()) {
            const uint64_t windowStart = (midnight > 6 * kSecPerDay) ? (midnight - 6 * kSecPerDay) : 0;
            static constexpr s32 kChunk = 256;
            std::vector<PdmAppletEvent> buf(kChunk);
            std::unordered_map<uint64_t, uint64_t> activeStart;
            std::unordered_map<uint64_t, std::array<float, 7>> dailyByTid;
            std::array<float, 7> dailyTotal{};

            s32 startIdx = 0, endIdx = 0;
            {
                s32 totalEntries = 0;
                if (R_SUCCEEDED(pdmqryGetAvailablePlayEventRange(&totalEntries, &startIdx, &endIdx)) && endIdx > startIdx) {
                    // Range populated
                }
            }
            const s32 recentStart = (endIdx > startIdx) ? std::max<s32>(startIdx, endIdx - 4096) : 0;
            s32 index = recentStart;
            bool usePolicy3 = true;
            for (int iter = 0; iter < 24 && !m_stop.load(); ++iter) {
                drainPriority();
                maybePollTemp();
                s32 outCount = 0;
                Result rc = pdmqryQueryAppletEvent(index, usePolicy3, buf.data(), kChunk, &outCount);
                if (R_FAILED(rc) && usePolicy3 && iter == 0) {
                    usePolicy3 = false;
                    rc = pdmqryQueryAppletEvent(index, false, buf.data(), kChunk, &outCount);
                }
                if (R_FAILED(rc) || outCount <= 0) break;

                for (s32 i = 0; i < outCount; ++i) {
                    const auto& ev = buf[i];
                    if (ev.program_id == 0) continue;
                    allTids.insert(ev.program_id);
                    uint64_t ts = ev.timestamp_user ? ev.timestamp_user : ev.timestamp_network;
                    if (ts == 0) continue;

                    if (ev.event_type == PdmAppletEventType_Launch ||
                        ev.event_type == PdmAppletEventType_InFocus) {
                        activeStart[ev.program_id] = ts;
                    } else if (ev.event_type == PdmAppletEventType_OutOfFocus ||
                               ev.event_type == PdmAppletEventType_OutOfFocus4 ||
                               ev.event_type == PdmAppletEventType_Exit ||
                               ev.event_type == PdmAppletEventType_Exit5 ||
                               ev.event_type == PdmAppletEventType_Exit6) {
                        auto it = activeStart.find(ev.program_id);
                        if (it != activeStart.end()) {
                            const uint64_t t0 = it->second;
                            activeStart.erase(it);
                            if (ts > t0 && (ts - t0) < 16 * 3600ULL && ts >= windowStart) {
                                uint64_t cur = std::max(t0, windowStart);
                                while (cur < ts) {
                                    const int dayIdx = static_cast<int>((cur - windowStart) / kSecPerDay);
                                    if (dayIdx < 0 || dayIdx >= 7) break;
                                    const uint64_t dayEnd = windowStart + static_cast<uint64_t>(dayIdx + 1) * kSecPerDay;
                                    const uint64_t segEnd = std::min(ts, dayEnd);
                                    const float hrs = static_cast<float>(segEnd - cur) / 3600.f;
                                    dailyByTid[ev.program_id][dayIdx] += hrs;
                                    dailyTotal[dayIdx] += hrs;
                                    cur = segEnd;
                                }
                            }
                        }
                    }
                }
                index = static_cast<s32>(buf[outCount - 1].entry_index) + 1;
                if (outCount < kChunk) break;
            }

            // Scan earlier history beyond the last 4096 events (up to 20,480 older events) to catch
            // historic titles played months/years ago so lifetime totals are never truncated!
            if (recentStart > startIdx && !m_stop.load()) {
                s32 histIdx = std::max<s32>(startIdx, recentStart - 20480);
                for (int iter = 0; iter < 80 && histIdx < recentStart && !m_stop.load(); ++iter) {
                    drainPriority();
                    maybePollTemp();
                    s32 outCount = 0;
                    Result rc = pdmqryQueryAppletEvent(histIdx, usePolicy3, buf.data(), kChunk, &outCount);
                    if (R_FAILED(rc) || outCount <= 0) break;
                    for (s32 i = 0; i < outCount; ++i) {
                        if (buf[i].program_id != 0) allTids.insert(buf[i].program_id);
                    }
                    const s32 nextIdx = static_cast<s32>(buf[outCount - 1].entry_index) + 1;
                    if (nextIdx <= histIdx) break;
                    histIdx = nextIdx;
                    if (outCount < kChunk) break;
                }
            }

            {
                std::lock_guard<std::mutex> lk(m_pdmMutex);
                m_dailyByTid = std::move(dailyByTid);
                m_dailyTotal = dailyTotal;
                for (auto& [tid, gs] : m_statsCache) {
                    auto dit = m_dailyByTid.find(tid);
                    if (dit != m_dailyByTid.end()) {
                        gs.dailyHours = dit->second;
                        for (float h : gs.dailyHours) if (h > 0.001f) gs.hasData = true;
                    }
                }
                m_eventsScanned = true;
            }
            m_statsRevision.fetch_add(1, std::memory_order_relaxed);
        }

        std::vector<uint64_t> backgroundTids(allTids.begin(), allTids.end());

        // 2. Gently pre-warm full lifetime stats off the UI thread (always yielding to priority hover requests!)
        int batchCount = 0;
        for (uint64_t tid : backgroundTids) {
            if (m_stop.load()) break;
            drainPriority();
            maybePollTemp();
            bool alreadyCached = false;
            {
                std::lock_guard<std::mutex> lk(m_pdmMutex);
                alreadyCached = (m_statsCache.find(tid) != m_statsCache.end());
            }
            if (alreadyCached) continue;
            GameActivityStats gs = queryOneTitle(tid);
            {
                std::lock_guard<std::mutex> lk(m_pdmMutex);
                auto dit = m_dailyByTid.find(tid);
                if (dit != m_dailyByTid.end()) {
                    gs.dailyHours = dit->second;
                    for (float h : gs.dailyHours) if (h > 0.001f) gs.hasData = true;
                }
                m_statsCache[tid] = gs;
            }
            if (++batchCount >= 8) {
                batchCount = 0;
                m_statsRevision.fetch_add(1, std::memory_order_relaxed);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        if (batchCount > 0) {
            m_statsRevision.fetch_add(1, std::memory_order_relaxed);
        }

        // 3. Keep serving on-demand priority focus queries + 3s scoped SoC temp poll until shutdown
        while (!m_stop.load()) {
            drainPriority();
            maybePollTemp();
            std::unique_lock<std::mutex> lk(m_pdmMutex);
            m_pdmCv.wait_until(lk, nextTempPoll, [&] {
                return m_stop.load() || !m_pdmPriorityQueue.empty();
            });
        }
    });
}

GameActivityStats SystemInfo::getGameActivity(uint64_t titleId) {
    if (titleId == 0) return {};
    bool wake = false;
    {
        std::lock_guard<std::mutex> lk(m_pdmMutex);
        auto it = m_statsCache.find(titleId);
        if (it != m_statsCache.end())
            return it->second;

        // NEVER call pdmqry on the main UI thread (can block 2-4 seconds per game!).
        // Queue async lookup on the background worker and return immediately (0.001 ms).
        if (m_pdmRequested.insert(titleId).second) {
            m_pdmPriorityQueue.push_front(titleId);
            if (m_pdmPriorityQueue.size() > 2048) {
                m_pdmRequested.erase(m_pdmPriorityQueue.back());
                m_pdmPriorityQueue.pop_back();
            }
            wake = true;
        }
    }
    if (wake) m_pdmCv.notify_one();
    GameActivityStats empty{};
    empty.titleId = titleId;
    return empty;
}

GameActivityStats SystemInfo::getOverallActivity() {
    std::lock_guard<std::mutex> lk(m_pdmMutex);
    GameActivityStats out{};
    out.dailyHours = m_dailyTotal;
    for (const auto& [tid, st] : m_statsCache) {
        out.totalPlaySec += st.totalPlaySec;
        out.timesPlayed += st.timesPlayed;
        if (st.firstPlayedPosix > 0 && (out.firstPlayedPosix == 0 || st.firstPlayedPosix < out.firstPlayedPosix))
            out.firstPlayedPosix = st.firstPlayedPosix;
        if (st.lastPlayedPosix > out.lastPlayedPosix)
            out.lastPlayedPosix = st.lastPlayedPosix;
    }
    if (out.timesPlayed > 0)
        out.avgPlaySec = out.totalPlaySec / out.timesPlayed;
    out.hasData = (out.totalPlaySec > 0 || out.timesPlayed > 0);
    return out;
}

std::vector<PlayStatSummary> SystemInfo::topPlayedGames(size_t maxCount) const {
    std::vector<PlayStatSummary> out;
    {
        std::lock_guard<std::mutex> lk(m_pdmMutex);
        out.reserve(m_statsCache.size());
        for (const auto& [tid, st] : m_statsCache) {
            if (tid == 0 || (st.totalPlaySec == 0 && st.timesPlayed == 0)) continue;
            PlayStatSummary s;
            s.titleId = tid;
            s.playTimeSeconds = st.totalPlaySec;
            s.playCount = st.timesPlayed;
            s.lastPlayedTimestamp = st.lastPlayedPosix;
            out.push_back(s);
        }
    }
    std::sort(out.begin(), out.end(), [](const PlayStatSummary& a, const PlayStatSummary& b) {
        if (a.playTimeSeconds != b.playTimeSeconds) return a.playTimeSeconds > b.playTimeSeconds;
        if (a.playCount != b.playCount) return a.playCount > b.playCount;
        return a.lastPlayedTimestamp > b.lastPlayedTimestamp;
    });
    if (maxCount > 0 && out.size() > maxCount) {
        out.resize(maxCount);
    }
    return out;
}

std::unordered_map<uint64_t, uint64_t> SystemInfo::playSecondsSnapshot() const {
    std::unordered_map<uint64_t, uint64_t> out;
    std::lock_guard<std::mutex> lk(m_pdmMutex);
    out.reserve(m_statsCache.size() * 2 + 1);
    for (const auto& [tid, st] : m_statsCache) {
        if (tid != 0 && st.totalPlaySec > 0) {
            out[tid] = st.totalPlaySec;
        }
    }
    return out;
}

void SystemInfo::setBrightness(float b) {
    m_status.brightness = std::clamp(b, 0.05f, 1.0f);
    if (R_SUCCEEDED(lblInitialize())) {
        lblSetCurrentBrightnessSetting(m_status.brightness);
        lblExit();
    }
}

static int sysUtilProgressCb(void* clientp, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    auto* stop = static_cast<const std::atomic<bool>*>(clientp);
    return (stop && stop->load()) ? 1 : 0;
}

bool SystemInfo::syncClockFromHttps(std::string& outMsg, const std::atomic<bool>* stop) {
    if (stop && stop->load()) {
        outMsg = "Cancelled.";
        return false;
    }
    CURL* curl = curl_easy_init();
    if (!curl) {
        outMsg = "Could not initialize HTTP client.";
        return false;
    }
    std::string headers;
    auto hdrCb = +[](char* ptr, size_t size, size_t nmemb, void* userdata) -> size_t {
        static_cast<std::string*>(userdata)->append(ptr, size * nmemb);
        return size * nmemb;
    };
    curl_easy_setopt(curl, CURLOPT_NOBODY, 1L);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, hdrCb);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &headers);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 8L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L); // Intentional: clock may be skewed before sync!
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "ChrysalisNX/1.0");
    if (stop) {
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, sysUtilProgressCb);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, const_cast<std::atomic<bool>*>(stop));
    }

    uint64_t utcSec = 0;
    for (const char* url : {"https://cloudflare.com/", "https://google.com/", "http://neverssl.com/"}) {
        if (stop && stop->load()) break;
        headers.clear();
        curl_easy_setopt(curl, CURLOPT_URL, url);
        if (curl_easy_perform(curl) == CURLE_OK) {
            utcSec = parseHttpDateHeader(headers);
            if (utcSec > 1700000000ULL) break;
        }
    }
    curl_easy_cleanup(curl);

    if (utcSec == 0) {
        outMsg = "Clock sync failed — check Wi-Fi connection.";
        return false;
    }

    Result rc1 = MAKERESULT(Module_Libnx, 1);
    Result rc2 = MAKERESULT(Module_Libnx, 1);
    if (R_SUCCEEDED(timeInitialize())) {
        rc1 = timeSetCurrentTime(TimeType_UserSystemClock, utcSec);
        rc2 = timeSetCurrentTime(TimeType_NetworkSystemClock, utcSec);
        timeExit();
    }
    if (R_FAILED(rc1) && R_FAILED(rc2)) {
        char buf[64]{};
        std::snprintf(buf, sizeof(buf), "Could not set system clock (0x%08X).", rc1);
        outMsg = buf;
        return false;
    }
    chrysalis::clock::seedTime(utcSec, chrysalis::clock::tzOffsetSec());
    outMsg = "System clock synced via HTTPS (" + formatDate(utcSec) + ")!";
    return true;
}

bool SystemInfo::setManualClock(int year, int month, int day, int hour, int minute, std::string& outMsg) {
    TimeCalendarTime cal{};
    cal.year   = static_cast<u16>(std::clamp(year, 2020, 2060));
    cal.month  = static_cast<u8>(std::clamp(month, 1, 12));
    cal.day    = static_cast<u8>(std::clamp(day, 1, 31));
    cal.hour   = static_cast<u8>(std::clamp(hour, 0, 23));
    cal.minute = static_cast<u8>(std::clamp(minute, 0, 59));
    cal.second = 0;

    if (R_FAILED(timeInitialize())) {
        outMsg = "Time service busy.";
        return false;
    }
    u64 posixOut = 0;
    s32 totalOut = 0;
    Result rc = timeToPosixTimeWithMyRule(&cal, &posixOut, 1, &totalOut);
    if (R_FAILED(rc) || totalOut <= 0 || posixOut == 0) {
        timeExit();
        outMsg = "Invalid date/time.";
        return false;
    }
    Result rcSet = timeSetCurrentTime(TimeType_UserSystemClock, static_cast<u64>(posixOut));
    int32_t tzOff = chrysalis::clock::tzOffsetSec();
    if (R_SUCCEEDED(rcSet)) {
        TimeCalendarTime c2{};
        TimeCalendarAdditionalInfo info{};
        if (R_SUCCEEDED(timeToCalendarTimeWithMyRule(posixOut, &c2, &info))) {
            tzOff = info.offset;
        }
    }
    timeExit();
    if (R_FAILED(rcSet)) {
        char buf[64]{};
        std::snprintf(buf, sizeof(buf), "Set time failed (0x%08X).", rcSet);
        outMsg = buf;
        return false;
    }
    chrysalis::clock::seedTime(posixOut, tzOff);
    outMsg = "System clock updated!";
    return true;
}

std::string SystemInfo::runPingTest(const std::atomic<bool>* stop) {
    if (stop && stop->load()) return "Cancelled";
    CURL* curl = curl_easy_init();
    if (!curl) return "HTTP init failed";
    auto discard = +[](void*, size_t s, size_t n, void*) -> size_t { return s * n; };
    curl_easy_setopt(curl, CURLOPT_URL, "https://speed.cloudflare.com/__down?bytes=262144");
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, discard);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    if (stop) {
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, sysUtilProgressCb);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, const_cast<std::atomic<bool>*>(stop));
    }

    const auto t0 = std::chrono::steady_clock::now();
    CURLcode res = curl_easy_perform(curl);
    double connectSec = 0.0;
    double dlSpeed = 0.0;
    curl_easy_getinfo(curl, CURLINFO_CONNECT_TIME, &connectSec);
    curl_easy_getinfo(curl, CURLINFO_SPEED_DOWNLOAD, &dlSpeed);
    curl_easy_cleanup(curl);

    if (res != CURLE_OK) {
        return std::string("Offline / error: ") + curl_easy_strerror(res);
    }
    const auto totalMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    char buf[96]{};
    const int pingMs = std::max(1, static_cast<int>(connectSec * 1000.0));
    const double mbps = (dlSpeed * 8.0) / 1000000.0;
    std::snprintf(buf, sizeof(buf), "Ping %d ms  •  %.1f Mbps  (total %lld ms)",
                  pingMs, mbps, static_cast<long long>(totalMs));
    return buf;
}

std::string SystemInfo::runSdBenchmark(const std::atomic<bool>* stop) {
    constexpr size_t kChunk = 256 * 1024;
    constexpr size_t kChunks = 32; // 8 MiB fast sequential test (~0.4s)
    constexpr size_t kTotalBytes = kChunk * kChunks;
    const std::string testPath = "sdmc:/switch/ChrysalisNX/.sd_bench.tmp";
    std::vector<uint8_t> buf(kChunk, 0x5Au);

    const auto tw0 = std::chrono::steady_clock::now();
    {
        FILE* f = std::fopen(testPath.c_str(), "wb");
        if (!f) return "SD write failed";
        for (size_t i = 0; i < kChunks; ++i) {
            if ((stop && stop->load()) || std::fwrite(buf.data(), 1, kChunk, f) != kChunk) {
                std::fclose(f);
                std::error_code ec;
                fs::remove(testPath, ec);
                return (stop && stop->load()) ? "Cancelled" : "SD write incomplete";
            }
        }
        std::fflush(f);
        std::fclose(f);
    }
    const double writeSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - tw0).count();

    const auto tr0 = std::chrono::steady_clock::now();
    {
        FILE* f = std::fopen(testPath.c_str(), "rb");
        if (!f) {
            std::error_code ec;
            fs::remove(testPath, ec);
            return "SD read failed";
        }
        for (size_t i = 0; i < kChunks; ++i) {
            (void)std::fread(buf.data(), 1, kChunk, f);
        }
        std::fclose(f);
    }
    const double readSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - tr0).count();

    std::error_code ec;
    fs::remove(testPath, ec);

    const double wMBs = (writeSec > 0.001) ? ((kTotalBytes / (1024.0 * 1024.0)) / writeSec) : 0.0;
    const double rMBs = (readSec  > 0.001) ? ((kTotalBytes / (1024.0 * 1024.0)) / readSec)  : 0.0;
    char out[96]{};
    std::snprintf(out, sizeof(out), "Read %.1f MB/s  •  Write %.1f MB/s", rMBs, wMBs);
    return out;
}

std::string SystemInfo::formatDuration(uint64_t seconds) {
    if (seconds == 0) return "Unplayed";
    if (seconds < 60) return "< 1m";
    uint64_t totalMin = seconds / 60;
    uint64_t hrs = totalMin / 60;
    uint64_t mins = totalMin % 60;
    char buf[32]{};
    if (hrs > 0) {
        std::snprintf(buf, sizeof(buf), "%lluh %llum",
                      static_cast<unsigned long long>(hrs),
                      static_cast<unsigned long long>(mins));
    } else {
        std::snprintf(buf, sizeof(buf), "%llum", static_cast<unsigned long long>(mins));
    }
    return buf;
}

std::string SystemInfo::formatDate(uint64_t posixSec) {
    if (posixSec == 0) return "--";
    char buf[32]{};
    std::tm tmBuf{};
    if (chrysalis::clock::toLocalTm(posixSec, tmBuf)) {
        std::snprintf(buf, sizeof(buf), "%d/%d/%04d",
                      tmBuf.tm_mon + 1, tmBuf.tm_mday, tmBuf.tm_year + 1900);
        return buf;
    }
    return "--";
}

} // namespace chrysalis
