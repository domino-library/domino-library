/**
 * Copyright 2026 Shi-Zhong Chen
 * Licensed under the PolyForm Small Business License 1.0.0
 * SPDX-License-Identifier: PolyForm-Small-Business-1.0.0
 * https://polyformproject.org/licenses/small-business/1.0.0
 * Required Notice: Copyright 2026 Shi-Zhong Chen
 */
#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>
#include <type_traits>
#include <vector>

#include <gtest/gtest.h>

#include "AsyncBack.hpp"
#include "MT_PingMainTH.hpp"
#include "LimitThreadBack.hpp"
#include "ThPoolBack.hpp"
#include "ThreadBackViaMsgSelf.hpp"
#include "UtInitObjAnywhere.hpp"

using namespace testing;

namespace rlib
{
namespace
{
// ***********************************************************************************************
std::atomic<int> g_unexpectedEntries{0};

bool msgLeft_()
{
    const auto ms = getMsgSelf();
    return ms && ms->nMsg() > 0;
}

template<class aThreadBack_T>
void mainJoinAll(aThreadBack_T& aBackObj)
{
    // nFut() first: a running task skips nBuf(), so a cancelled task stays queued until drain.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (aBackObj.nFut() > 0 || aBackObj.nBuf() > 0 || msgLeft_()) {
        ASSERT_TRUE(std::chrono::steady_clock::now() < deadline) << "tasks did not drain";
        if (aBackObj.hdlDoneFut() == 0) {
            if (msgLeft_())
                getMsgSelf()->handleAllMsg();
            else {
                ASSERT_NE(0u, aBackObj.nFut()) << "queued tasks cannot start";
                timedwait();
            }
        }
    }
    timedwait(0, 0);  // this drain harvested completions whose pings nobody waited for
}

// BackFN
UsrBackFN noteBack(std::vector<int>& aDoneTasks, int aId)
{
    return [&aDoneTasks, aId](SafePtr<void> ret) {
        auto result = ret.safe_cast<bool>();
        ASSERT_TRUE(result);
        EXPECT_TRUE(*result);
        aDoneTasks.push_back(aId);
    };
}
UsrBackFN unexpectedBack()
{
    return [](SafePtr<void>) { ADD_FAILURE() << "REQ: a refusal does not call backFN"; };
}
// EntryFN
SafePtrOver<void> quickEntry() { return make_over<bool>(true); }
SafePtrOver<void> unexpectedEntry()
{
    g_unexpectedEntries.fetch_add(1);
    return make_over<bool>(true);
}
SafePtrOver<void> unexpectedEntryWithArg(SafePtrOver<int>)
{
    g_unexpectedEntries.fetch_add(1);
    return {};
}

// Hold a slot so later submits stay in buf_ until the test looks at it.
std::atomic<bool> g_blockEntryFlag_1{false};
std::atomic<bool> g_blockEntryFlag_2{false};
std::atomic<bool> g_marked{false};
std::mutex g_startMu;
std::vector<int> g_started;

SafePtrOver<void> noteStart(int aId)
{
    {
        std::lock_guard lock(g_startMu);
        g_started.push_back(aId);
    }
    return make_over<bool>(true);
}

template<class aLimiter>
void waitFlyIdle(aLimiter& aLimiterObj)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (aLimiterObj.nFly() > 0) {
        ASSERT_TRUE(std::chrono::steady_clock::now() < deadline) << "worker did not finish";
        std::this_thread::yield();
    }
}

struct ReleaseBlockEntries {
    ~ReleaseBlockEntries()
    {
        g_blockEntryFlag_1 = false;
        g_blockEntryFlag_2 = false;
    }
};

SafePtrOver<void> blockEntry_1()
{
    while (g_blockEntryFlag_1)
        std::this_thread::yield();
    return make_over<bool>(true);
}
SafePtrOver<void> blockEntry_2()
{
    while (g_blockEntryFlag_2)
        std::this_thread::yield();
    return make_over<bool>(true);
}
SafePtrOver<void> markEntry()
{
    g_marked.store(true, std::memory_order_release);
    return make_over<bool>(true);
}

}  // namespace

// ***********************************************************************************************
template<class aBack>
struct LimitThreadBackTest : UtInitObjAnywhere
{
    LimitThreadBackTest() { mt_getMainTH(); }

    // -------------------------------------------------------------------------------------------
    std::vector<int> doneTasks_;
};
using LimitBacks = Types<ThPoolBack, AsyncBack>;
TYPED_TEST_SUITE(LimitThreadBackTest, LimitBacks);

#define NORMAL
// ***********************************************************************************************
TYPED_TEST(LimitThreadBackTest, GOLD_normalStrand)
{
    LimitThreadBack<TypeParam> limiter{};  // default parameters
    auto strand = limiter.tryStartStrand();
    ASSERT_FALSE(strand.invalid()) << "REQ: explicitly start strand";

    ASSERT_TRUE(strand.newTaskOK(quickEntry, noteBack(this->doneTasks_, 1))) << "REQ: submit task 1";
    ASSERT_TRUE(strand.newTaskOK(quickEntry, noteBack(this->doneTasks_, 2))) << "REQ: submit task 2";

    EXPECT_EQ(std::vector<int>({}), this->doneTasks_);
    mainJoinAll(limiter);
    std::sort(this->doneTasks_.begin(), this->doneTasks_.end());
    EXPECT_EQ(std::vector<int>({1, 2}), this->doneTasks_) << "REQ: tasks done";

    EXPECT_FALSE(strand.invalid());
    strand = {};
    EXPECT_TRUE(strand.invalid()) << "REQ: explicitly end strand";
}

