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
#include <memory>
#include <mutex>
#include <type_traits>
#include <vector>

#include <gtest/gtest.h>

#include "AsyncBack.hpp"
#include "MT_PingMainTH.hpp"
#include "HdlrDomino.hpp"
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

template<class aLimited>
void expectRejectNewServices(aLimited& aLimiter)
{
    EXPECT_TRUE(aLimiter.tryStartStrand().invalid()) << "REQ: reject new strand";
    EXPECT_FALSE(aLimiter.newTaskOK(unexpectedEntry, unexpectedBack())) << "REQ: reject new strand";
    EXPECT_EQ(0, g_unexpectedEntries.load()) << "REQ: a refusal does not run entryFN";
}

}  // namespace

// ***********************************************************************************************
template<class aBack>
struct LimitThreadBackTest : UtInitObjAnywhere
{
    LimitThreadBackTest() { mt_getMainTH(); }

    template<class aLimited>
    bool solo(aLimited& aLimiter, int aTid)
    {
        return aLimiter.newTaskOK(quickEntry, noteBack(doneTasks_, aTid));
    }

    // -------------------------------------------------------------------------------------------
    std::vector<int> doneTasks_;
};
using LimitBacks = Types<ThPoolBack, AsyncBack>;
TYPED_TEST_SUITE(LimitThreadBackTest, LimitBacks);

#define NORMAL
// LoadTest runs many strands through a domino, with abort and overload together.
// A case stays here when that run cannot pin the contract down.
// ***********************************************************************************************
TYPED_TEST(LimitThreadBackTest, GOLD_soloStrand)
{
    LimitThreadBack<TypeParam> limiter{};  // default parameters
    EXPECT_FALSE(limiter.isOverload()) << "REQ: no overloaded at beginning";

    ASSERT_TRUE(this->solo(limiter, 1));
    EXPECT_EQ(0u, limiter.nBuf()) << "REQ: no overload dispatches immediately";
    EXPECT_FALSE(limiter.isOverload());

    mainJoinAll(limiter);
    EXPECT_EQ(std::vector<int>({1}), this->doneTasks_) << "REQ: normally exe task";
    EXPECT_FALSE(limiter.isOverload());

    ASSERT_TRUE(this->solo(limiter, 2)) << "REQ: the finished service can be followed by another";
    mainJoinAll(limiter);
    EXPECT_EQ(std::vector<int>({1, 2}), this->doneTasks_);
}

// ***********************************************************************************************
// OVERLOAD: a new service is rejected; an accepted one still runs
// ***********************************************************************************************
TYPED_TEST(LimitThreadBackTest, GOLD_taskOverload_rejectsNewServices)
{
    g_unexpectedEntries.store(0);
    LimitThreadBack<TypeParam> limiter(2, 4);
    auto strand = limiter.tryStartStrand();
    ASSERT_FALSE(strand.invalid());
    ASSERT_TRUE(strand.newTaskOK(quickEntry, noteBack(this->doneTasks_, 11)));
    EXPECT_FALSE(limiter.isOverload()) << "REQ: one execution slot is not full";
    ASSERT_TRUE(strand.newTaskOK(quickEntry, noteBack(this->doneTasks_, 12)));  // both execution slots
    EXPECT_TRUE(limiter.isOverload()) << "REQ: a full execution cap rejects a new service";

    expectRejectNewServices(limiter);
    auto kept = make_over<int>(4);
    EXPECT_FALSE(limiter.newTaskOK(unexpectedEntryWithArg, unexpectedBack(), std::move(kept)))
        << "REQ: reject new strand";
    EXPECT_TRUE(kept) << "REQ: refusal leaves the caller's object";
    EXPECT_EQ(0, g_unexpectedEntries.load());

    ASSERT_TRUE(strand.newTaskOK(quickEntry, noteBack(this->doneTasks_, 13))) << "REQ: an accepted strand can still queue";
    EXPECT_EQ(1u, limiter.nBuf());
    EXPECT_TRUE(limiter.isOverload()) << "REQ: still overload";
    mainJoinAll(limiter);  // the buffer drains; the user stays
    EXPECT_FALSE(strand.invalid());
    EXPECT_FALSE(limiter.isOverload()) << "REQ: release overload";
    auto next = limiter.tryStartStrand();
    ASSERT_FALSE(next.invalid()) << "REQ: accept new strand while the admitted one stays";
    ASSERT_TRUE(next.newTaskOK(quickEntry, noteBack(this->doneTasks_, 32)));
    mainJoinAll(limiter);
    std::sort(this->doneTasks_.begin(), this->doneTasks_.end());
    EXPECT_EQ(std::vector<int>({11, 12, 13, 32}), this->doneTasks_);
    EXPECT_EQ(0, g_unexpectedEntries.load());
}

