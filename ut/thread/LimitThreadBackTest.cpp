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

// Hold a slot so later submits stay in buf_ until the test looks at it.
std::atomic<bool> g_blockEntryFlag_1{false};
std::atomic<bool> g_blockEntryFlag_2{false};
std::atomic<bool> g_marked{false};
std::vector<int> g_started;

template<class aLimiter>
void waitFlyIdle(aLimiter& aLimiterObj)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (aLimiterObj.nFly() > 0) {
        ASSERT_TRUE(std::chrono::steady_clock::now() < deadline) << "worker did not finish";
        std::this_thread::yield();
    }
}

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

}  // namespace

// ***********************************************************************************************
template<class aBack>
struct LimitThreadBackTest : UtInitObjAnywhere
{
    LimitThreadBackTest() { mt_getMainTH(); }

    // -------------------------------------------------------------------------------------------
    std::vector<int> doneTasks_;
};
using LimitBacks = Types<MT_ThPoolBack, MT_AsyncBack>;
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

TYPED_TEST(LimitThreadBackTest, GOLD_normalStrand_moveExtendsLife)
{
    LimitThreadBack<TypeParam> limiter;
    auto foo = [&]() {
        auto s1 = limiter.tryStartStrand();
        EXPECT_TRUE(s1.newTaskOK(quickEntry, noteBack(this->doneTasks_, 1))) << "REQ: submit task 1";
        return s1;
    };
    auto s2 = foo();  // mv to extend lifetime of s1
    EXPECT_FALSE(s2.invalid()) << "REQ: move extends strand lifetime";

    ASSERT_TRUE(s2.newTaskOK(quickEntry, noteBack(this->doneTasks_, 2))) << "REQ: moved strand can still submit";
    mainJoinAll(limiter);
    std::sort(this->doneTasks_.begin(), this->doneTasks_.end());
    EXPECT_EQ(std::vector<int>({1, 2}), this->doneTasks_) << "REQ: tasks done";
}

