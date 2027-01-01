/**
 * Copyright 2024 Nokia
 * Copyright 2026 Shi-Zhong Chen
 * Licensed under the BSD 3 Clause license
 * SPDX-License-Identifier: BSD-3-Clause
 */
// ***********************************************************************************************
// - Why:
//   . alt MT_AsyncBack by limit thread# (limited resource) but may wait more time for free thread
//   . avoid create/destroy thread, 10~100 faster than MT_AsyncBack
//   . code more complex than MT_AsyncBack
//
// - Use-safe: yes
// - MT safe:
//   . MT_/mt_ prefix: yes
//   . others: no (must call in main thread)
// ***********************************************************************************************
#pragma once

#include <atomic>
#include <condition_variable>
#include <list>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "MT_PingMainTH.hpp"
#include "ThreadBack.hpp"

namespace rlib
{
// ***********************************************************************************************
class MT_ThPoolBack : public MT_ThreadBack
{
public:
    // @param aMaxThread: thread pool size; 0 or > MAX_THREAD -> MAX_THREAD (with warning)
    // @except if any thread cannot be created/joinable
    explicit MT_ThPoolBack(size_t aMaxThread = MAX_THREAD) noexcept(false);
    ~MT_ThPoolBack() noexcept override { clean_(); }

    MT_ThPoolBack(const MT_ThPoolBack&) = delete;
    MT_ThPoolBack& operator=(const MT_ThPoolBack&) = delete;
    MT_ThPoolBack(MT_ThPoolBack&&) = delete;
    MT_ThPoolBack& operator=(MT_ThPoolBack&&) = delete;

    using MT_ThreadBack::newTaskOK;  // fn, back, args...
    [[nodiscard]] size_t hdlDoneFut(UniLog& = UniLog::defaultUniLog_) noexcept override;
    [[nodiscard]] size_t nFly() const noexcept { return nIn_ - mt_nDone_.load(std::memory_order_acquire); }  // no mutex
    [[nodiscard]] size_t nFut() const noexcept override { return nIn_; }
    [[nodiscard]] size_t nMaxFly() const noexcept { return thPool_.size(); }

protected:
    void newTask_(MT_SafeThEntryFN, UsrBackFN, UniLog& = UniLog::defaultUniLog_) noexcept override;
private:
    void mt_threadMain_() noexcept;  // runs in each pool thread
    void clean_() noexcept;

    // -------------------------------------------------------------------------------------------
    std::vector<std::thread>  thPool_;

    // simple: no need promise/future & related headache
    struct MT_ThTaskInfo_
    {
        // By value, so the moves happen in this constructor, after the list node exists.
        MT_ThTaskInfo_(MT_SafeThEntryFN aEntry, UsrBackFN aBack) noexcept
            : mt_entryFN_(std::move(aEntry)), backFN_(std::move(aBack)) {}

        MT_SafeThEntryFN mt_entryFN_;
        UsrBackFN backFN_;
        SafePtrOver<void> mt_ret_;
    };
    std::list<MT_ThTaskInfo_>  mt_taskQ_;
    std::list<MT_ThTaskInfo_>  mt_doneQ_;  // professional than counter(sync headache)

    mutable std::mutex  mt_mutex_;
    std::condition_variable  mt_qCv_;
    size_t  nIn_ = 0;  // main thread only: accepted, backFN not yet run
    std::atomic<size_t>  mt_nDone_ = 0;  // == mt_doneQ_.size(); written only under mt_mutex_; min block main thread
    std::atomic<bool>  mt_stopAllTH_ = false;

    // -------------------------------------------------------------------------------------------
    static constexpr size_t  MAX_THREAD = 100;      // rational default; stack costs 100*8M=800M

#ifdef IN_ALL_UT
public:
    bool mt_stopping_forUt() const noexcept { return mt_stopAllTH_.load(); }
    // Main thread, outside hdlDoneFut. From a backFN only when that call holds no other
    // snapshot task: those still count in nIn_ but are not in mt_doneQ_, so this never returns.
    void waitAllFut_forUt()
    {
        for (;;)
        {
            {
                std::lock_guard lock(mt_mutex_);
                if (mt_doneQ_.size() == nIn_)
                    return;
            }
            timedwait();
        }
    }
#endif
};

}  // namespace
// ***********************************************************************************************
// YYYY-MM-DD  Who       v)Modification Description
// ..........  .........   .......................................................................
// 2024-07-09  CSZ       1)create
// 2025-03-21  CSZ       2)enable exception: tolerate except is safer; can't recover except->terminate
// 2026-04-09  CSZ       - can limit max tasks
// 2026-10-02  CSZ       - count +1 before the future is ready
//                       - entryFN except stays on the worker (tsan)
// 2026-10-13  CSZ       - enhance & unify dtor
// 2026-10-14  CSZ       - std::list + splice; node allocated on submit
// 2026-11-23  CSZ       3)focus on unlimited resource; mv limited to LimitThreadBack
// ***********************************************************************************************
