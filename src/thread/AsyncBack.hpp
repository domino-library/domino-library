/**
 * Copyright 2022 Nokia
 * Copyright 2026 Shi-Zhong Chen
 * Licensed under the BSD 3 Clause license
 * SPDX-License-Identifier: BSD-3-Clause
 */
// ***********************************************************************************************
// - ISSUE/what:
//   . How to coordinate main thread(containing all logic) with other threads(time-consuming tasks)
//
// - Usage/how:
//                    [main thread]
//                         |
//                         | std::async()    [new thread]
//  AsyncBack::newTaskOK() |--------------------->| MT_SafeThEntryFN()  // time-consuming task eg block to rec msg
//                         |                      |
//             UsrBackFN() |<.....................| (over)
//                         |                      |
//
// - core: UsrBackFN
//   . after MT_SafeThEntryFN() end in "other thread", UsrBackFN() is auto-run in MAIN THREAD - key diff async()
//
// - VALUE/why:
//   * keep all logic (most code) in main thread (single thread: simple logic, no lock/deadlock, etc)
//     . while time-consuming tasks in other threads (min MT coding)
//   . cross platform:
//     . std::async
//     . std::future (to msg from other thread back to main thread)
//
// - REQ:
//   * run MT_SafeThEntryFN() in new thread by async() (common in ThreadBack, async here)
//   * when MT_SafeThEntryFN() finished, auto rouse main thread to run UsrBackFN()
//   . MT_SafeThEntryFN() ret T(succ)/F(fail)
//     . this ret is as input para of UsrBackFN(); if eg async() fail, this para=F also
//   * AsyncBack is for normal/most scenario, may NOK for huge threads, high throughput, etc
//   * ONLY call AsyncBack in main-thread
//
// - Use-safe: yes with condition:
//   . not support TOO many threads (used-up thread resource; impossible in most/normal cases)
//     . does not cap how many async tasks are flying; LimitThreadBack does that
//   . lower performance than eg thread pool (but simpler impl than thread pool)
//   . no duty to any unsafe behavior of MT_SafeThEntryFN & UsrBackFN
// - MT safe:
//   . MT_/mt_ prefix: yes
//   . others: NO (only in main thread - most dom lib code shall be in main thread - simple)
//     . mt_getMainTH() for user debug - any main-thread func: mt_getMainTH() == std::this_thread::get_id()
// ***********************************************************************************************
#pragma once

#include <atomic>
#include <future>
#include <vector>

#include "ThreadBack.hpp"

namespace rlib
{
// ***********************************************************************************************
struct MT_AsyncTaskInfo {
    UsrBackFN backFN_;  // before mt_future_: ~mt_future_ joins, then ~backFN_
    std::future<SafePtrOver<void>> mt_future_;
};

// ***********************************************************************************************
class AsyncBack : public ThreadBack
{
public:
    // @param aReserve: fut_backFN_S_ capacity. 0 or > RESERVE_ASYNC -> RESERVE_ASYNC (warning)
    explicit AsyncBack(size_t aReserve = RESERVE_ASYNC) noexcept(false);
    ~AsyncBack() noexcept;

    using ThreadBack::newTaskOK;  // fn, back, args...
    [[nodiscard]] size_t hdlDoneFut(UniLog& = UniLog::defaultUniLog_) noexcept override;

    [[nodiscard]] size_t nFly() const noexcept { return fut_backFN_S_.size() - mt_nDoneFut_.load(std::memory_order_acquire); }
    [[nodiscard]] size_t nFut() const noexcept override { return fut_backFN_S_.size(); }
    [[nodiscard]] size_t nMaxFly() const noexcept { return nReserve_; }  // after clamp to RESERVE_ASYNC

protected:
    void newTask_(MT_SafeThEntryFN, UsrBackFN, UniLog& = UniLog::defaultUniLog_) noexcept override;
private:
    // -------------------------------------------------------------------------------------------
    static SafePtrOver<void> mt_thMain_(MT_SafeThEntryFN, std::atomic<size_t>&) noexcept;  // runs in new thread
    static constexpr size_t  RESERVE_ASYNC = 100;  // default capacity; not a fly cap

    // mt_nDoneFut_ BEFORE fut_backFN_S_: ~future joins the worker, which may still touch the count
    std::atomic<size_t> mt_nDoneFut_ = 0;
    std::vector<MT_AsyncTaskInfo> fut_backFN_S_;  // keep each future until its task is finished
    size_t nReserve_ = 0;  // constructor size; capacity may grow later

#ifdef IN_ALL_UT
public:
    auto& mt_nDoneFut() { return mt_nDoneFut_; }
    void waitAllFut_forUt()
    {
        for (auto& fut_backFN : fut_backFN_S_)
            fut_backFN.mt_future_.wait();
    }
#endif
};

}  // namespace
// ***********************************************************************************************
// YYYY-MM-DD  Who       v)Modification Description
// ..........  .........   .......................................................................
// 2022-10-23  CSZ       1)create
// 2022-11-15  CSZ       - simpler & MT safe
// 2023-07-12  CSZ       - copilot compare
// 2023-10-25  CSZ       - can mt_pingMainTH() at the end of a thread
// 2023-08-17  CSZ       - handle async() fail
// 2023-08-18  CSZ       - rm mt_nFinishedThread_
// 2023-09-14  CSZ       2)align with MsgSelf
// 2023-10-25  CSZ       - with semaphore's wait-notify
// 2024-07-10  CSZ       - mv common to base=ThreadBack
// 2025-03-21  CSZ       3)enable exception: tolerate except is safer; can't recover except->terminate
// 2026-04-09  CSZ       - can limit max async
// 2026-10-13  CSZ       - enhance & unify dtor
// 2026-10-14  CSZ       - futures and hdlDoneFut live here, not in ThreadBack
// 2026-11-23  CSZ       4)focus on unlimited resource; mv limited to LimitThreadBack
// ***********************************************************************************************
// - Q&A:
//   . MT_/mt_ prefix
//     . MT = multi-thread: mark it to run in diff thread
//     . most func/variable are in main-thread, so w/o this prefix
//   . must save future<>
//     . otherwise the thread looks like serialized with main thread
//   . limit thread#?
//     . eg linsee's /proc/sys/kernel/threads-max=154w, cloud=35w
//       . /proc/sys/kernel/threads-max is for each process
//       . so no necessary to limit
//     . most code in main-thread -> very little (eg 1%) in ThreadBack, shouldn't be many threads
//   . cancel thread?
//     . async not support cancel
//     . usr-self can cancel by eg flag
//   . thread pool?
//     . then eg future.wait_for() can't be used, may high-risk to self-impl
//     * thread pool costs more time than async (eg 0.3s:0.1s of 100 threads on belinb03)