TYPED_TEST(LimitThreadBackTest, soloStrand)
{
    LimitThreadBack<TypeParam> limiter(1);
    ASSERT_TRUE (limiter.newTaskOK(quickEntry, noteBack(this->doneTasks_, 1))) << "REQ: task implicitly starts solo strand";

    auto payload = make_over<bool>(true);
    auto returnPayload = [](SafePtrOver<bool> aPayload) { return aPayload; };
    ASSERT_FALSE(limiter.newTaskOK(returnPayload, noteBack(this->doneTasks_, 2), std::move(payload)))
        << "REQ: diff solo strand -> reject";
    ASSERT_TRUE(payload) << "REQ: refusal leaves arg with caller";

    mainJoinAll(limiter);
    EXPECT_EQ(std::vector<int>({1}), this->doneTasks_) << "REQ: exe 1st solo strand OK";

    // 3rd solo strand:
    ASSERT_TRUE(limiter.newTaskOK(returnPayload, noteBack(this->doneTasks_, 2), std::move(payload)))
        << "REQ: 1st solo done -> retry with same arg OK";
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

#define OVERLOAD
// ***********************************************************************************************
TYPED_TEST(LimitThreadBackTest, GOLD_innerThreadOverload_rejectNewStrand_acceptOld)
{
    LimitThreadBack<TypeParam> limiter(2);  // 2 threads limit 2 fly-tasks
    g_blockEntryFlag_1 = true;
    g_blockEntryFlag_2 = true;
    auto strand = limiter.tryStartStrand();

    ASSERT_TRUE(strand.newTaskOK(blockEntry_1, noteBack(this->doneTasks_, 11)));
    EXPECT_FALSE(limiter.isOverload());
    ASSERT_TRUE(strand.newTaskOK(blockEntry_2, noteBack(this->doneTasks_, 12)));
    EXPECT_TRUE(limiter.isOverload()) << "REQ: inner thread overload";

    EXPECT_TRUE(limiter.tryStartStrand().invalid()) << "REQ: reject new strand";

    EXPECT_EQ(0, limiter.nBuf());
    ASSERT_TRUE(strand.newTaskOK(quickEntry, noteBack(this->doneTasks_, 13)));
    EXPECT_EQ(1u, limiter.nBuf()) << "REQ: accept old strand's task -> buffer";

    g_blockEntryFlag_1 = false;
    g_blockEntryFlag_2 = false;
    mainJoinAll(limiter);
    std::sort(this->doneTasks_.begin(), this->doneTasks_.end());
    EXPECT_EQ(std::vector<int>({11, 12, 13}), this->doneTasks_) << "REQ: tasks done";

    EXPECT_FALSE(strand.invalid());
    EXPECT_FALSE(limiter.isOverload());
    EXPECT_FALSE(limiter.tryStartStrand().invalid()) << "REQ: overload released -> accept new strand";
}

TYPED_TEST(LimitThreadBackTest, GOLD_innerStrandOverload_rejectNewStrand_acceptOld)
{
    LimitThreadBack<TypeParam> limiter(2);  // 2 threads limit 2 strands
    auto s1 = limiter.tryStartStrand();
    EXPECT_FALSE(limiter.isOverload());
    auto s2 = limiter.tryStartStrand();
    EXPECT_TRUE(limiter.isOverload()) << "REQ: inner strand overload";

    EXPECT_TRUE(limiter.tryStartStrand().invalid()) << "REQ: reject new strand";

    ASSERT_TRUE(s1.newTaskOK(quickEntry, noteBack(this->doneTasks_, 11)))
        << "REQ: accept old strand's task (inner thread not overloaded yet)";

    s2 = {};
    EXPECT_FALSE(limiter.isOverload());
    EXPECT_FALSE(limiter.tryStartStrand().invalid()) << "REQ: overload released -> accept new strand";
}

TYPED_TEST(LimitThreadBackTest, GOLD_outerOverload_rejectNewStrand_acceptOld)
{
    LimitThreadBack<TypeParam> limiter(2);  // avoid mixed overload
    auto strand = limiter.tryStartStrand();

    limiter.outerOverload(true);
    EXPECT_TRUE(limiter.isOverload()) << "REQ: outer overload";

    EXPECT_TRUE(limiter.tryStartStrand().invalid()) << "REQ: reject new strand";

    ASSERT_TRUE(strand.newTaskOK(quickEntry, noteBack(this->doneTasks_, 11)))
        << "REQ: accept old strand's task";

    limiter.outerOverload(false);
    EXPECT_FALSE(limiter.isOverload());
    EXPECT_FALSE(limiter.tryStartStrand().invalid()) << "REQ: overload released -> accept new strand";
}

TYPED_TEST(LimitThreadBackTest, GOLD_mixOverload_rejectNewStrand_acceptOld)
{
    LimitThreadBack<TypeParam> limiter(2);

    auto s1 = limiter.tryStartStrand();
    auto s2 = limiter.tryStartStrand();  // REQ: strand overload

    ASSERT_TRUE(s1.newTaskOK(quickEntry, noteBack(this->doneTasks_, 11)));
    ASSERT_TRUE(s1.newTaskOK(quickEntry, noteBack(this->doneTasks_, 12)))
        << "REQ: thread overload";

    // overload = strand + thread
    EXPECT_TRUE(limiter.tryStartStrand().invalid()) << "REQ: reject new strand";
    ASSERT_TRUE(s1.newTaskOK(quickEntry, noteBack(this->doneTasks_, 13)))
        << "REQ: accept old strand's task";

    // overload = strand + thread + outer
    limiter.outerOverload(true);  // outer overload
    EXPECT_TRUE(limiter.tryStartStrand().invalid()) << "REQ: reject new strand";
    ASSERT_TRUE(s1.newTaskOK(quickEntry, noteBack(this->doneTasks_, 14)))
        << "REQ: accept old strand's task";

    // overload = thread + outer
    s2 = {};  // release strand overload
    EXPECT_TRUE(limiter.tryStartStrand().invalid()) << "REQ: reject new strand";
    ASSERT_TRUE(s1.newTaskOK(quickEntry, noteBack(this->doneTasks_, 15)))
        << "REQ: accept old strand's task";

    // overload = outer + strand
    mainJoinAll(limiter);          // release thread overload
    limiter.outerOverload(false);  // release outer overload
    auto s3 = limiter.tryStartStrand();
    EXPECT_FALSE(s3.invalid());    // strand overload
    limiter.outerOverload(true);   // outer overload
    EXPECT_TRUE(limiter.tryStartStrand().invalid()) << "REQ: reject new strand";
    ASSERT_TRUE(s1.newTaskOK(quickEntry, noteBack(this->doneTasks_, 16)))
        << "REQ: accept old strand's task";

    // release overload
    limiter.outerOverload(false);
    s3 = {};
    EXPECT_FALSE(limiter.tryStartStrand().invalid()) << "REQ: overload released -> accept new strand";
    ASSERT_TRUE(s1.newTaskOK(quickEntry, noteBack(this->doneTasks_, 17)))
        << "REQ: accept old strand's task";
}

TYPED_TEST(LimitThreadBackTest, GOLD_overload_FifoTasks)
{
    LimitThreadBack<TypeParam> limiter(1);
    auto strand = limiter.tryStartStrand();
    g_started.clear();
    auto entryFN = [](int aId) {
        g_started.push_back(aId);
        return make_over<bool>(true);
    };
    auto ignoreBackFN = [](SafePtr<void>) {};
    ASSERT_TRUE(strand.newTaskOK(entryFN, ignoreBackFN, 11));
    ASSERT_TRUE(strand.newTaskOK(entryFN, ignoreBackFN, 12));
    ASSERT_TRUE(strand.newTaskOK(entryFN, ignoreBackFN, 13));

    mainJoinAll(limiter);
    EXPECT_EQ(std::vector<int>({11, 12, 13}), g_started) << "REQ: FIFO";
}

TYPED_TEST(LimitThreadBackTest, GOLD_quicker_to_fly)
{
    LimitThreadBack<TypeParam> limiter(1);
    auto strand = limiter.tryStartStrand();

    ASSERT_TRUE(strand.newTaskOK(quickEntry, [](SafePtr<void>) {}));  // 1st task occupy the only thread
    ASSERT_TRUE(strand.newTaskOK(quickEntry, [](SafePtr<void>) {}));
    if (0 == limiter.nBuf())  return;  // REQ: if 1st done, 2nd task shall fly immediately

    waitFlyIdle(limiter);  // wait 1st done
    ASSERT_TRUE(strand.newTaskOK(quickEntry, [](SafePtr<void>) {}));  // 3rd task
    EXPECT_LE(limiter.nBuf(), 1u) << "REQ: 3rd task shall at leastpush 2nd to fly";
}

TYPED_TEST(LimitThreadBackTest, GOLD_fly_before_backFN)
{
    LimitThreadBack<TypeParam> limiter(1);
    auto strand = limiter.tryStartStrand();
    g_blockEntryFlag_1 = true;
    g_marked = false;

    ASSERT_TRUE(strand.newTaskOK(blockEntry_1, [&](SafePtr<void>) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!g_marked.load() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::yield();
        EXPECT_TRUE(g_marked.load()) << "REQ: next entry flies before backFN returns";
        this->doneTasks_.push_back(1);
    }));
    ASSERT_TRUE(strand.newTaskOK(
        [] {
            g_marked = true;
            return make_over<bool>(true);
        },
        [&](SafePtr<void>) { this->doneTasks_.push_back(2); }));
    EXPECT_EQ(1u, limiter.nBuf()) << "REQ: 2nd task waits in buf while 1st flies";

    g_blockEntryFlag_1 = false;
    waitFlyIdle(limiter);
    EXPECT_EQ(1u, limiter.nBuf()) << "REQ: 2nd still buffered until main fill";
    mainJoinAll(limiter);
    std::sort(this->doneTasks_.begin(), this->doneTasks_.end());
    EXPECT_EQ(std::vector<int>({1, 2}), this->doneTasks_);
}