TYPED_TEST(LimitThreadBackTest, soloStrand)
{
    LimitThreadBack<TypeParam> limiter(1);
    ASSERT_TRUE (limiter.newTaskOK(quickEntry, noteBack(this->doneTasks_, 1))) << "REQ: task implicitly starts solo strand";
    ASSERT_FALSE(limiter.newTaskOK(quickEntry, noteBack(this->doneTasks_, 2))) << "REQ: diff solo strand -> reject";

    // exe is same
    EXPECT_EQ(std::vector<int>({}), this->doneTasks_);
    mainJoinAll(limiter);
    EXPECT_EQ(std::vector<int>({1}), this->doneTasks_);

    ASSERT_TRUE(limiter.newTaskOK(quickEntry, noteBack(this->doneTasks_, 2))) << "REQ: implicitly stopped -> new solo OK";
    mainJoinAll(limiter);
    EXPECT_EQ(std::vector<int>({1, 2}), this->doneTasks_);
}

TYPED_TEST(LimitThreadBackTest, GOLD_juxtapositionTasks_avoidReentry)
{
    LimitThreadBack<TypeParam> limiter{};
    auto strand = limiter.tryStartStrand();

    ASSERT_TRUE(strand.newTaskOK(quickEntry,  // 1st task
        viaMsgSelf([&](SafePtr<void>) {       // avoid reentry
            this->doneTasks_.push_back(1);
            ASSERT_TRUE(strand.newTaskOK(quickEntry, noteBack(this->doneTasks_, 2)));  // 2nd task
        })
    ));

    mainJoinAll(limiter);
    EXPECT_EQ(std::vector<int>({1, 2}), this->doneTasks_);
    EXPECT_FALSE(strand.invalid()) << "REQ: 1st task did not end strand";

    // implicitly stop strand by ~()
}

// A completion frees an execution slot, not the strand's admission.
TYPED_TEST(LimitThreadBackTest, GOLD_completionKeepsTheStrand)
{
    LimitThreadBack<TypeParam> limiter(1);
    auto strand = limiter.tryStartStrand();
    ASSERT_FALSE(strand.invalid());
    ASSERT_TRUE(strand.newTaskOK(quickEntry, noteBack(this->doneTasks_, 1)));
    mainJoinAll(limiter);
    EXPECT_EQ(0u, limiter.nFut());
    EXPECT_TRUE(limiter.tryStartStrand().invalid())
        << "REQ: completion frees an execution slot, not the user";
    strand = {};
    EXPECT_FALSE(limiter.tryStartStrand().invalid());
}

#define OVERLOAD
// ***********************************************************************************************
// OVERLOAD: a new service is rejected; an accepted one still runs
// ***********************************************************************************************
TYPED_TEST(LimitThreadBackTest, GOLD_busyWorkersFinishAcceptedStrand)
{
    LimitThreadBack<TypeParam> limiter(2, 4);
    ReleaseBlockEntries release;
    g_blockEntryFlag_1 = true;
    g_blockEntryFlag_2 = true;
    auto strand = limiter.tryStartStrand();
    ASSERT_FALSE(strand.invalid());
    ASSERT_TRUE(strand.newTaskOK(blockEntry_1, noteBack(this->doneTasks_, 11)));
    EXPECT_FALSE(limiter.isOverload()) << "REQ: one execution slot is not full";
    ASSERT_TRUE(strand.newTaskOK(blockEntry_2, noteBack(this->doneTasks_, 12)));  // both execution slots
    EXPECT_TRUE(limiter.isOverload()) << "REQ: a full execution cap rejects a new service";
    EXPECT_TRUE(limiter.tryStartStrand().invalid());

    ASSERT_TRUE(strand.newTaskOK(quickEntry, noteBack(this->doneTasks_, 13))) << "REQ: an accepted strand can still queue";
    EXPECT_EQ(1u, limiter.nBuf());
    g_blockEntryFlag_1 = false;
    g_blockEntryFlag_2 = false;
    mainJoinAll(limiter);  // the buffer drains; the user stays
    EXPECT_FALSE(strand.invalid());
    std::sort(this->doneTasks_.begin(), this->doneTasks_.end());
    EXPECT_EQ(std::vector<int>({11, 12, 13}), this->doneTasks_);
    EXPECT_FALSE(limiter.tryStartStrand().invalid()) << "REQ: accept new strand while the admitted one stays";
}

TYPED_TEST(LimitThreadBackTest, GOLD_tooManyStrandsStillServeAccepted)
{
    LimitThreadBack<TypeParam> limiter(2);
    auto first = limiter.tryStartStrand();
    auto second = limiter.tryStartStrand();
    ASSERT_FALSE(first.invalid());
    ASSERT_FALSE(second.invalid());
    EXPECT_EQ(0u, limiter.nFut()) << "REQ: not task overload";
    EXPECT_TRUE(limiter.tryStartStrand().invalid()) << "REQ: but strand overload";

    ASSERT_TRUE(first.newTaskOK(quickEntry, noteBack(this->doneTasks_, 1)));
    mainJoinAll(limiter);
    EXPECT_EQ(std::vector<int>({1}), this->doneTasks_);
    EXPECT_TRUE(limiter.tryStartStrand().invalid());

    second = {};
    EXPECT_FALSE(limiter.tryStartStrand().invalid());
}

TYPED_TEST(LimitThreadBackTest, GOLD_outerOverloadFinishesAcceptedStrand)
{
    LimitThreadBack<TypeParam> limiter(3);
    auto strand = limiter.tryStartStrand();
    ASSERT_FALSE(strand.invalid());
    ASSERT_TRUE(strand.newTaskOK(quickEntry, noteBack(this->doneTasks_, 11)));
    limiter.outerOverload(true);
    EXPECT_TRUE(limiter.isOverload()) << "REQ: outer overload";
    EXPECT_TRUE(limiter.tryStartStrand().invalid());

    ASSERT_TRUE(strand.newTaskOK(quickEntry, noteBack(this->doneTasks_, 12)));
    EXPECT_EQ(0u, limiter.nBuf()) << "REQ: a free slot runs an accepted strand during outer overload";
    EXPECT_EQ(2u, limiter.nFut());

    mainJoinAll(limiter);
    std::sort(this->doneTasks_.begin(), this->doneTasks_.end());
    EXPECT_EQ(std::vector<int>({11, 12}), this->doneTasks_);
    EXPECT_TRUE(limiter.isOverload()) << "REQ: a completion does not clear the outer overload";
    EXPECT_TRUE(limiter.tryStartStrand().invalid());
    strand = {};
    EXPECT_TRUE(limiter.isOverload()) << "REQ: ending the user does not clear the outer overload";
    limiter.outerOverload(false);
    EXPECT_FALSE(limiter.tryStartStrand().invalid());
}

