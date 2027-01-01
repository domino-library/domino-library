/**
 * Copyright 2022 Nokia
 * Copyright 2026 Shi-Zhong Chen
 * Licensed under the BSD 3 Clause license
 * SPDX-License-Identifier: BSD-3-Clause
 */
// ***********************************************************************************************
#include "UniCoutLog.hpp"

#include <cstdarg>
#include <cstdio>
#include <fcntl.h>
#include <unistd.h>

using namespace std;

namespace
{
// one FILE* for the process. Never swapped. Not closed here: a TRC during static
// destruction still has a live stream, and libc flushes it after that.
// Switching the destination is dup2 under flockfile (the same lock fwrite takes).
std::FILE* mt_openTrcFile_() noexcept
{
    const int fd = ::dup(STDOUT_FILENO);
    if (fd < 0)  // GCOVR_EXCL_BR_LINE dup fails only when the fd table is full
    {
        EMG("(MT_UniCoutLog) TRC dup(stdout) failed");
        return nullptr;  // GCOVR_EXCL_LINE
    }
    std::FILE* fp = ::fdopen(fd, "a");
    if (fp == nullptr)  // GCOVR_EXCL_BR_LINE fdopen fails only after dup, same exhaustion
    {
        EMG("(MT_UniCoutLog) TRC fdopen failed");
        ::close(fd);  // GCOVR_EXCL_LINE
    }
    return fp;
}

std::FILE* mt_trcFile_() noexcept
{
    static std::FILE* const s_mtFP = mt_openTrcFile_();
    return s_mtFP;
}
}  // namespace

namespace rlib
{

// ***********************************************************************************************
bool MT_UniCoutLog::mt_redirectTrcOK_(const char* aPath) noexcept
{
    std::FILE* fp = mt_trcFile_();
    if (fp == nullptr) return false;  // GCOVR_EXCL_BR_LINE mt_openTrcFile_ failed at startup

    const int fd = (aPath == nullptr)
        ? ::dup(STDOUT_FILENO)
        : ::open(aPath, O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd < 0) return false;  // GCOVR_EXCL_BR_LINE dup/open fails only when the fd table is full

    flockfile(fp);  // glibc: recursive, so fflush below does not deadlock; fwrite waits on this lock
    std::fflush(fp);
    const bool ok = ::dup2(fd, fileno(fp)) >= 0;  // success returns the fd, not 0
    if (ok)  // GCOVR_EXCL_BR_LINE dup2 fails only on a bad fd, which this function just opened
    {
        // glibc accepts setvbuf after fflush. A tty stays line-buffered; a file is fully buffered.
        const int mode = (aPath == nullptr && ::isatty(fd)) ? _IOLBF : _IOFBF;
        (void)std::setvbuf(fp, nullptr, mode, BUFSIZ);
    }
    funlockfile(fp);
    ::close(fd);
    return ok;
}

void MT_UniCoutLog::mt_flushTrc_() noexcept
{
    if (std::FILE* fp = mt_trcFile_()) std::fflush(fp);  // GCOVR_EXCL_BR_LINE null only if mt_openTrcFile_ failed
}

// ***********************************************************************************************
MT_UniCoutLog::Line MT_UniCoutLog::oneLog() noexcept
{
    Line line;  // locks coutMutex_() before reading mt_out_; lock lives until the caller's << chain ends
    try {
        ++mt_nLogLine_;  // ut only
        line << "c[" << mt_timestamp() << ' ' << ULN_DEFAULT << '/';
    } catch(...) {}
    return line;
}

// ***********************************************************************************************
bool MT_UniCoutLog::mt_setLogFileOK(const string& aFileName) noexcept
{
    std::lock_guard<std::recursive_mutex> guard(coutMutex_());  // mt_out_/mt_file_ swap races with oneLog()
    try {
        if (aFileName.empty())
        {
            if (! mt_redirectTrcOK_(nullptr))  // GCOVR_EXCL_BR_LINE same fd-table failure as mt_redirectTrcOK_
            {
                EMG("(MT_UniCoutLog) can't restore TRC to stdout");
                return false;  // GCOVR_EXCL_LINE
            }
            cout << "INF(MT_UniCoutLog): switch to cout" << endl;
            mt_out_ = &std::cout;
            if (mt_file_.is_open()) mt_file_.close();  // safe: dump buf; no fd leak
            return true;
        }

        ofstream newFile(aFileName, ios::app);
        if (! newFile || ! mt_redirectTrcOK_(aFileName.c_str()))  // redirect not called when newFile failed
        {
            cout << "ERR(MT_UniCoutLog): can't open log file " << aFileName << endl;
            return false;
        }

        cout << "INF(MT_UniCoutLog): switch to log file " << aFileName << endl;
        mt_file_ = std::move(newFile);
        mt_out_ = &mt_file_;
        return true;
    } catch (...)
    {
        EMG("(MT_UniCoutLog) except=%s when open log file=%s", mt_exceptInfo(), aFileName.c_str());
        return false;
    }
}

// ***********************************************************************************************
// - TRC(): mt_formatTRC (thread_local) + fwrite to the private FILE*
// - MT safe : yes. Does not take coutMutex_() (that lock would put TRC back on the slow path).
//   . fwrite: faster than ostream::write on 300K calls (507ms -> 260ms)
//   . FILE* is stable. mt_setLogFileOK dup2's under flockfile, which fwrite also takes.
void MT_UniCoutLog::trcPrintf(const char* fmt, ...) noexcept
{
    va_list ap;
    va_start(ap, fmt);
    auto [buf, n] = mt_formatTRC(fmt, ap);
    va_end(ap);
    if (std::FILE* fp = mt_trcFile_()) std::fwrite(buf, 1, size_t(n), fp);  // GCOVR_EXCL_BR_LINE null only if mt_openTrcFile_ failed
}

// ***********************************************************************************************
// - sync_with_stdio(false): cout and stdout use separate buffers.
//   . TRC stays on fwrite. If cout is tied to stdout, a flush makes stdout line-buffered
//     and TRC's fwrite slows about 4x. Untying them keeps that path fast.
//   . The stdio lock is gone with it, so concurrent cout << can crash. oneLog()'s coutMutex_()
//     covers a whole INF/WRN/ERR/HID line instead. TRC does not take coutMutex_().
static const bool kSyncOff = (std::ios::sync_with_stdio(false), true);

// ***********************************************************************************************
MT_UniCoutLog        MT_UniCoutLog::defaultUniLog_;
std::atomic<size_t>  MT_UniCoutLog::mt_nLogLine_ = 0;
std::ostream*        MT_UniCoutLog::mt_out_ = &std::cout;
std::ofstream        MT_UniCoutLog::mt_file_;

}  // namespaces