#define BUF_FULL
// ***********************************************************************************************
TYPED_TEST(LimitThreadBackTest, GOLD_buf_full)
{
    LimitThreadBack<TypeParam> limiter(2, 2);  // can accept at most 4 tasks & 2 strands
    g_blockEntryFlag_1 = true;
    g_blockEntryFlag_2 = true;
    auto s1 = limiter.tryStartStrand();
    auto s2 = limiter.tryStartStrand();
    ASSERT_TRUE(s1.newTaskOK(blockEntry_1, noteBack(this->doneTasks_, 11)));
    ASSERT_TRUE(s2.newTaskOK(blockEntry_2, noteBack(this->doneTasks_, 21)));  // full fly
    ASSERT_TRUE(s1.newTaskOK(quickEntry,   noteBack(this->doneTasks_, 12)));
    ASSERT_TRUE(s2.newTaskOK(quickEntry,   noteBack(this->doneTasks_, 22)));  // full buf
    EXPECT_EQ(2u, limiter.nBuf());

    ASSERT_FALSE(s1.newTaskOK(quickEntry, noteBack(this->doneTasks_, 13))) << "REQ: full buf -> reject";
    ASSERT_TRUE(s1.invalid()) << "REQ: full buf -> fail the req strand (leave resrc to alive strand)";
    EXPECT_EQ(1u, limiter.nBuf()) << "REQ: discard the failed strand's queued task";
    ASSERT_FALSE(s1.newTaskOK(quickEntry, noteBack(this->doneTasks_, 14))) << "REQ: not accept failed strand";
    ASSERT_TRUE (s2.newTaskOK(quickEntry, noteBack(this->doneTasks_, 23))) << "REQ: not impact other strand";

    g_blockEntryFlag_1 = false;
    g_blockEntryFlag_2 = false;
    mainJoinAll(limiter);  // free all threads
    auto s3 = limiter.tryStartStrand();
    ASSERT_FALSE(s3.invalid()) << "REQ: can accept new strand since failed strand not occupy quota";
    ASSERT_FALSE(s1.newTaskOK(quickEntry, noteBack(this->doneTasks_, 15))) << "REQ: still not accept failed strand";
    ASSERT_TRUE (s2.newTaskOK(quickEntry, noteBack(this->doneTasks_, 24))) << "REQ: still can accept other strand";
    ASSERT_TRUE (s3.newTaskOK(quickEntry, noteBack(this->doneTasks_, 31))) << "REQ: can accept new strand's task";

    mainJoinAll(limiter);
    std::sort(this->doneTasks_.begin(), this->doneTasks_.end());
    EXPECT_EQ(std::vector<int>({11, 21, 22, 23, 24, 31}), this->doneTasks_) << "REQ: not exe queued task of failed strand";
    ASSERT_TRUE(s1.invalid()) << "REQ: fail always";
}