// Two accepted services queue in turn. One free slot runs that queue in that order.
TYPED_TEST(LimitThreadBackTest, GOLD_acceptedStrandsShareQueueFIFO)
{
    LimitThreadBack<TypeParam> limiter(2, 8);
    ReleaseBlockEntries release;
    g_blockEntryFlag_1 = true;
    g_blockEntryFlag_2 = true;
    auto first = limiter.tryStartStrand();
    auto second = limiter.tryStartStrand();
    ASSERT_FALSE(first.invalid());
    ASSERT_FALSE(second.invalid());
    auto ignore = [](SafePtr<void>) {};
    ASSERT_TRUE(first.newTaskOK(blockEntry_1, ignore));
    ASSERT_TRUE(second.newTaskOK(blockEntry_2, ignore));
    EXPECT_EQ(2u, limiter.nFut());

    {
        std::lock_guard lock(g_startMu);
        g_started.clear();
    }
    ASSERT_TRUE(first.newTaskOK(noteStart, ignore, 11));
    ASSERT_TRUE(second.newTaskOK(noteStart, ignore, 21));
    ASSERT_TRUE(first.newTaskOK(noteStart, ignore, 12));
    ASSERT_TRUE(second.newTaskOK(noteStart, ignore, 22));
    EXPECT_EQ(4u, limiter.nBuf()) << "REQ: a full cap queues the accepted strands";

    // blockEntry_2 keeps one worker. Harvest frees the other, then that worker runs the queue in order.
    g_blockEntryFlag_1 = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    for (;;) {
        {
            std::lock_guard lock(g_startMu);
            if (g_started.size() >= 4)
                break;
        }
        ASSERT_TRUE(std::chrono::steady_clock::now() < deadline) << "queued tasks did not start";
        if (limiter.hdlDoneFut() == 0) {
            if (msgLeft_())
                getMsgSelf()->handleAllMsg();
            else
                timedwait();
        }
    }
    std::vector<int> started;
    {
        std::lock_guard lock(g_startMu);
        started = g_started;
    }
    EXPECT_EQ(std::vector<int>({11, 21, 12, 22}), started) << "REQ: queued tasks start FIFO";
    g_blockEntryFlag_2 = false;
    mainJoinAll(limiter);
}

// A finished worker starts the queued task on the next submit, before hdlDoneFut.
TYPED_TEST(LimitThreadBackTest, GOLD_submitStartsQueueBeforeHarvest)
{
    LimitThreadBack<TypeParam> limiter(1, 8);
    ReleaseBlockEntries release;
    g_blockEntryFlag_1 = true;
    g_marked.store(false);
    auto strand = limiter.tryStartStrand();
    ASSERT_FALSE(strand.invalid());
    ASSERT_TRUE(strand.newTaskOK(blockEntry_1, [](SafePtr<void>) {}));
    ASSERT_TRUE(strand.newTaskOK(markEntry, [](SafePtr<void>) {}));
    EXPECT_EQ(1u, limiter.nBuf());

    g_blockEntryFlag_1 = false;
    waitFlyIdle(limiter);  // blockEntry_1 finished, result not harvested
    ASSERT_TRUE(strand.newTaskOK(quickEntry, [](SafePtr<void>) {}))
        << "REQ: a finished worker starts the queued task on submit";
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!g_marked.load(std::memory_order_acquire)) {
        ASSERT_TRUE(std::chrono::steady_clock::now() < deadline) << "queued task did not start";
        std::this_thread::yield();
    }
    mainJoinAll(limiter);
}

