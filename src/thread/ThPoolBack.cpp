/**
 * Copyright 2024 Nokia
 * Copyright 2026 Shi-Zhong Chen
 * Licensed under the BSD 3 Clause license
 * SPDX-License-Identifier: BSD-3-Clause
 */
#include <utility>
#include "ThPoolBack.hpp"

using namespace std;

namespace rlib
{
// ***********************************************************************************************
ThPoolBack::ThPoolBack(size_t aMaxThread)
{
    try {
        // validate: 0 or above default -> default (avoid overflow)
        if (aMaxThread == 0 || aMaxThread > MAX_THREAD)
        {
            WRN("!!! aMaxThread=" << aMaxThread << " invalid, force to " << MAX_THREAD);
            aMaxThread = MAX_THREAD;
        }

        // create threads
        thPool_.reserve(aMaxThread);  // not construct any thread
        for (size_t i = 0; i < aMaxThread; ++i)
            thPool_.emplace_back(&ThPoolBack::mt_threadMain_, this);
    } catch(...) {  // GCOVR_EXCL_START ut can't cover this branch; rare but safer
        clean_();
        EMG("(ThPoolBack) Except=%s when creating nThread=%zu", mt_exceptInfo(), aMaxThread);
        throw;  // break constructor
    }  // GCOVR_EXCL_STOP
}

// ***********************************************************************************************
void ThPoolBack::clean_() noexcept
{
    {
        // must hold mutex: otherwise worker may check stop=false, miss notify, then wait forever
        lock_guard lock(mt_mutex_);
        mt_stopAllTH_.store(true, std::memory_order_release);
    }
    mt_qCv_.notify_all();

    for (auto&& th : thPool_)
        if (th.joinable())
            th.join();  // safer: avoid terminate when destruct th
    // Joined: each worker has already spliced its node into mt_doneQ_. Do not run backFN (it may newTaskOK()).
    if (nIn_ != 0)
        WRN("(ThPoolBack) discard nFut=" << nIn_);
    mt_taskQ_.clear();
    mt_doneQ_.clear();
    nIn_ = 0;
}

// ***********************************************************************************************
size_t ThPoolBack::hdlDoneFut(UniLog& oneLog) noexcept
{
    // Snapshot: a backFN that submits more work must not keep this call draining forever.
    // list's default ctor does not allocate, and swap does not throw.
    list<MT_ThTaskInfo_> done;
    {
        lock_guard lock(mt_mutex_);
        done.swap(mt_doneQ_);
    }

    size_t nHandled = 0;
    while (! done.empty())
    {
        auto& task = done.front();
        --nIn_;  // before backFN, so LimitThreadBack sees the freed slot
        try { task.backFN_(SafePtr<void>(std::move(task.mt_ret_))); }  // crossed
        catch (...) { ERR("(ThPoolBack) backFN() except=" << mt_exceptInfo()); }
        done.pop_front();  // ~backFN on this (main) thread
        ++nHandled;
    }
    return nHandled;
}

// ***********************************************************************************************
void ThPoolBack::mt_threadMain_() noexcept
{
    for (;;)
    {
        list<MT_ThTaskInfo_> mine;
        {
            // - lock to prevent new task/notif until my mt_qCv_ sleep/wait-notif (ensure not loss notif)
            // - lock to prevent other thread steal task
            unique_lock lock(mt_mutex_);
            mt_qCv_.wait(lock,
                [this]() noexcept { return mt_stopAllTH_ || !mt_taskQ_.empty(); });

            if (mt_stopAllTH_)
                return;
            // mt_qCv_.wait(): lock then check predicate, so no need check mt_taskQ_.empty() here

            // splice(): no alloc & except - safer & simpler
            mine.splice(mine.end(), mt_taskQ_, mt_taskQ_.begin());  // mv 1st task to mine
        }

        // exception stays on this thread (same as AsyncBack). backFN sees a null ret.
        // ~backFN runs later, when the main thread drops the node.
        auto& task = mine.front();
        try { task.mt_ret_ = task.mt_entryFN_(); }
        catch (...) {
            EMG("(ThPoolBack) entryFN() except=%s", mt_exceptInfo());
        }
        task.mt_entryFN_ = nullptr;  // drop captures before main can run backFN_

        {
            lock_guard lock(mt_mutex_);
            mt_doneQ_.splice(mt_doneQ_.end(), mine);  // no alloc & except - safer & simpler
        }
        mt_pingMainTH();  // always ping, or may wait long under low load
    }
}

// ***********************************************************************************************
void ThPoolBack::newTask_(MT_SafeThEntryFN mt_aEntryFN, UsrBackFN aBackFN, UniLog&) noexcept
{
    try {
        // PRE: newTaskOK() passed a valid entry and aBackFN.
        // Node first, then the constructor moves. bad_alloc leaves aBackFN here.
        // splice into the shared list does not allocate.
        list<MT_ThTaskInfo_> one;
        one.emplace_back(std::move(mt_aEntryFN), std::move(aBackFN));  // GCOVR_EXCL_BR_LINE bad_alloc only
        {
            lock_guard lock(mt_mutex_);
            mt_taskQ_.splice(mt_taskQ_.end(), one);
            ++nIn_;
        }
        mt_qCv_.notify_one();  // notify thread pool to run a new task
    } catch(...) {  // GCOVR_EXCL_START ut can't cover: emplace or lock throws
        // emplace throws before the move. lock() throws after aBackFN is inside one,
        // and unwinding destroys it, so aBackFN here may already be empty.
        EMG("(ThPoolBack) except=%s in newTaskOK", mt_exceptInfo());
        failBack_(aBackFN);
    }  // GCOVR_EXCL_STOP
}

// ***********************************************************************************************
size_t ThPoolBack::nFly() const noexcept
{
    std::lock_guard lock(mt_mutex_);
    return nIn_ - mt_doneQ_.size();  // total - done != (mt_taskQ_.size() = queued)
}

}  // namespace