TYPED_TEST(LimitThreadBackTest, buf_full_special)
{
    LimitThreadBack<TypeParam> limiter(2, 2);  // can accept at most 4 tasks & 2 strands
    g_blockEntryFlag_1 = true;
    auto s1 = limiter.tryStartStrand();
    auto s2 = limiter.tryStartStrand();
    ASSERT_TRUE(s1.newTaskOK(blockEntry_1, noteBack(this->doneTasks_, 11)));
    ASSERT_TRUE(s1.newTaskOK(blockEntry_1, noteBack(this->doneTasks_, 12)));  // full fly by s1
    ASSERT_TRUE(s1.newTaskOK(quickEntry,   noteBack(this->doneTasks_, 13)));
    ASSERT_TRUE(s1.newTaskOK(quickEntry,   noteBack(this->doneTasks_, 14)));  // full buf by s1
    EXPECT_EQ(2u, limiter.nBuf());

    ASSERT_FALSE(s2.invalid()) << "REQ: s2 still valid";
    ASSERT_FALSE(s2.newTaskOK(quickEntry, noteBack(this->doneTasks_, 21))) << "REQ: buf full -> reject normal strand";
    ASSERT_TRUE (s2.invalid()) << "REQ: fail -> invalid strand";

    ASSERT_FALSE(limiter.newTaskOK(quickEntry, noteBack(this->doneTasks_, 01))) << "REQ: buf full -> reject solo strand";

    g_blockEntryFlag_1 = false;
    mainJoinAll(limiter);
    std::sort(this->doneTasks_.begin(), this->doneTasks_.end());
    EXPECT_EQ(std::vector<int>({11, 12, 13, 14}), this->doneTasks_) << "REQ: not exe rejected tasks";

    ASSERT_TRUE(s2.invalid()) << "REQ: fail always";
    ASSERT_FALSE(s2.newTaskOK(quickEntry, noteBack(this->doneTasks_, 22))) << "REQ: reject failednormal strand";
    ASSERT_TRUE(limiter.newTaskOK(quickEntry, noteBack(this->doneTasks_, 02))) << "REQ: each solo strand is independent";
    mainJoinAll(limiter);
    EXPECT_EQ(std::vector<int>({11, 12, 13, 14, 02}), this->doneTasks_) << "REQ: not exe rejected tasks";
}