TYPED_TEST(LimitThreadBackTest, GOLD_strandOverload_rejectsNewServices)
{
    g_unexpectedEntries.store(0);
    LimitThreadBack<TypeParam> limiter(2);
    auto first = limiter.tryStartStrand();
    ASSERT_FALSE(first.invalid());
    ASSERT_TRUE(first.newTaskOK(quickEntry, noteBack(this->doneTasks_, 11)));
    EXPECT_FALSE(limiter.isOverload()) << "REQ: not task overload";
    auto second = limiter.tryStartStrand();
    ASSERT_FALSE(second.invalid());
    EXPECT_TRUE(limiter.isOverload()) << "REQ: but strand overload";

    expectRejectNewServices(limiter);
    ASSERT_TRUE(first.newTaskOK(quickEntry, noteBack(this->doneTasks_, 12))) << "REQ: accept in-flight strand";
    EXPECT_TRUE(limiter.isOverload()) << "REQ: still overload";

    // The second service is gone, but both execution slots are still taken.
    second = {};
    EXPECT_TRUE(limiter.isOverload()) << "REQ: the execution cap is still full";
    EXPECT_TRUE(limiter.tryStartStrand().invalid()) << "REQ: reject new strand";
    mainJoinAll(limiter);
    EXPECT_FALSE(limiter.isOverload()) << "REQ: release overload";
    auto next = limiter.tryStartStrand();
    ASSERT_FALSE(next.invalid());
    ASSERT_TRUE(next.newTaskOK(quickEntry, noteBack(this->doneTasks_, 32))) << "REQ: accept new strand";

    mainJoinAll(limiter);
    std::sort(this->doneTasks_.begin(), this->doneTasks_.end());
    EXPECT_EQ(std::vector<int>({11, 12, 32}), this->doneTasks_);
    EXPECT_EQ(0, g_unexpectedEntries.load());
}

TYPED_TEST(LimitThreadBackTest, GOLD_outerOverload_rejectsNewServices)
{
    g_unexpectedEntries.store(0);
    LimitThreadBack<TypeParam> limiter(2);
    auto strand = limiter.tryStartStrand();
    ASSERT_FALSE(strand.invalid());
    ASSERT_TRUE(strand.newTaskOK(quickEntry, noteBack(this->doneTasks_, 11)));
    EXPECT_FALSE(limiter.isOverload());
    limiter.outerOverload(true);
    EXPECT_TRUE(limiter.isOverload()) << "REQ: outer overload";

    expectRejectNewServices(limiter);
    auto kept = make_over<int>(4);
    EXPECT_FALSE(limiter.newTaskOK(unexpectedEntryWithArg, unexpectedBack(), std::move(kept)))
        << "REQ: reject new strand";
    EXPECT_TRUE(kept) << "REQ: refusal leaves the caller's object";
    EXPECT_EQ(0, g_unexpectedEntries.load());
    ASSERT_TRUE(strand.newTaskOK(quickEntry, noteBack(this->doneTasks_, 12))) << "REQ: accept in-flight strand";
    EXPECT_TRUE(limiter.isOverload()) << "REQ: still overload";
    EXPECT_EQ(0u, limiter.nBuf()) << "REQ: a free slot runs an accepted strand during outer overload";
    EXPECT_EQ(2u, limiter.nFut());

    // The outer flag is gone, but both execution slots are still taken.
    limiter.outerOverload(false);
    EXPECT_TRUE(limiter.isOverload()) << "REQ: the execution cap is still full";
    EXPECT_TRUE(limiter.tryStartStrand().invalid()) << "REQ: reject new strand";
    EXPECT_EQ(2u, limiter.nFut());
    EXPECT_EQ(0u, limiter.nBuf()) << "REQ: clearing the outer flag does not drop a running service";
    limiter.outerOverload(true);
    mainJoinAll(limiter);
    EXPECT_TRUE(limiter.isOverload()) << "REQ: a completion does not clear the outer overload";
    EXPECT_TRUE(limiter.tryStartStrand().invalid()) << "REQ: reject new strand";
    limiter.outerOverload(false);
    EXPECT_FALSE(limiter.isOverload()) << "REQ: release overload";
    auto next = limiter.tryStartStrand();
    ASSERT_FALSE(next.invalid());
    ASSERT_TRUE(next.newTaskOK(quickEntry, noteBack(this->doneTasks_, 32))) << "REQ: accept new strand";

    mainJoinAll(limiter);
    std::sort(this->doneTasks_.begin(), this->doneTasks_.end());
    EXPECT_EQ(std::vector<int>({11, 12, 32}), this->doneTasks_);
    EXPECT_EQ(0, g_unexpectedEntries.load());
}