// Fast tasks finish without harvest. Overflow past the cap still fills the buffer budget.
TYPED_TEST(LimitThreadBackTest, GOLD_fastBurstDoesNotGrowPastTheCap)
{
    LimitThreadBack<TypeParam> limiter(1, 2);
    auto strand = limiter.tryStartStrand();
    ASSERT_FALSE(strand.invalid());
    int accepted = 0;
    for (int i = 0; i < 20; ++i) {
        if (!strand.newTaskOK(quickEntry, [](SafePtr<void>) {}))
            break;
        ++accepted;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_LE(accepted, 3) << "REQ: without hdlDoneFut, cap 1 and buf 2 accept at most 3";
    EXPECT_GE(accepted, 1);
    mainJoinAll(limiter);
}

// Completed tasks still occupy the total budget after they leave buf_.
TYPED_TEST(LimitThreadBackTest, GOLD_unharvestedFullRejectsEmptyBuf)
{
    g_unexpectedEntries.store(0);
    LimitThreadBack<TypeParam> limiter(1, 2);
    auto strand = limiter.tryStartStrand();
    ASSERT_FALSE(strand.invalid());
    auto ignore = [](SafePtr<void>) {};
    for (int i = 1; i <= 3; ++i) {
        ASSERT_TRUE(strand.newTaskOK(quickEntry, ignore));
        waitFlyIdle(limiter);  // finished, result not harvested
    }
    EXPECT_EQ(3u, limiter.nFut());
    EXPECT_EQ(0u, limiter.nBuf()) << "REQ: finished tasks are no longer queued";
    EXPECT_FALSE(strand.newTaskOK(unexpectedEntry, unexpectedBack()));
    EXPECT_TRUE(strand.invalid());
    EXPECT_EQ(0, g_unexpectedEntries.load());
    mainJoinAll(limiter);
}

TYPED_TEST(LimitThreadBackTest, GOLD_outerClearsWhileWorkersBusy)
{
    LimitThreadBack<TypeParam> limiter(2);
    auto strand = limiter.tryStartStrand();
    ASSERT_FALSE(strand.invalid());
    ASSERT_TRUE(strand.newTaskOK(quickEntry, noteBack(this->doneTasks_, 11)));
    ASSERT_TRUE(strand.newTaskOK(quickEntry, noteBack(this->doneTasks_, 12)));
    EXPECT_EQ(2u, limiter.nFut());
    EXPECT_EQ(0u, limiter.nBuf());
    limiter.outerOverload(true);

    // The outer flag is gone, but both execution slots are still taken.
    limiter.outerOverload(false);
    EXPECT_TRUE(limiter.isOverload()) << "REQ: the execution cap is still full";
    EXPECT_TRUE(limiter.tryStartStrand().invalid());
    EXPECT_EQ(2u, limiter.nFut());
    EXPECT_EQ(0u, limiter.nBuf()) << "REQ: clearing the outer flag does not drop a running service";
    mainJoinAll(limiter);
}

// Both overloads at once. An accepted strand's queued task still runs.
TYPED_TEST(LimitThreadBackTest, GOLD_mixedOverload_waitsForAllToClear)
{
    LimitThreadBack<TypeParam> limiter(2, 4);
    ReleaseBlockEntries release;
    g_blockEntryFlag_1 = true;
    g_blockEntryFlag_2 = true;
    auto strand = limiter.tryStartStrand();
    ASSERT_FALSE(strand.invalid());
    ASSERT_TRUE(strand.newTaskOK(blockEntry_1, noteBack(this->doneTasks_, 1)));
    ASSERT_TRUE(strand.newTaskOK(blockEntry_2, noteBack(this->doneTasks_, 2)));
    limiter.outerOverload(true);
    ASSERT_TRUE(strand.newTaskOK(quickEntry, noteBack(this->doneTasks_, 3)));
    EXPECT_EQ(1u, limiter.nBuf());
    EXPECT_TRUE(limiter.isOverload()) << "REQ: mixed overload";

    g_blockEntryFlag_1 = false;
    g_blockEntryFlag_2 = false;
    mainJoinAll(limiter);
    std::sort(this->doneTasks_.begin(), this->doneTasks_.end());
    EXPECT_EQ(std::vector<int>({1, 2, 3}), this->doneTasks_);
    EXPECT_TRUE(limiter.isOverload());
    limiter.outerOverload(false);
    EXPECT_FALSE(limiter.isOverload());
}

// ***********************************************************************************************
// END_ABORT: ending a service drops only its own queue
// ***********************************************************************************************
namespace
{
struct LifeCounter {
    std::atomic<int>& n_;
    explicit LifeCounter(std::atomic<int>& aN) : n_(aN) { ++n_; }
    ~LifeCounter() { --n_; }
};
}  // namespace

TYPED_TEST(LimitThreadBackTest, GOLD_cancelStrandDropsOwnQueue)
{
    g_unexpectedEntries.store(0);
    std::atomic<int> alive{0};
    LimitThreadBack<TypeParam> limiter(2, 3);
    ReleaseBlockEntries release;
    g_blockEntryFlag_1 = true;
    g_blockEntryFlag_2 = true;
    auto stay = limiter.tryStartStrand();
    auto leave = limiter.tryStartStrand();
    ASSERT_FALSE(stay.invalid());
    ASSERT_FALSE(leave.invalid());
    ASSERT_TRUE(stay.newTaskOK(blockEntry_1, noteBack(this->doneTasks_, 1)));
    ASSERT_TRUE(leave.newTaskOK(blockEntry_2, noteBack(this->doneTasks_, 2)));
    auto held = make_over<LifeCounter>(alive);
    ASSERT_TRUE(held);
    ASSERT_TRUE(leave.newTaskOK([](SafePtrOver<LifeCounter> p) {
        ++p->n_;  // detect a worker entry even if its callback is suppressed
        g_unexpectedEntries.fetch_add(1);
        return quickEntry();
    }, noteBack(this->doneTasks_, 21), std::move(held)));
    EXPECT_FALSE(held);
    ASSERT_TRUE(stay.newTaskOK(quickEntry, noteBack(this->doneTasks_, 11)));
    ASSERT_TRUE(leave.newTaskOK(unexpectedEntry, noteBack(this->doneTasks_, 22)));
    EXPECT_EQ(3u, limiter.nBuf());

    leave = {};
    EXPECT_TRUE(leave.invalid());
    EXPECT_EQ(0, alive.load()) << "REQ: leaving releases owned arguments immediately";
    EXPECT_FALSE(leave.newTaskOK(unexpectedEntry, unexpectedBack())) << "REQ: an ended service rejects a new task";
    ASSERT_TRUE(stay.newTaskOK(quickEntry, noteBack(this->doneTasks_, 12)))
        << "REQ: abort frees that buffer so the other service can queue";
    EXPECT_EQ(2u, limiter.nBuf()) << "REQ: the other service's queued task stays";
    EXPECT_TRUE(limiter.tryStartStrand().invalid()) << "REQ: a new service waits until an execution slot is free";
    g_blockEntryFlag_1 = false;
    g_blockEntryFlag_2 = false;
    mainJoinAll(limiter);
    std::sort(this->doneTasks_.begin(), this->doneTasks_.end());
    EXPECT_EQ(std::vector<int>({1, 2, 11, 12}), this->doneTasks_) << "REQ: only the ended service's queued tasks do not run";
    EXPECT_EQ(0, alive.load());
    EXPECT_EQ(0, g_unexpectedEntries.load()) << "REQ: a dropped task does not run entryFN";
    EXPECT_FALSE(limiter.tryStartStrand().invalid());
}

// The buffer still has room, so nothing scans it. The ended task stays as a hole in front of the other.
TYPED_TEST(LimitThreadBackTest, GOLD_cancelOneStrandOthersContinue)
{
    g_unexpectedEntries.store(0);
    LimitThreadBack<TypeParam> limiter(2, 8);
    ReleaseBlockEntries release;
    g_blockEntryFlag_1 = true;
    g_blockEntryFlag_2 = true;
    auto stay = limiter.tryStartStrand();
    auto leave = limiter.tryStartStrand();
    ASSERT_FALSE(stay.invalid());
    ASSERT_FALSE(leave.invalid());
    ASSERT_TRUE(stay.newTaskOK(blockEntry_1, noteBack(this->doneTasks_, 1)));
    ASSERT_TRUE(leave.newTaskOK(blockEntry_2, noteBack(this->doneTasks_, 2)));
    ASSERT_TRUE(leave.newTaskOK(unexpectedEntry, noteBack(this->doneTasks_, 21)));
    ASSERT_TRUE(stay.newTaskOK(quickEntry, noteBack(this->doneTasks_, 11)));
    EXPECT_EQ(2u, limiter.nBuf());

    leave = {};
    g_blockEntryFlag_1 = false;
    g_blockEntryFlag_2 = false;
    mainJoinAll(limiter);
    std::sort(this->doneTasks_.begin(), this->doneTasks_.end());
    EXPECT_EQ(std::vector<int>({1, 2, 11}), this->doneTasks_) << "REQ: a hole from the ended service does not block the other";
    EXPECT_EQ(0, g_unexpectedEntries.load());
}

// ***********************************************************************************************
// BUF_FULL: a full buffer fails the submitter. Tests differ by who owns the queued tasks.
// ***********************************************************************************************
TYPED_TEST(LimitThreadBackTest, GOLD_oneStrandProducesTooManyTasks)
{
    g_unexpectedEntries.store(0);
    LimitThreadBack<TypeParam> limiter(1, 2);
    ReleaseBlockEntries release;
    g_blockEntryFlag_1 = true;
    auto failed = limiter.tryStartStrand();
    ASSERT_FALSE(failed.invalid());
    ASSERT_TRUE(failed.newTaskOK(blockEntry_1, noteBack(this->doneTasks_, 1)));
    ASSERT_TRUE(failed.newTaskOK(unexpectedEntry, noteBack(this->doneTasks_, 11)));
    ASSERT_TRUE(failed.newTaskOK(unexpectedEntry, noteBack(this->doneTasks_, 12)));
    EXPECT_EQ(2u, limiter.nBuf());
    auto kept = make_over<int>(5);
    EXPECT_FALSE(failed.newTaskOK(unexpectedEntryWithArg, unexpectedBack(), std::move(kept)));
    EXPECT_TRUE(kept) << "REQ: refusal does not take the caller's object";
    EXPECT_TRUE(failed.invalid());
    EXPECT_EQ(0u, limiter.nBuf()) << "REQ: failing the strand drops its queued tasks";
    EXPECT_FALSE(failed.newTaskOK(unexpectedEntry, unexpectedBack()));
    EXPECT_TRUE(limiter.tryStartStrand().invalid()) << "REQ: the running task still fills the only execution slot";
    g_blockEntryFlag_1 = false;
    mainJoinAll(limiter);
    EXPECT_EQ(0, g_unexpectedEntries.load()) << "REQ: a refusal does not run entryFN";
    EXPECT_EQ(std::vector<int>({1}), this->doneTasks_);
    EXPECT_FALSE(limiter.isOverload()) << "REQ: the failed service is already gone once the slot is free";
    EXPECT_FALSE(failed.newTaskOK(unexpectedEntry, unexpectedBack())) << "REQ: a failed service stays failed";
    EXPECT_FALSE(limiter.tryStartStrand().invalid());
}

TYPED_TEST(LimitThreadBackTest, GOLD_overflowFailsOnlySubmittingStrand)
{
    g_unexpectedEntries.store(0);
    LimitThreadBack<TypeParam> limiter(2, 4);
    ReleaseBlockEntries release;
    g_blockEntryFlag_1 = true;
    g_blockEntryFlag_2 = true;
    auto failed = limiter.tryStartStrand();
    auto healthy = limiter.tryStartStrand();
    ASSERT_FALSE(failed.invalid());
    ASSERT_FALSE(healthy.invalid());
    ASSERT_TRUE(failed.newTaskOK(blockEntry_1, viaMsgSelf([&](SafePtr<void>) {
        this->doneTasks_.push_back(2);
        EXPECT_FALSE(failed.newTaskOK(unexpectedEntry, unexpectedBack()));
    })));
    ASSERT_TRUE(healthy.newTaskOK(blockEntry_2, [](SafePtr<void>) {}));  // the other execution slot
    ASSERT_TRUE(failed.newTaskOK(unexpectedEntry, noteBack(this->doneTasks_, 21)));
    ASSERT_TRUE(healthy.newTaskOK(quickEntry, noteBack(this->doneTasks_, 11)));
    ASSERT_TRUE(healthy.newTaskOK(quickEntry, noteBack(this->doneTasks_, 12)));
    ASSERT_TRUE(failed.newTaskOK(unexpectedEntry, noteBack(this->doneTasks_, 22)));
    EXPECT_FALSE(failed.newTaskOK(unexpectedEntry, unexpectedBack()));
    EXPECT_TRUE(failed.invalid());
    ASSERT_TRUE(healthy.newTaskOK(quickEntry, noteBack(this->doneTasks_, 13)))
        << "REQ: the healthy service can queue without a prior buffer query";
    EXPECT_EQ(3u, limiter.nBuf());
    g_blockEntryFlag_1 = false;
    g_blockEntryFlag_2 = false;
    mainJoinAll(limiter);
    std::sort(this->doneTasks_.begin(), this->doneTasks_.end());
    EXPECT_EQ(std::vector<int>({2, 11, 12, 13}), this->doneTasks_);
    EXPECT_FALSE(failed.newTaskOK(unexpectedEntry, unexpectedBack()));
    EXPECT_EQ(0, g_unexpectedEntries.load());
    EXPECT_FALSE(limiter.tryStartStrand().invalid()) << "REQ: the failed service is already free";
}

// Both execution slots and the buffer belong to a healthy strand. The other fails without evicting any of them.
TYPED_TEST(LimitThreadBackTest, GOLD_fullQueueDoesNotEvictOtherStrand)
{
    g_unexpectedEntries.store(0);
    LimitThreadBack<TypeParam> limiter(2, 1);
    ReleaseBlockEntries release;
    g_blockEntryFlag_1 = true;
    g_blockEntryFlag_2 = true;
    auto failed = limiter.tryStartStrand();
    auto healthy = limiter.tryStartStrand();
    ASSERT_FALSE(failed.invalid());
    ASSERT_FALSE(healthy.invalid());
    ASSERT_TRUE(healthy.newTaskOK(blockEntry_1, noteBack(this->doneTasks_, 21)));
    ASSERT_TRUE(healthy.newTaskOK(blockEntry_2, noteBack(this->doneTasks_, 22)));
    EXPECT_EQ(2u, limiter.nFut());
    ASSERT_TRUE(healthy.newTaskOK(quickEntry, noteBack(this->doneTasks_, 23)));
    EXPECT_EQ(1u, limiter.nBuf());
    EXPECT_FALSE(failed.newTaskOK(unexpectedEntry, unexpectedBack()));
    EXPECT_TRUE(failed.invalid());
    EXPECT_EQ(0, g_unexpectedEntries.load());
    EXPECT_EQ(1u, limiter.nBuf());  // the failed user evicted none of the healthy backlog
    g_blockEntryFlag_1 = false;
    g_blockEntryFlag_2 = false;
    mainJoinAll(limiter);
    std::sort(this->doneTasks_.begin(), this->doneTasks_.end());  // two workers need not finish in dispatch order
    EXPECT_EQ(std::vector<int>({21, 22, 23}), this->doneTasks_);
    EXPECT_FALSE(failed.newTaskOK(unexpectedEntry, unexpectedBack()));
    EXPECT_FALSE(limiter.tryStartStrand().invalid())
        << "REQ: the failed user had no queued task left, so its slot is already free";
}

// ***********************************************************************************************
// LIFETIME: the service follows its Strand
// ***********************************************************************************************
// Move transfers the one owner. Destroying that owner frees the service.
TYPED_TEST(LimitThreadBackTest, GOLD_move_transfersService)
{
    LimitThreadBack<TypeParam> limiter(1);
    Strand empty;
    EXPECT_TRUE(empty.invalid());

    auto strand = limiter.tryStartStrand();
    ASSERT_FALSE(strand.invalid());
    EXPECT_TRUE(limiter.isOverload()) << "REQ: one user fills the only slot";

    auto moved = std::move(strand);
    EXPECT_TRUE(strand.invalid());
    EXPECT_FALSE(moved.invalid());
    EXPECT_TRUE(limiter.tryStartStrand().invalid()) << "REQ: move does not free the slot";
    ASSERT_TRUE(moved.newTaskOK(quickEntry, noteBack(this->doneTasks_, 1)));

    mainJoinAll(limiter);
    EXPECT_EQ(std::vector<int>({1}), this->doneTasks_);

    moved = {};
    EXPECT_FALSE(limiter.isOverload());
    EXPECT_FALSE(limiter.tryStartStrand().invalid());
}

TYPED_TEST(LimitThreadBackTest, GOLD_moveAssign_releasesPrevious)
{
    LimitThreadBack<TypeParam> limiter(2);
    auto first = limiter.tryStartStrand();
    auto second = limiter.tryStartStrand();
    ASSERT_FALSE(first.invalid());
    ASSERT_FALSE(second.invalid());
    EXPECT_TRUE(limiter.tryStartStrand().invalid());

    first = std::move(second);
    EXPECT_TRUE(second.invalid());
    EXPECT_FALSE(first.invalid());
    auto next = limiter.tryStartStrand();
    ASSERT_FALSE(next.invalid());
    EXPECT_TRUE(limiter.tryStartStrand().invalid());
}

// Leaving by exception frees the slot. The catch is not an assertion failure.
TYPED_TEST(LimitThreadBackTest, GOLD_exception_releasesService)
{
    struct Left {};
    LimitThreadBack<TypeParam> limiter(1);
    try {
        auto strand = limiter.tryStartStrand();
        ASSERT_FALSE(strand.invalid());
        throw Left{};
    } catch (const Left&) {}
    EXPECT_FALSE(limiter.isOverload());
    ASSERT_FALSE(limiter.tryStartStrand().invalid());
}

// The limiter may die first. Queued work is dropped. The surviving strand refuses, then dies quietly.
TYPED_TEST(LimitThreadBackTest, GOLD_limiterDiesFirst_strandRefuses)
{
    g_unexpectedEntries.store(0);
    Strand strand;
    {
        LimitThreadBack<TypeParam> limiter(1, 4);
        ReleaseBlockEntries release;
        g_blockEntryFlag_1 = true;
        strand = limiter.tryStartStrand();
        ASSERT_FALSE(strand.invalid());
        EXPECT_TRUE(limiter.tryStartStrand().invalid());
        ASSERT_TRUE(strand.newTaskOK(blockEntry_1, [](SafePtr<void>) {}));
        ASSERT_TRUE(strand.newTaskOK(unexpectedEntry, unexpectedBack()));
        EXPECT_EQ(1u, limiter.nBuf());
        g_blockEntryFlag_1 = false;
    }
    timedwait(0, 0);  // destructor joined the worker, which may already have pinged
    EXPECT_TRUE(strand.invalid());
    EXPECT_EQ(0, g_unexpectedEntries.load());
    EXPECT_FALSE(strand.newTaskOK(quickEntry, unexpectedBack()));
    strand = {};
}

// ***********************************************************************************************
// API: capacity, arguments, and the unlimited backend
// ***********************************************************************************************
TYPED_TEST(LimitThreadBackTest, GOLD_refusedStrandCanRetryWithSameArgument)
{
    LimitThreadBack<TypeParam> limiter(1);
    auto busy = limiter.tryStartStrand();
    ASSERT_FALSE(busy.invalid());

    auto payload = make_over<bool>(true);
    auto returnPayload = [](SafePtrOver<bool> value) -> SafePtrOver<void> { return value; };
    ASSERT_FALSE(limiter.newTaskOK(returnPayload, unexpectedBack(), std::move(payload)))
        << "REQ: refuse new strand";
    ASSERT_TRUE(payload) << "REQ: refusal must leave the payload with the caller";

    busy = {};
    ASSERT_TRUE(limiter.newTaskOK(returnPayload, noteBack(this->doneTasks_, 1), std::move(payload)))
        << "REQ: retry with the same payload after the user leaves";
    mainJoinAll(limiter);
    EXPECT_EQ(std::vector<int>({1}), this->doneTasks_) << "REQ: the retried task completed";
}

// Before hdlDoneFut, a finished task still holds its slot. The raw backend still accepts the next one.
// A solo task does not queue: a full execution cap refuses it and keeps the caller's object.
TYPED_TEST(LimitThreadBackTest, rawBack_takesSecond_limitRefuses)
{
    std::vector<int> rawRan, limitedRan;
    TypeParam raw(1);
    LimitThreadBack<TypeParam> limiter(1);
    ASSERT_TRUE(raw.newTaskOK(quickEntry, noteBack(rawRan, 1)));
    ASSERT_TRUE(limiter.newTaskOK(quickEntry, noteBack(limitedRan, 1)));

    EXPECT_TRUE(raw.newTaskOK(quickEntry, noteBack(rawRan, 2))) << "REQ: the raw backend still accepts the next task";
    EXPECT_EQ(2u, raw.nFut());

    auto kept = make_over<int>(4);
    EXPECT_FALSE(limiter.newTaskOK(
        [](SafePtrOver<int>) -> SafePtrOver<void> { return {}; },
        unexpectedBack(), std::move(kept))) << "REQ: cap full, a solo task does not queue";
    EXPECT_TRUE(kept);
    EXPECT_FALSE(limiter.newTaskOK(quickEntry, unexpectedBack()));
    EXPECT_EQ(1u, limiter.nFut());
    EXPECT_EQ(0u, limiter.nBuf());

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (raw.nFut() > 0) {
        ASSERT_TRUE(std::chrono::steady_clock::now() < deadline) << "tasks did not drain";
        if (raw.hdlDoneFut() == 0)
            timedwait();
    }
    timedwait(0, 0);  // raw harvest does not consume the pings those tasks posted
    mainJoinAll(limiter);
    std::sort(rawRan.begin(), rawRan.end());  // raw AsyncBack can complete either first
    EXPECT_EQ(std::vector<int>({1, 2}), rawRan);
    EXPECT_EQ(std::vector<int>({1}), limitedRan);
}

TYPED_TEST(LimitThreadBackTest, zeroBufIsDefaultBuf)
{
    LimitThreadBack<TypeParam> limiter(1, 0);  // test 0=default

    // create:
    ReleaseBlockEntries release;
    g_blockEntryFlag_1 = true;
    auto strand = limiter.tryStartStrand();
    ASSERT_TRUE(strand.newTaskOK(blockEntry_1, noteBack(this->doneTasks_, 1)));
    ASSERT_TRUE(strand.newTaskOK(quickEntry,   noteBack(this->doneTasks_, 2)))
        << "REQ: aMaxBuf=0 is MAX_BUF, so accepted 2nd task";
    EXPECT_EQ(1u, limiter.nBuf()) << "REQ: 2nd task in queue";

    // run:
    g_blockEntryFlag_1 = false;
    mainJoinAll(limiter);
    EXPECT_EQ(std::vector<int>({1, 2}), this->doneTasks_);

    // cov:
    ASSERT_TRUE(strand.newTaskOK(quickEntry, noteBack(this->doneTasks_, 3)));
    mainJoinAll(limiter);
    EXPECT_EQ(std::vector<int>({1, 2, 3}), this->doneTasks_) << "previous garbage tasks not block 3rd task";
}

TYPED_TEST(LimitThreadBackTest, zeroFly_stillAccepts)
{
    LimitThreadBack<TypeParam> limiter(0, 4);
    EXPECT_FALSE(limiter.isOverload()) << "REQ: 0 is the default cap, not a closed service";
    auto strand = limiter.tryStartStrand();
    ASSERT_FALSE(strand.invalid());
    ASSERT_TRUE(strand.newTaskOK(quickEntry, noteBack(this->doneTasks_, 1)));
    mainJoinAll(limiter);
    EXPECT_EQ(std::vector<int>({1}), this->doneTasks_);
}

TYPED_TEST(LimitThreadBackTest, oversizeFly_usesDefault)
{
    LimitThreadBack<TypeParam> limiter(size_t(-1), 4);
    LimitThreadBack<TypeParam> def{};
    EXPECT_EQ(def.nMaxFly(), limiter.nMaxFly()) << "REQ: above default fly is forced to default";
    auto strand = limiter.tryStartStrand();
    ASSERT_FALSE(strand.invalid());
    ASSERT_TRUE(strand.newTaskOK(quickEntry, noteBack(this->doneTasks_, 1)));
    mainJoinAll(limiter);
    EXPECT_EQ(std::vector<int>({1}), this->doneTasks_);
}

TYPED_TEST(LimitThreadBackTest, oversizeBuf_usesMaxBuf_admittedStrandQueues)
{
    LimitThreadBack<TypeParam> limiter(1, size_t(-1));
    ReleaseBlockEntries release;
    g_blockEntryFlag_1 = true;
    auto strand = limiter.tryStartStrand();
    ASSERT_FALSE(strand.invalid());
    ASSERT_TRUE(strand.newTaskOK(blockEntry_1, noteBack(this->doneTasks_, 1)));
    ASSERT_TRUE(strand.newTaskOK(quickEntry, noteBack(this->doneTasks_, 2)))
        << "REQ: aMaxBuf above MAX_BUF is MAX_BUF, so the accepted strand queues";
    EXPECT_FALSE(strand.invalid());
    EXPECT_EQ(1u, limiter.nBuf());
    g_blockEntryFlag_1 = false;
    mainJoinAll(limiter);
    EXPECT_EQ(std::vector<int>({1, 2}), this->doneTasks_);
}

TYPED_TEST(LimitThreadBackTest, nullBack_refuses)
{
    LimitThreadBack<TypeParam> limiter(1);
    auto strand = limiter.tryStartStrand();
    ASSERT_FALSE(strand.invalid());
    EXPECT_FALSE(strand.newTaskOK(quickEntry, {})) << "REQ: a null callback is refused";
}

TYPED_TEST(LimitThreadBackTest, nullEntry_keepsArg_throwIsCaught)
{
    LimitThreadBack<TypeParam> limiter(1);
    auto strand = limiter.tryStartStrand();
    ASSERT_FALSE(strand.invalid());

    using Entry = SafePtrOver<void>(*)(SafePtrOver<int>);
    Entry nullEntry = nullptr;
    auto kept = make_over<int>(3);
    bool called = false;
    EXPECT_TRUE(strand.newTaskOK(
        nullEntry,  // test: invalid entry
        [&](SafePtr<void> ret) {  // back fn
            EXPECT_FALSE(ret);
            called = true;
            throw 1;  // test: cov throw in back fn
        },
        std::move(kept)  // test: entry's arg
    ));
    EXPECT_TRUE(called) << "REQ: back fn is called immediately - no crash no wait entry fn";
    EXPECT_TRUE(kept)   << "REQ: the arg is kept";
}

namespace
{
// hdlDoneFut queues a viaMsgSelf callback, then starts the next task. Pump before that task's callback.
template<class aThreadBack_T>
void pumpQueuedMsg(aThreadBack_T& aBackObj)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!msgLeft_()) {
        ASSERT_TRUE(std::chrono::steady_clock::now() < deadline) << "callback was not queued";
        if (aBackObj.hdlDoneFut() == 0)
            timedwait();
    }
    getMsgSelf()->handleAllMsg();
}
}  // namespace