TYPED_TEST(LimitThreadBackTest, forbid_unlimited_tasks)  // hidden buf full
{
    LimitThreadBack<TypeParam> limiter(1, 2);
    auto strand = limiter.tryStartStrand();
    for (int i = 1; i <= 3; ++i) {
        ASSERT_TRUE(strand.newTaskOK(quickEntry, noteBack(this->doneTasks_, i)));
        waitFlyIdle(limiter);  // finished, result not harvested
    }
    EXPECT_EQ(3u, limiter.nFut());
    EXPECT_EQ(0u, limiter.nBuf());

    EXPECT_FALSE(strand.newTaskOK(quickEntry, noteBack(this->doneTasks_, 4)))
        << "REQ: reject, otherwise can create unlimited tasks by this way";
    EXPECT_TRUE(strand.invalid());

    mainJoinAll(limiter);
    std::sort(this->doneTasks_.begin(), this->doneTasks_.end());
    EXPECT_EQ(std::vector<int>({1, 2, 3}), this->doneTasks_) << "REQ: rejected task does not run";
}

#define USR_ABORT
// ***********************************************************************************************
TYPED_TEST(LimitThreadBackTest, GOLD_usr_abrot)
{
    LimitThreadBack<TypeParam> limiter(2, 2);
    g_blockEntryFlag_1 = true;
    g_blockEntryFlag_2 = true;
    auto s1 = limiter.tryStartStrand();
    auto s2 = limiter.tryStartStrand();
    ASSERT_TRUE(s1.newTaskOK(blockEntry_1, noteBack(this->doneTasks_, 11)));
    ASSERT_TRUE(s2.newTaskOK(blockEntry_2, noteBack(this->doneTasks_, 21)));
    ASSERT_TRUE(s1.newTaskOK(quickEntry,   noteBack(this->doneTasks_, 12)));
    ASSERT_TRUE(s2.newTaskOK(quickEntry,   noteBack(this->doneTasks_, 22)));
    EXPECT_EQ(2u, limiter.nBuf()) << "REQ: buf full";

    s1 = {};
    ASSERT_TRUE(s1.invalid()) << "REQ: abort -> invalid strand";
    ASSERT_FALSE(s1.newTaskOK(quickEntry, noteBack(this->doneTasks_, 13))) << "REQ: aborted -> not accept new task";
    ASSERT_TRUE (s2.newTaskOK(quickEntry, noteBack(this->doneTasks_, 23))) << "REQ: abort & garbage tasks not block other strand";

    g_blockEntryFlag_1 = false;
    g_blockEntryFlag_2 = false;
    mainJoinAll(limiter);
    std::sort(this->doneTasks_.begin(), this->doneTasks_.end());
    EXPECT_EQ(std::vector<int>({11, 21, 22, 23}), this->doneTasks_) << "REQ: not exe queued task of aborted strand";
}