TYPED_TEST(LimitThreadBackTest, GOLD_mixedOverload_waitsForAllToClear)
{
    g_unexpectedEntries.store(0);
    LimitThreadBack<TypeParam> limiter(2);
    auto first = limiter.tryStartStrand();
    ASSERT_FALSE(first.invalid());
    ASSERT_TRUE(first.newTaskOK(quickEntry, noteBack(this->doneTasks_, 11)));
    EXPECT_FALSE(limiter.isOverload()) << "REQ: one slot is free..";
    auto second = limiter.tryStartStrand();
    ASSERT_FALSE(second.invalid()) << "REQ: ..so can accept new strand..";
    EXPECT_TRUE(limiter.isOverload()) << "REQ: ..then strand overload";
    ASSERT_TRUE(first.newTaskOK(quickEntry, noteBack(this->doneTasks_, 12)));
    EXPECT_EQ(2u, limiter.nFut());
    ASSERT_TRUE(first.newTaskOK(quickEntry, noteBack(this->doneTasks_, 13)))
        << "REQ: overload still can accept an admitted strand's task";
    limiter.outerOverload(true);
    EXPECT_TRUE(limiter.isOverload()) << "REQ: mixed overload";

    expectRejectNewServices(limiter);
    ASSERT_TRUE(first.newTaskOK(quickEntry, noteBack(this->doneTasks_, 14))) << "REQ: accept in-flight strand";
    EXPECT_TRUE(limiter.isOverload()) << "REQ: still overload";

    limiter.outerOverload(false);
    EXPECT_TRUE(limiter.isOverload()) << "REQ: overload remain";
    EXPECT_TRUE(limiter.tryStartStrand().invalid()) << "REQ: reject new strand";
    second = {};
    EXPECT_TRUE(limiter.isOverload()) << "REQ: task overload remains";
    EXPECT_TRUE(limiter.tryStartStrand().invalid()) << "REQ: reject new strand";

    mainJoinAll(limiter);
    EXPECT_FALSE(limiter.isOverload()) << "REQ: release overload";
    auto next = limiter.tryStartStrand();
    ASSERT_FALSE(next.invalid());
    ASSERT_TRUE(next.newTaskOK(quickEntry, noteBack(this->doneTasks_, 34))) << "REQ: accept new strand";

    mainJoinAll(limiter);
    std::sort(this->doneTasks_.begin(), this->doneTasks_.end());
    EXPECT_EQ(std::vector<int>({11, 12, 13, 14, 34}), this->doneTasks_);
    EXPECT_EQ(0, g_unexpectedEntries.load());
}

// Two accepted services queue in turn. One free slot runs that queue in that order.
namespace
{
std::atomic<int> g_ticket{0};
std::mutex g_startMu;
std::vector<int> g_started;

struct ReleaseTicketsOnExit {
    ~ReleaseTicketsOnExit() { g_ticket.store(99); }
};

SafePtrOver<void> recordStart(int aId)
{
    std::lock_guard<std::mutex> lk(g_startMu);
    g_started.push_back(aId);
    return make_over<bool>(true);
}
SafePtrOver<void> waitTicket(int aTicket)
{
    while (g_ticket.load() < aTicket)
        std::this_thread::yield();
    return make_over<bool>(true);
}
}  // namespace

