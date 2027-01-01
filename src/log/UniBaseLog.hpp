/**
 * Copyright 2022 Nokia
 * Copyright 2026 Shi-Zhong Chen
 * Licensed under the BSD 3 Clause license
 * SPDX-License-Identifier: BSD-3-Clause
 */
// ***********************************************************************************************
// - Issue/why:
//   . all common of eg UniSmartLog, MT_UniCoutLog
// ***********************************************************************************************
#pragma once

#include <cstring>
#include <iostream>
#include <mutex>
#include <thread>

using LogName = std::string;

// ***********************************************************************************************
// - mem safe: yes
// - MT safe : yes of MT_UniCoutLog, no of UniSmartLog
#ifdef __FILE_NAME__  // g++12/c++20
#define RLIB_LOG_LOC_ __FILE_NAME__ << ':' << __func__ << "():" << __LINE__ << ": "
#else
#define RLIB_LOG_LOC_                         __func__ << "():" << __LINE__ << ": "
#endif

namespace rlib
{
// ***********************************************************************************************
// - closes one INF/WRN/ERR line, including when the streamed expression throws
// - declared after the line object, so it runs while MT_UniCoutLog::Line still holds coutMutex_()
// - std::dec restores the base only (dec/hex/oct). fixed, precision, boolalpha, showbase, fill stay
// - flush: MT_UniCoutLog only. SmartLog's streambuf::sync() is a no-op; text waits for forceSave()
template<class Stream>
class LogLineEnd
{
public:
    LogLineEnd(Stream& aOs, bool aFlush) noexcept : os_(aOs), flush_(aFlush) {}
    ~LogLineEnd() noexcept
    {
        try
        {
            os_ << std::dec << '\n';
            if (flush_) os_ << std::flush;
        }
        catch (...) {}  // GCOVR_EXCL_LINE a throwing destructor would terminate
    }

    LogLineEnd(const LogLineEnd&) = delete;
    LogLineEnd& operator=(const LogLineEnd&) = delete;

private:
    Stream& os_;
    bool flush_;
};
}  // namespace rlib

// ***********************************************************************************************
// flush policy (the flag is for MT_UniCoutLog; SmartLog ignores std::flush):
// - ERR: flush (to avoid loss)
// - WRN: flush (to avoid loss)
// - INF: NO flush (rely on stream buffer + atexit-flush; ~50% perf gain w/o flush)
// - TRC: NO flush (most perf)
// - one argument: a comma inside <> or {} is a second argument unless the call wraps it in ()
// - do-while: avoid dangling-else; allow tmp var, break/etc; same performance as {} block
#define RLIB_LOG_(aLevel, aFlush, aMsg) do { \
    auto&& rlibLogLn_ = oneLog(); \
    ::rlib::LogLineEnd rlibLogEnd_(rlibLogLn_, aFlush); \
    rlibLogLn_ << aLevel << std::this_thread::get_id() << "] " << RLIB_LOG_LOC_ << aMsg; \
} while (0)
#define INF(aMsg) RLIB_LOG_("INF/", false, aMsg)
#define WRN(aMsg) RLIB_LOG_("WRN/", true,  aMsg)
#define ERR(aMsg) RLIB_LOG_("ERR/", true,  aMsg)

// ***********************************************************************************************
// - TRC/trace: hot-path event log for eg visualization (log -> Excel Gantt)
//   . -13% perf gain: TRC(snprintf) vs INF(6-10 ostream operator<<)
//   . -19% perf gain: TRC(fwrite) vs INF(mt_out_->write())
//     type-safe composable formatting that printf can't match
// - runtime switch: env var TRACE_OFF=1 disables TRC for pure-computation profiling
namespace rlib { inline bool mt_traceOn_ = (std::getenv("TRACE_OFF") == nullptr); }
#define TRC(...) ((void)0)  // dummy, will be replaced by real

// ***********************************************************************************************
// - HID(): off in release (no WITH_HID_LOG); on for debug
// - HID() uses cout since UniSmartLog is NOT MT safe
// - MT safe : yes (MT_UniCoutLog)
//   . no crash cout; lines may mix
#if WITH_HID_LOG
#define HID(content) do { \
    std::lock_guard<std::recursive_mutex> guard_(rlib::coutMutex_()); \
    std::cout << "cout[" << rlib::mt_timestamp() << "/HID/" \
        << std::this_thread::get_id() << "] " << RLIB_LOG_LOC_ << content << '\n' << std::dec << std::flush; \
} while (0)
#else
#define HID(content) {}
#endif

// ***********************************************************************************************
// EMG: log in emergency case, eg bad_alloc
// - min: no alloc, no throw, no lock
#define EMG(fmt, ...) ((void)std::fprintf(stderr, "EMG/%s():%d: " fmt "\n", \
    __func__, __LINE__, ##__VA_ARGS__))