TYPED_TEST(LimitThreadBackTest, GOLD_usr_abort_by_exception)  // RAII
{
    struct Left {};
    LimitThreadBack<TypeParam> limiter(2);
    auto s2 = limiter.tryStartStrand();
    try {
        auto s1 = limiter.tryStartStrand();
        ASSERT_TRUE(s1.newTaskOK(quickEntry, noteBack(this->doneTasks_, 11)));
        waitFlyIdle(limiter);  // REQ task 11: finish, not harvested
        EXPECT_EQ(1u, limiter.nFut());
        EXPECT_EQ(std::vector<int>({}), this->doneTasks_);

        g_blockEntryFlag_1 = true;
        g_blockEntryFlag_2 = true;
        ASSERT_TRUE(s1.newTaskOK(blockEntry_1, noteBack(this->doneTasks_, 12)));  // task 12: running
        ASSERT_TRUE(s2.newTaskOK(blockEntry_2, noteBack(this->doneTasks_, 21)));
        ASSERT_TRUE(s1.newTaskOK(quickEntry,   noteBack(this->doneTasks_, 13)));  // task 13: queued
        ASSERT_TRUE(s2.newTaskOK(quickEntry,   noteBack(this->doneTasks_, 22)));
        throw Left{};  // REQ: abort s1
    } catch (const Left&) {}

    ASSERT_TRUE (s2.newTaskOK(quickEntry, noteBack(this->doneTasks_, 23))) << "REQ: abort not block other strand";

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (this->doneTasks_.empty()) {
        ASSERT_TRUE(std::chrono::steady_clock::now() < deadline);
        if (limiter.hdlDoneFut() == 0)
            timedwait();
    }
    EXPECT_EQ(std::vector<int>({11}), this->doneTasks_) << "REQ: abort does not drop unharvested task";

    g_blockEntryFlag_1 = false;
    g_blockEntryFlag_2 = false;
    mainJoinAll(limiter);
    std::sort(this->doneTasks_.begin(), this->doneTasks_.end());
    EXPECT_EQ(std::vector<int>({11, 12, 21, 22, 23}), this->doneTasks_) << "REQ: abort drops queued task";
}

TYPED_TEST(LimitThreadBackTest, GOLD_move_assign_abort)
{
    LimitThreadBack<TypeParam> limiter(2, 2);
    g_blockEntryFlag_1 = true;
    g_blockEntryFlag_2 = true;
    std::vector<Strand> strands;
    strands.push_back(limiter.tryStartStrand());  // REQ: store a strand in a container
    auto s2 = limiter.tryStartStrand();
    ASSERT_TRUE(strands[0].newTaskOK(blockEntry_1, noteBack(this->doneTasks_, 11)));
    ASSERT_TRUE(s2        .newTaskOK(blockEntry_2, noteBack(this->doneTasks_, 21)));
    ASSERT_TRUE(strands[0].newTaskOK(quickEntry,   noteBack(this->doneTasks_, 12)));
    ASSERT_TRUE(s2        .newTaskOK(quickEntry,   noteBack(this->doneTasks_, 22)));

    strands[0] = std::move(s2);  // REQ: replace
    g_blockEntryFlag_1 = false;
    g_blockEntryFlag_2 = false;
    mainJoinAll(limiter);
    std::sort(this->doneTasks_.begin(), this->doneTasks_.end());
    EXPECT_EQ(std::vector<int>({11, 21, 22}), this->doneTasks_) << "REQ: 2nd strand OK; side effect: abort the 1st strand";
}