TYPED_TEST(LimitThreadBackTest, GOLD_overload_queuesAcrossStrandsFIFO)
{
    g_unexpectedEntries.store(0);
    g_ticket.store(0);
    {
        std::lock_guard<std::mutex> lk(g_startMu);
        g_started.clear();
    }
    LimitThreadBack<TypeParam> limiter(2, 8);
    ReleaseTicketsOnExit releaseOnExit;
    auto first = limiter.tryStartStrand();
    auto second = limiter.tryStartStrand();
    ASSERT_FALSE(first.invalid());
    ASSERT_FALSE(second.invalid());
    ASSERT_TRUE(first.newTaskOK(waitTicket, noteBack(this->doneTasks_, 101), 1));
    ASSERT_TRUE(second.newTaskOK(waitTicket, noteBack(this->doneTasks_, 102), 2));
    EXPECT_EQ(2u, limiter.nFut());
    EXPECT_TRUE(limiter.isOverload());

    limiter.outerOverload(true);
    ASSERT_TRUE(first.newTaskOK(recordStart, noteBack(this->doneTasks_, 11), 11)) << "REQ: accept in-flight strand";
    ASSERT_TRUE(second.newTaskOK(recordStart, noteBack(this->doneTasks_, 21), 21));
    ASSERT_TRUE(first.newTaskOK(recordStart, noteBack(this->doneTasks_, 12), 12));
    ASSERT_TRUE(second.newTaskOK(recordStart, noteBack(this->doneTasks_, 22), 22));
    EXPECT_EQ(4u, limiter.nBuf()) << "REQ: a full cap queues the accepted strands";
    expectRejectNewServices(limiter);

    g_ticket.store(1);  // one blocker remains, so the queue starts one at a time
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    for (;;) {
        {
            std::lock_guard<std::mutex> lk(g_startMu);
            if (g_started.size() == 4)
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
    {
        std::lock_guard<std::mutex> lk(g_startMu);
        EXPECT_EQ(std::vector<int>({11, 21, 12, 22}), g_started) << "REQ: queued tasks start FIFO";
    }
    EXPECT_EQ(0u, limiter.nBuf());
    EXPECT_TRUE(limiter.isOverload()) << "REQ: outer overload stays while the queue runs";
    EXPECT_TRUE(limiter.tryStartStrand().invalid()) << "REQ: reject new strand";

    g_ticket.store(2);
    mainJoinAll(limiter);
    std::sort(this->doneTasks_.begin(), this->doneTasks_.end());
    EXPECT_EQ(std::vector<int>({11, 12, 21, 22, 101, 102}), this->doneTasks_) << "REQ: all accepted strands completed";
    EXPECT_TRUE(limiter.isOverload()) << "REQ: a completion does not clear the outer overload";
    first = {};
    second = {};
    EXPECT_TRUE(limiter.isOverload()) << "REQ: ending the services does not clear the outer overload";
    EXPECT_TRUE(limiter.tryStartStrand().invalid()) << "REQ: reject new strand";
    limiter.outerOverload(false);
    EXPECT_FALSE(limiter.isOverload()) << "REQ: release overload";
    auto next = limiter.tryStartStrand();
    ASSERT_FALSE(next.invalid());
    ASSERT_TRUE(next.newTaskOK(quickEntry, noteBack(this->doneTasks_, 31))) << "REQ: accept new strand";
    mainJoinAll(limiter);
    std::sort(this->doneTasks_.begin(), this->doneTasks_.end());
    EXPECT_EQ(std::vector<int>({11, 12, 21, 22, 31, 101, 102}), this->doneTasks_);
    EXPECT_EQ(0, g_unexpectedEntries.load());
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

TYPED_TEST(LimitThreadBackTest, GOLD_abort_dropsOnlyOwnQueue)
{
    g_unexpectedEntries.store(0);
    std::atomic<int> alive{0};
    LimitThreadBack<TypeParam> limiter(2, 3);
    auto stay = limiter.tryStartStrand();
    auto leave = limiter.tryStartStrand();
    ASSERT_FALSE(stay.invalid());
    ASSERT_FALSE(leave.invalid());
    ASSERT_TRUE(stay.newTaskOK(quickEntry, noteBack(this->doneTasks_, 1)));
    ASSERT_TRUE(leave.newTaskOK(quickEntry, noteBack(this->doneTasks_, 2)));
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
    mainJoinAll(limiter);
    std::sort(this->doneTasks_.begin(), this->doneTasks_.end());
    EXPECT_EQ(std::vector<int>({1, 2, 11, 12}), this->doneTasks_) << "REQ: only the ended service's queued tasks do not run";
    EXPECT_EQ(0, alive.load());
    EXPECT_EQ(0, g_unexpectedEntries.load()) << "REQ: a dropped task does not run entryFN";
    auto next = limiter.tryStartStrand();
    ASSERT_FALSE(next.invalid()) << "REQ: the ended service is free";
}

// The buffer still has room, so nothing scans it. The ended task stays as a hole in front of the other.
TYPED_TEST(LimitThreadBackTest, GOLD_abort_holeDoesNotBlockOther)
{
    g_unexpectedEntries.store(0);
    LimitThreadBack<TypeParam> limiter(2, 8);
    auto stay = limiter.tryStartStrand();
    auto leave = limiter.tryStartStrand();
    ASSERT_FALSE(stay.invalid());
    ASSERT_FALSE(leave.invalid());
    ASSERT_TRUE(stay.newTaskOK(quickEntry, noteBack(this->doneTasks_, 1)));
    ASSERT_TRUE(leave.newTaskOK(quickEntry, noteBack(this->doneTasks_, 2)));
    ASSERT_TRUE(leave.newTaskOK(unexpectedEntry, noteBack(this->doneTasks_, 21)));
    ASSERT_TRUE(stay.newTaskOK(quickEntry, noteBack(this->doneTasks_, 11)));
    EXPECT_EQ(2u, limiter.nBuf());

    leave = {};
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (this->doneTasks_.size() < 3) {
        ASSERT_TRUE(std::chrono::steady_clock::now() < deadline) << "the other service's queued task did not run";
        if (limiter.hdlDoneFut() == 0) {
            if (msgLeft_())
                getMsgSelf()->handleAllMsg();
            else
                timedwait();
        }
    }
    std::sort(this->doneTasks_.begin(), this->doneTasks_.end());
    EXPECT_EQ(std::vector<int>({1, 2, 11}), this->doneTasks_) << "REQ: a hole from the ended service does not block the other";
    EXPECT_EQ(0, g_unexpectedEntries.load()) << "REQ: the ended service's queued task does not run";
    mainJoinAll(limiter);
}

// ***********************************************************************************************
// BUF_FULL: a full buffer fails the submitter. Tests differ by who owns the queued tasks.
// ***********************************************************************************************
TYPED_TEST(LimitThreadBackTest, GOLD_bufFull_ownTasks)
{
    g_unexpectedEntries.store(0);
    LimitThreadBack<TypeParam> limiter(1, 2);
    auto failed = limiter.tryStartStrand();
    ASSERT_FALSE(failed.invalid());
    ASSERT_TRUE(failed.newTaskOK(quickEntry, noteBack(this->doneTasks_, 1)));
    ASSERT_TRUE(failed.newTaskOK(unexpectedEntry, noteBack(this->doneTasks_, 11)));
    ASSERT_TRUE(failed.newTaskOK(unexpectedEntry, noteBack(this->doneTasks_, 12)));
    EXPECT_EQ(2u, limiter.nBuf());
    auto kept = make_over<int>(5);
    EXPECT_FALSE(failed.newTaskOK(unexpectedEntryWithArg, unexpectedBack(), std::move(kept)));
    EXPECT_TRUE(kept) << "REQ: refusal does not take the caller's object";
    EXPECT_EQ(0, g_unexpectedEntries.load()) << "REQ: a refusal does not run entryFN";
    EXPECT_TRUE(failed.invalid());
    EXPECT_EQ(0u, limiter.nBuf()) << "REQ: failing the strand drops its queued tasks";
    EXPECT_FALSE(failed.newTaskOK(unexpectedEntry, unexpectedBack()));
    EXPECT_TRUE(limiter.tryStartStrand().invalid()) << "REQ: the running task still fills the only execution slot";
    mainJoinAll(limiter);
    EXPECT_FALSE(limiter.isOverload()) << "REQ: the failed service is already gone once the slot is free";
    EXPECT_FALSE(failed.newTaskOK(unexpectedEntry, unexpectedBack())) << "REQ: a failed service stays failed";
    EXPECT_EQ(0, g_unexpectedEntries.load());
    auto next = limiter.tryStartStrand();
    ASSERT_FALSE(next.invalid());
    ASSERT_TRUE(next.newTaskOK(quickEntry, noteBack(this->doneTasks_, 13)));
    mainJoinAll(limiter);
    EXPECT_EQ(std::vector<int>({1, 13}), this->doneTasks_);
}

TYPED_TEST(LimitThreadBackTest, GOLD_bufFull_mixedTasks)
{
    g_unexpectedEntries.store(0);
    LimitThreadBack<TypeParam> limiter(2, 4);
    auto failed = limiter.tryStartStrand();
    auto healthy = limiter.tryStartStrand();
    ASSERT_FALSE(failed.invalid());
    ASSERT_FALSE(healthy.invalid());
    ASSERT_TRUE(failed.newTaskOK(quickEntry, viaMsgSelf([&](SafePtr<void>) {
        this->doneTasks_.push_back(2);
        EXPECT_FALSE(failed.newTaskOK(unexpectedEntry, unexpectedBack()));
    })));
    ASSERT_TRUE(healthy.newTaskOK(quickEntry, [](SafePtr<void>) {}));  // the other execution slot
    ASSERT_TRUE(failed.newTaskOK(unexpectedEntry, noteBack(this->doneTasks_, 21)));
    ASSERT_TRUE(healthy.newTaskOK(quickEntry, noteBack(this->doneTasks_, 11)));
    ASSERT_TRUE(healthy.newTaskOK(quickEntry, noteBack(this->doneTasks_, 12)));
    ASSERT_TRUE(failed.newTaskOK(unexpectedEntry, noteBack(this->doneTasks_, 22)));
    EXPECT_FALSE(failed.newTaskOK(unexpectedEntry, unexpectedBack()));
    EXPECT_TRUE(failed.invalid());
    ASSERT_TRUE(healthy.newTaskOK(quickEntry, noteBack(this->doneTasks_, 13)))
        << "REQ: the healthy service can queue without a prior buffer query";
    EXPECT_EQ(3u, limiter.nBuf());
    mainJoinAll(limiter);
    std::sort(this->doneTasks_.begin(), this->doneTasks_.end());
    EXPECT_EQ(std::vector<int>({2, 11, 12, 13}), this->doneTasks_);
    EXPECT_FALSE(failed.newTaskOK(unexpectedEntry, unexpectedBack())) << "REQ: a failed service stays failed";
    EXPECT_EQ(0, g_unexpectedEntries.load()) << "REQ: a refusal does not run entryFN";
    auto next = limiter.tryStartStrand();
    ASSERT_FALSE(next.invalid()) << "REQ: the failed service is already free";
    EXPECT_FALSE(failed.newTaskOK(unexpectedEntry, unexpectedBack()));
    EXPECT_EQ(0, g_unexpectedEntries.load());
}

// Both execution slots and the buffer belong to a healthy strand. The other fails without evicting any of them.
TYPED_TEST(LimitThreadBackTest, GOLD_bufFull_othersTasks)
{
    g_unexpectedEntries.store(0);
    LimitThreadBack<TypeParam> limiter(2, 3);
    auto failed = limiter.tryStartStrand();
    auto healthy = limiter.tryStartStrand();
    ASSERT_FALSE(failed.invalid());
    ASSERT_FALSE(healthy.invalid());
    ASSERT_TRUE(healthy.newTaskOK(quickEntry, noteBack(this->doneTasks_, 21)));
    ASSERT_TRUE(healthy.newTaskOK(quickEntry, noteBack(this->doneTasks_, 22)));
    EXPECT_EQ(2u, limiter.nFut());
    for (int id : {23, 24, 25})
        ASSERT_TRUE(healthy.newTaskOK(quickEntry, noteBack(this->doneTasks_, id)));
    EXPECT_EQ(3u, limiter.nBuf());
    EXPECT_FALSE(failed.newTaskOK(unexpectedEntry, unexpectedBack()));
    EXPECT_TRUE(failed.invalid());
    EXPECT_EQ(0, g_unexpectedEntries.load()) << "REQ: a refusal does not run entryFN";
    EXPECT_EQ(3u, limiter.nBuf());  // the failed user evicted none of the healthy backlog
    EXPECT_TRUE(limiter.tryStartStrand().invalid()) << "REQ: the running tasks still fill the cap";
    limiter.outerOverload(true);
    EXPECT_TRUE(limiter.tryStartStrand().invalid());
    mainJoinAll(limiter);  // the healthy backlog runs while outer stays
    std::sort(this->doneTasks_.begin(), this->doneTasks_.end());
    EXPECT_EQ(std::vector<int>({21, 22, 23, 24, 25}), this->doneTasks_);
    EXPECT_TRUE(limiter.isOverload());
    EXPECT_TRUE(limiter.tryStartStrand().invalid());
    EXPECT_FALSE(failed.newTaskOK(unexpectedEntry, unexpectedBack())) << "REQ: a failed service stays failed";
    limiter.outerOverload(false);
    auto next = limiter.tryStartStrand();
    ASSERT_FALSE(next.invalid()) << "REQ: the failed user had no queued task left, so its slot is already free";
    ASSERT_TRUE(next.newTaskOK(quickEntry, noteBack(this->doneTasks_, 13)));
    mainJoinAll(limiter);
    std::sort(this->doneTasks_.begin(), this->doneTasks_.end());  // two workers need not finish in dispatch order
    EXPECT_EQ(std::vector<int>({13, 21, 22, 23, 24, 25}), this->doneTasks_);
    EXPECT_EQ(0, g_unexpectedEntries.load());
}

// ***********************************************************************************************
// API: capacity, arguments, and the unlimited backend
// ***********************************************************************************************
TYPED_TEST(LimitThreadBackTest, GOLD_refusedStrandCanRetryWithSameArgument)
{
    LimitThreadBack<TypeParam> limiter(1, 2);
    auto ignoreResult = [](SafePtr<void>) {};
    auto strand = limiter.tryStartStrand();
    ASSERT_FALSE(strand.invalid());
    ASSERT_TRUE(strand.newTaskOK(quickEntry, ignoreResult));

    auto payload = make_over<bool>(true);
    auto returnPayload = [](SafePtrOver<bool> value) -> SafePtrOver<void> { return value; };
    auto refused = [&] {
        return limiter.newTaskOK(returnPayload, unexpectedBack(), std::move(payload));
    };
    ASSERT_FALSE(refused()) << "REQ: refuse new strand";
    ASSERT_TRUE(payload) << "REQ: refusal must leave the payload with the caller";

    mainJoinAll(limiter);  // the first task is done; the user still holds the slot
    EXPECT_TRUE(limiter.isOverload()) << "REQ: the user still holds the only strand slot";
    EXPECT_TRUE(limiter.tryStartStrand().invalid());
    ASSERT_FALSE(refused()) << "REQ: retry failed since the user has not left";
    ASSERT_TRUE(payload) << "REQ: refusal must leave the payload with the caller";

    EXPECT_FALSE(limiter.newTaskOK(quickEntry, unexpectedBack())) << "REQ: reject solo task";

    ASSERT_TRUE(strand.newTaskOK(quickEntry, noteBack(this->doneTasks_, 1)))
        << "REQ: an admitted strand can continue";
    EXPECT_EQ(0u, limiter.nBuf()) << "REQ: the free slot runs it without buffering";
    mainJoinAll(limiter);
    EXPECT_EQ(std::vector<int>({1}), this->doneTasks_);

    strand = {};
    ASSERT_TRUE(limiter.newTaskOK(returnPayload, noteBack(this->doneTasks_, 2), std::move(payload)))
        << "REQ: retry with the same payload after the user leaves";
    mainJoinAll(limiter);
    EXPECT_EQ(std::vector<int>({1, 2}), this->doneTasks_) << "REQ: the retried task completed";
}

namespace
{
std::atomic<bool> g_canEndTh{true};

struct ReleaseWorkerOnExit {  // ensure thread over in abnormal exit
    ~ReleaseWorkerOnExit() { g_canEndTh.store(true); }
};

SafePtrOver<void> longEntry()
{
    while (!g_canEndTh.load())
        std::this_thread::yield();
    return make_over<bool>(true);
}
}  // namespace

// One task is blocked, then the same second newTaskOK. The raw backend takes it.
// A solo task does not queue: a full execution cap refuses it and keeps the caller's object.
TYPED_TEST(LimitThreadBackTest, rawBack_takesSecond_limitRefuses)
{
    std::vector<int> rawRan, limitedRan;
    TypeParam raw(1);
    LimitThreadBack<TypeParam> limiter(1);
    ReleaseWorkerOnExit releaseOnExit;
    g_canEndTh = false;
    ASSERT_TRUE(raw.newTaskOK(longEntry, noteBack(rawRan, 1)));
    ASSERT_TRUE(limiter.newTaskOK(longEntry, noteBack(limitedRan, 1)));

    EXPECT_TRUE(raw.newTaskOK(quickEntry, noteBack(rawRan, 2))) << "REQ: the raw backend still accepts the next task";
    EXPECT_EQ(2u, raw.nFut());

    auto kept = make_over<int>(4);
    EXPECT_FALSE(limiter.newTaskOK(
        [](SafePtrOver<int>) -> SafePtrOver<void> { return {}; },
        unexpectedBack(), std::move(kept))) << "REQ: cap full, a solo task does not queue";
    EXPECT_TRUE(kept) << "REQ: refusal does not take the caller's object";
    EXPECT_FALSE(limiter.newTaskOK(quickEntry, unexpectedBack()));
    EXPECT_EQ(1u, limiter.nFut());
    EXPECT_EQ(0u, limiter.nBuf());

    g_canEndTh = true;
    while (raw.nFut() > 0) {
        if (raw.hdlDoneFut() == 0)
            timedwait();
    }
    mainJoinAll(limiter);
    std::sort(rawRan.begin(), rawRan.end());  // raw AsyncBack can complete either first
    EXPECT_EQ(std::vector<int>({1, 2}), rawRan);
    EXPECT_EQ(std::vector<int>({1}), limitedRan);
}

TYPED_TEST(LimitThreadBackTest, zeroBuf_meansMaxBuf_admittedStrandQueues)
{
    LimitThreadBack<TypeParam> limiter(1, 0);
    auto strand = limiter.tryStartStrand();
    ASSERT_FALSE(strand.invalid());
    ASSERT_TRUE(strand.newTaskOK(quickEntry, noteBack(this->doneTasks_, 1)));
    ASSERT_TRUE(strand.newTaskOK(quickEntry, noteBack(this->doneTasks_, 2)))
        << "REQ: aMaxBuf=0 is MAX_BUF, so the accepted strand queues";
    EXPECT_FALSE(strand.invalid());
    EXPECT_EQ(1u, limiter.nBuf());
    mainJoinAll(limiter);
    EXPECT_EQ(std::vector<int>({1, 2}), this->doneTasks_);
    ASSERT_TRUE(strand.newTaskOK(quickEntry, noteBack(this->doneTasks_, 3)))
        << "REQ: the same strand accepts another task after the queue has run";
    mainJoinAll(limiter);
    EXPECT_EQ(std::vector<int>({1, 2, 3}), this->doneTasks_);
}

TYPED_TEST(LimitThreadBackTest, zeroInFlight_stillAccepts)
{
    LimitThreadBack<TypeParam> limiter(0, 4);
    EXPECT_FALSE(limiter.isOverload()) << "REQ: 0 is the default cap, not a closed service";
    auto strand = limiter.tryStartStrand();
    ASSERT_FALSE(strand.invalid());
    ASSERT_TRUE(strand.newTaskOK(quickEntry, noteBack(this->doneTasks_, 1)));
    mainJoinAll(limiter);
    EXPECT_EQ(std::vector<int>({1}), this->doneTasks_);
}

// A null entry does not run and does not take the caller's object. A throwing callback is caught.
TYPED_TEST(LimitThreadBackTest, nullEntry_keepsArg_throwIsCaught)
{
    LimitThreadBack<TypeParam> limiter(1);
    auto strand = limiter.tryStartStrand();
    ASSERT_FALSE(strand.invalid());
    using Entry = SafePtrOver<void>(*)(SafePtrOver<int>);
    Entry nullEntry = nullptr;
    auto kept = make_over<int>(3);
    bool called = false;
    EXPECT_TRUE(strand.newTaskOK(nullEntry, [&](SafePtr<void> ret) {
        EXPECT_FALSE(ret);
        called = true;
        throw 1;
    }, std::move(kept)));
    EXPECT_TRUE(called);
    EXPECT_TRUE(kept);
}

static_assert(!std::is_copy_constructible_v<Strand>);
static_assert(std::is_move_constructible_v<Strand>);
static_assert(std::is_move_assignable_v<Strand>);
static_assert(std::is_default_constructible_v<Strand>);
static_assert(!std::is_aggregate_v<Strand>);
static_assert(!std::is_convertible_v<LimitThreadBack<ThPoolBack>*, ThreadBack*>);
static_assert(!std::is_convertible_v<LimitThreadBack<AsyncBack>*, ThreadBack*>);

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
    EXPECT_FALSE(moved.newTaskOK(quickEntry, {})) << "REQ: a null callback is refused";

    mainJoinAll(limiter);
    EXPECT_EQ(std::vector<int>({1}), this->doneTasks_);

    moved = {};
    EXPECT_FALSE(limiter.isOverload());

    auto next = limiter.tryStartStrand();
    ASSERT_FALSE(next.invalid());
    mainJoinAll(limiter);
}

// Leaving by exception frees the slot. The catch is not an assertion failure.
TYPED_TEST(LimitThreadBackTest, GOLD_exception_releasesService)
{
    struct Left {};
    LimitThreadBack<TypeParam> limiter(1);
    try {
        auto strand = limiter.tryStartStrand();
        EXPECT_FALSE(strand.invalid());
        if (!strand.invalid())
            throw Left{};
    } catch (const Left&) {}
    EXPECT_FALSE(limiter.isOverload());
    ASSERT_FALSE(limiter.tryStartStrand().invalid());
}

// The limiter may die first. The surviving Strand refuses without a callback, then dies quietly.
TYPED_TEST(LimitThreadBackTest, GOLD_limiterDiesFirst_strandRefuses)
{
    Strand strand;
    {
        LimitThreadBack<TypeParam> limiter(1);
        strand = limiter.tryStartStrand();
        ASSERT_FALSE(strand.invalid());
        EXPECT_TRUE(limiter.tryStartStrand().invalid());
    }
    EXPECT_TRUE(strand.invalid());
    EXPECT_FALSE(strand.newTaskOK(quickEntry, unexpectedBack()));
    EXPECT_TRUE(this->doneTasks_.empty());
    strand = {};
}

TYPED_TEST(LimitThreadBackTest, dtor_dropsQueued_noBackFN)
{
    std::atomic<int> nBack{0};
    Strand strand;
    {
        LimitThreadBack<TypeParam> limiter(1, 4);
        strand = limiter.tryStartStrand();
        ASSERT_FALSE(strand.invalid());
        ASSERT_TRUE(strand.newTaskOK(quickEntry, [](SafePtr<void>) {}));
        ASSERT_TRUE(strand.newTaskOK(quickEntry, [&](SafePtr<void>) { nBack += 1; }));
        EXPECT_EQ(1u, limiter.nBuf());
    }
    EXPECT_TRUE(strand.invalid());
    EXPECT_EQ(0, nBack.load());
}

// ***********************************************************************************************
// CB: a deferred callback observes the limiter after its task
// ***********************************************************************************************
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
    ASSERT_TRUE(strand.newTaskOK(quickEntry, noteBack(this->doneTasks_, 11)));
    pumpQueuedMsg(limiter);  // before the continuation's own callback
    mainJoinAll(limiter);
    EXPECT_EQ(std::vector<int>({1, 11}), this->doneTasks_);
}

// A deferred callback can set outer overload. That flag stays, and the freed slot still runs the backlog.
TYPED_TEST(LimitThreadBackTest, backFN_outerOverload_isKept)
{
    LimitThreadBack<TypeParam> limiter(1, 4);
    auto strand = limiter.tryStartStrand();
    ASSERT_FALSE(strand.invalid());
    ASSERT_TRUE(strand.newTaskOK(quickEntry, viaMsgSelf([&](SafePtr<void>) {
        limiter.outerOverload(true);
    })));
    ASSERT_TRUE(strand.newTaskOK(quickEntry, noteBack(this->doneTasks_, 2)));
    EXPECT_EQ(1u, limiter.nBuf()) << "REQ: the slot is full, so the continuation queues";

    pumpQueuedMsg(limiter);
    EXPECT_TRUE(limiter.isOverload()) << "REQ: backFN's outerOverload(true) stays";
    EXPECT_EQ(0u, limiter.nBuf()) << "REQ: the freed slot runs the backlog while outer stays";
    EXPECT_EQ(1u, limiter.nFut());
    EXPECT_TRUE(this->doneTasks_.empty());
    mainJoinAll(limiter);
    EXPECT_EQ(std::vector<int>({2}), this->doneTasks_);
    strand = {};
    EXPECT_TRUE(limiter.isOverload()) << "REQ: ending the user does not clear the outer overload";
    limiter.outerOverload(false);
    EXPECT_FALSE(limiter.isOverload());
}

// ***********************************************************************************************
// The business object owns the Strand. Handlers are its functions. Domino only runs them.
// ***********************************************************************************************
template<class aBack>
struct UserServiceTest : UtInitObjAnywhere
{
    UserServiceTest() { mt_getMainTH(); }

    struct Owner {
        Strand strand_{};
        explicit Owner(Strand aStrand) : strand_(std::move(aStrand)) {}
    };
};
using ServiceBacks = Types<ThPoolBack, AsyncBack>;
TYPED_TEST_SUITE(UserServiceTest, ServiceBacks);

// A handler already posted for owner A submits on A's strand, even if B is admitted before it runs.
TYPED_TEST(UserServiceTest, GOLD_queuedHdlr_keepsTheUserWhoPostedIt)
{
    using Dom = HdlrDomino<Domino>;
    g_unexpectedEntries.store(0);
    LimitThreadBack<TypeParam> limiter(1, 4);
    Dom dom(this->uniLogName());
    ASSERT_TRUE(dom.setPrev("Query", {{"Login", true}}) != Domino::D_EVENT_FAILED_RET);

    typename TestFixture::Owner first(limiter.tryStartStrand());
    ASSERT_FALSE(first.strand_.invalid());
    bool ran = false;
    bool took = true;
    ASSERT_NE(Domino::D_EVENT_FAILED_RET, dom.setHdlr("Query", [&] {
        ran = true;
        took = first.strand_.newTaskOK(unexpectedEntry, unexpectedBack());
    }));
    ASSERT_EQ(1u, dom.setState({{"Login", true}}));
    EXPECT_FALSE(ran);
    ASSERT_GT(getMsgSelf()->nMsg(), 0u);

    first.strand_ = {};
    typename TestFixture::Owner second(limiter.tryStartStrand());
    ASSERT_FALSE(second.strand_.invalid());
    while (getMsgSelf()->nMsg())
        getMsgSelf()->handleAllMsg();

    EXPECT_TRUE(ran);
    EXPECT_FALSE(took) << "REQ: A's handler does not submit on B";
    EXPECT_FALSE(second.strand_.invalid());
    EXPECT_EQ(0, g_unexpectedEntries.load());
}

// Drop the handler, then the owner. The queued message keeps only a weak callback, so it does not run.
TYPED_TEST(UserServiceTest, GOLD_dropOwner_queuedHdlrDoesNotRun)
{
    using Dom = HdlrDomino<Domino>;
    struct Owner {
        Strand strand_{};
        explicit Owner(Strand aStrand) : strand_(std::move(aStrand)) {}
    };
    LimitThreadBack<TypeParam> limiter(1, 4);
    Dom dom(this->uniLogName());
    int hits = 0;
    auto owner = std::make_unique<Owner>(limiter.tryStartStrand());
    ASSERT_FALSE(owner->strand_.invalid());
    ASSERT_NE(Domino::D_EVENT_FAILED_RET, dom.setHdlr("Go", [&hits] { ++hits; }));
    ASSERT_EQ(1u, dom.setState({{"Go", true}}));
    EXPECT_EQ(0, hits);
    ASSERT_GT(getMsgSelf()->nMsg(), 0u);

    ASSERT_TRUE(dom.rmOneHdlrOK("Go"));
    EXPECT_TRUE(limiter.tryStartStrand().invalid()) << "REQ: removing the handler keeps the strand";
    owner.reset();
    auto next = limiter.tryStartStrand();
    ASSERT_FALSE(next.invalid()) << "REQ: destroying the owner frees its strand";
    while (getMsgSelf()->nMsg())
        getMsgSelf()->handleAllMsg();

    EXPECT_EQ(0, hits) << "REQ: a removed handler does not run after its owner is gone";
    EXPECT_FALSE(next.invalid()) << "REQ: the queued message does not end the new strand";
}

}  // namespace