// With no backlog, a deferred callback can use the freed slot.
TYPED_TEST(LimitThreadBackTest, GOLD_backFN_seesFreedSlot)
{
    LimitThreadBack<TypeParam> limiter(1);
    int nDone = 0;
    ASSERT_TRUE(limiter.newTaskOK(quickEntry, viaMsgSelf([&](SafePtr<void>) {
        EXPECT_FALSE(limiter.isOverload());
        EXPECT_TRUE(limiter.newTaskOK(quickEntry, [&](SafePtr<void>) { ++nDone; }));
        ++nDone;
    })));
    EXPECT_TRUE(limiter.isOverload()) << "REQ: the running task fills the only execution slot";
    mainJoinAll(limiter);
    EXPECT_EQ(2, nDone) << "REQ: the deferred callback ran, and the task it submitted finished";
}

// A completion frees an execution slot, not the strand's admission. The queued continuation still runs.
TYPED_TEST(LimitThreadBackTest, completionRefusesNewStrand_preservesQueuedContinuation)
{
    LimitThreadBack<TypeParam> limiter(1, 2);
    auto strand = limiter.tryStartStrand();
    ASSERT_FALSE(strand.invalid());
    ASSERT_TRUE(strand.newTaskOK(quickEntry, viaMsgSelf([&](SafePtr<void>) {
        this->doneTasks_.push_back(1);
        EXPECT_TRUE(limiter.isOverload()) << "REQ: completion frees an execution slot, not the user";
        EXPECT_TRUE(limiter.tryStartStrand().invalid());
    })));
    ReleaseBlockEntries release;
    g_blockEntryFlag_2 = true;
    ASSERT_TRUE(strand.newTaskOK(blockEntry_2, noteBack(this->doneTasks_, 11)));
    pumpQueuedMsg(limiter);  // before the continuation's own callback
    EXPECT_EQ(std::vector<int>({1}), this->doneTasks_);
    g_blockEntryFlag_2 = false;
    mainJoinAll(limiter);
    EXPECT_EQ(std::vector<int>({1, 11}), this->doneTasks_);
}