TYPED_TEST(LimitThreadBackTest, limiter_die_before_strands)
{
    Strand s1;
    Strand s2;
    {
        LimitThreadBack<TypeParam> limiter(2);
        s1 = limiter.tryStartStrand();
        s2 = limiter.tryStartStrand();
        ASSERT_TRUE(s1.newTaskOK(quickEntry, noteBack(this->doneTasks_, 11)));
        ASSERT_TRUE(s2.newTaskOK(quickEntry, noteBack(this->doneTasks_, 21)));
        waitFlyIdle(limiter);  // finish, not harvested
        EXPECT_EQ(2u, limiter.nFut());
        EXPECT_EQ(std::vector<int>({}), this->doneTasks_);

        g_blockEntryFlag_1 = true;
        g_blockEntryFlag_2 = true;
        ASSERT_TRUE(s1.newTaskOK(blockEntry_1, noteBack(this->doneTasks_, 12)));  // running
        ASSERT_TRUE(s2.newTaskOK(blockEntry_2, noteBack(this->doneTasks_, 22)));
        ASSERT_TRUE(s1.newTaskOK(quickEntry,   noteBack(this->doneTasks_, 13)));  // queued
        ASSERT_TRUE(s2.newTaskOK(quickEntry,   noteBack(this->doneTasks_, 23)));

        // otherwise will block ~LimitThreadBack
        g_blockEntryFlag_1 = false;
        g_blockEntryFlag_2 = false;
        }  // REQ: limiter die before strands

    EXPECT_TRUE(s1.invalid()) << "REQ: limiter die -> invalidate all strands";
    EXPECT_TRUE(s2.invalid());
    EXPECT_FALSE(s1.newTaskOK(quickEntry, unexpectedBack())) << "REQ: can't accept new task";
    EXPECT_FALSE(s2.newTaskOK(quickEntry, unexpectedBack()));

    timedwait(0, 0);  // destructor joined the worker, which may already have pinged
    EXPECT_EQ(std::vector<int>({}), this->doneTasks_) << "REQ: limiter die -> drop all tasks";
}

#define MISC
// ***********************************************************************************************
TYPED_TEST(LimitThreadBackTest, GOLD_limit_only_in_LimitThreadBack)
{
    TypeParam raw(1);  // same cap as soloStrand
    ASSERT_TRUE(raw.newTaskOK(quickEntry, noteBack(this->doneTasks_, 1)));
    ASSERT_TRUE(raw.newTaskOK(quickEntry, noteBack(this->doneTasks_, 2)));
    EXPECT_EQ(2u, raw.nFut()) << "REQ: aBackType always accepts, leaving limits to LimitThreadBack";
}

TYPED_TEST(LimitThreadBackTest, invalid_buf_size_to_default)
{
    using Limiter = LimitThreadBack<TypeParam>;
    for (size_t cap : {size_t(0), size_t(-1)}) {  // too small, too big
        Limiter limiter(cap, cap);
        EXPECT_EQ(LimitThreadBack<TypeParam>::MAX_BUF, limiter.nMaxBuf()) << "REQ: invalid buf -> default";
    }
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
    SafePtrOver<void> (*nullEntry)(SafePtrOver<int>) = nullptr;
    auto payload = make_over<int>(1);

    EXPECT_TRUE(strand.newTaskOK(nullEntry,
        [&](SafePtr<void> aRet) {
            EXPECT_FALSE(aRet) << "REQ: null entry -> fail result";
            this->doneTasks_.push_back(1);
            throw 1;  // cov: throw in backFN
        },
        std::move(payload)));
    EXPECT_EQ(std::vector<int>({1}), this->doneTasks_) << "REQ: call backFN immediately";
    EXPECT_TRUE(payload) << "REQ: null entry leaves arg with caller";
}

static_assert(!std::is_copy_constructible_v<Strand>);
static_assert(!std::is_convertible_v<LimitThreadBack<MT_ThPoolBack>*, MT_ThreadBack*>);
static_assert(!std::is_convertible_v<LimitThreadBack<MT_AsyncBack>*, MT_ThreadBack*>);

}  // namespace