// ***********************************************************************************************
#ifdef IN_ALL_UT
#define GTEST_LOG_FAIL { if (Test::HasFailure()) needLog(); }
#endif

namespace rlib
{
// ***********************************************************************************************
// defined below: function-local static, so a log during static init still has a mutex
inline std::recursive_mutex& coutMutex_() noexcept;

// ***********************************************************************************************
// - MT safe : yes (aStr is const ref)
// - mem safe: yes
inline void mt_cout_ascii(const std::string& aStr) noexcept
{
    std::lock_guard<std::recursive_mutex> guard(coutMutex_());  // sync_with_stdio(false) drops cout's own lock
    try {  // cout may except(eg ios_base::failure) though rare; try-catch is safest as a log
        std::string buf;
        buf.reserve(aStr.size() * 2);
        unsigned char preC = 0;
        for (unsigned char c : aStr)
        {
            if (std::isprint(c))
            {
                if (preC == 0xd || preC == 0xa)
                {
                    buf += '\n';
                    preC = 0;
                }
                buf += static_cast<char>(c);
            }
            else
            {
                char hex[16];
                snprintf(hex, sizeof(hex), "[`%zx'}", static_cast<size_t>(c));
                buf += hex;
                preC = c;
            }
        }
        std::cout << buf << std::dec << std::endl;
    }
    catch(...) {}
}

// ***********************************************************************************************
// - must call inside catch block
// - MT safe : yes
// - mem safe: yes (ret valid until outer catch exits)
inline const char* mt_exceptInfo() noexcept
{
    try { throw; }
    catch(const std::exception& e) { return e.what(); }
    catch(...) { return "unknown"; }
}

// ***********************************************************************************************
// "ddd/HH:MM:SS.123456" + '\0'. mt_formatTRC copies the 19 chars and overwrites '\0' with ' '.
constexpr int TS_LEN = 20;

// ***********************************************************************************************
// - MT safe : yes
// - mem safe: yes
inline const char* mt_timestamp() noexcept
{
    static thread_local char buf[] = "ddd/HH:MM:SS.123456";  // thread_local is MT safe
    static_assert(sizeof(buf) == TS_LEN, "mt_formatTRC copies the 19 chars before '\\0'");
    static thread_local std::time_t cachedSec_ = 0;  // same-sec cache (-15%): skip localtime_r+strftime

    const auto nowUs = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    const auto curSec = static_cast<std::time_t>(nowUs / 1'000'000);
    if (curSec != cachedSec_)  // rare: once per second
    {
        cachedSec_ = curSec;
        struct tm now_tm;
        strftime(buf, sizeof(buf), "%j/%T.", localtime_r(&curSec, &now_tm));  // cpplint asks localtime_r (MT safe)
    }
    snprintf(buf + sizeof(buf) - 7, 7, "%06u", unsigned(nowUs % 1'000'000));  // just refresh .123456
    return buf;
}

// ***********************************************************************************************
// - shared by MT_UniCoutLog lines and HID
// - function-local static: a TU may call HID during its own static init
// - recursive: HID (eg SafePtr::operator->) can run inside INF's << content, which already holds this lock
inline std::recursive_mutex& coutMutex_() noexcept
{
    static std::recursive_mutex mutex_;
    return mutex_;
}

// ***********************************************************************************************
// - format TRC: "timestamp msg\n" into thread_local buf
// - MT safe : yes
// - mem safe: yes (ret valid until next call from same thread)
struct MT_TrcBuf { const char* data; int len; };
inline MT_TrcBuf mt_formatTRC(const char* aFormat, va_list ap) noexcept
{
    static thread_local char buf[256];
    constexpr int ntsp = TS_LEN;  // memcpy skips a snprintf on this hot path
    std::memcpy(buf, mt_timestamp(), ntsp - 1);
    buf[ntsp - 1] = ' ';
    int nmsg = vsnprintf(buf + ntsp, sizeof(buf) - ntsp - 1, aFormat, ap);  // -1 for '\n'
    if (nmsg < 0) nmsg = 0;
    int n = ntsp + nmsg;
    if (n >= int(sizeof(buf)) - 1) n = sizeof(buf) - 2;
    buf[n++] = '\n';
    return {buf, n};
}

// ***********************************************************************************************
constexpr char ULN_DEFAULT[] = "DEFAULT";
}  // namespace
// ***********************************************************************************************
// YYYY-MM-DD  Who       v)Modification Description
// ..........  .........   .......................................................................
// 2022-08-29  CSZ       1)create
// 2023-05-29  CSZ       - ms/us in mt_timestamp
// 2024-02-22  CSZ       2)mem-safe
// 2025-04-07  CSZ       3)tolerate exception; MT safe
// 2026-04-17  CSZ       4)TRC; perf opt other logs
// 2026-10-16  CSZ       5)EMG
// 2026-10-18  CSZ       - professionalize
// ***********************************************************************************************