// A deferred callback can set outer overload. That flag stays, and the freed slot still runs the backlog.
TYPED_TEST(LimitThreadBackTest, backFN_outerOverload_isKept)
{
    LimitThreadBack<TypeParam> limiter(1, 4);
    ReleaseBlockEntries release;
    g_blockEntryFlag_1 = true;
    auto strand = limiter.tryStartStrand();
    ASSERT_FALSE(strand.invalid());
    ASSERT_TRUE(strand.newTaskOK(blockEntry_1, viaMsgSelf([&](SafePtr<void>) {
        limiter.outerOverload(true);
    })));
    g_blockEntryFlag_2 = true;
    ASSERT_TRUE(strand.newTaskOK(blockEntry_2, noteBack(this->doneTasks_, 2)));
    EXPECT_EQ(1u, limiter.nBuf()) << "REQ: the slot is full, so the continuation queues";
    g_blockEntryFlag_1 = false;

    pumpQueuedMsg(limiter);
    EXPECT_TRUE(limiter.isOverload()) << "REQ: backFN's outerOverload(true) stays";
    EXPECT_EQ(0u, limiter.nBuf()) << "REQ: the freed slot runs the backlog while outer stays";
    EXPECT_EQ(1u, limiter.nFut());
    EXPECT_TRUE(this->doneTasks_.empty());
    g_blockEntryFlag_2 = false;
    mainJoinAll(limiter);
    EXPECT_EQ(std::vector<int>({2}), this->doneTasks_);
    strand = {};
    EXPECT_TRUE(limiter.isOverload()) << "REQ: ending the user does not clear the outer overload";
    limiter.outerOverload(false);
    EXPECT_FALSE(limiter.isOverload());
}

static_assert(!std::is_copy_constructible_v<Strand>);
static_assert(std::is_move_constructible_v<Strand>);
static_assert(std::is_move_assignable_v<Strand>);
static_assert(std::is_default_constructible_v<Strand>);
static_assert(!std::is_aggregate_v<Strand>);
static_assert(!std::is_convertible_v<LimitThreadBack<ThPoolBack>*, ThreadBack*>);
static_assert(!std::is_convertible_v<LimitThreadBack<AsyncBack>*, ThreadBack*>);

}  // namespace
