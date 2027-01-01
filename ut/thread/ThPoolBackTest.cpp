/**
 * Copyright 2024 Nokia
 * Copyright 2026 Shi-Zhong Chen
 * Licensed under the BSD 3 Clause license
 * SPDX-License-Identifier: BSD-3-Clause
 */
#define  THREAD_BACK_TYPE  MT_ThPoolBack
#define  THREAD_BACK_TEST  ThPoolBackTest
#include "ThreadBackTest.hpp"
#undef   THREAD_BACK_TYPE
#undef   THREAD_BACK_TEST

using std::chrono::duration_cast;
using std::chrono::high_resolution_clock;
using std::chrono::microseconds;

namespace rlib
{
namespace {
std::atomic<bool> g_inTask{false};
MT_ThPoolBack* g_pool = nullptr;       // dtor test watches the pool's own stop flag
}
// ***********************************************************************************************
TEST_F(ThPoolBackTest, performance)
{
    const size_t maxThread = 100;  // github ci can afford 100 (1000+ slower than belinb03)

    MT_ThPoolBack thPoolBack(maxThread);
    auto start = high_resolution_clock::now();
    for (size_t i = 0; i < maxThread; i++)
        EXPECT_TRUE(thPoolBack.newTaskOK(
            []  // entryFn
            {
                std::this_thread::yield();  // hung like real time-cost task
                return make_over<bool>(true);
            },
            [](SafePtr<void>) {}  // backFn
        ));
    for (size_t nHandled = 0; nHandled < maxThread; nHandled += thPoolBack.hdlDoneFut())
        timedwait();
    auto dur = duration_cast<microseconds>(high_resolution_clock::now() - start);
    HID("MT_ThPoolBack cost=" << dur.count() << "us");
    // - belinb03 :  8~ 20 faster than MT_AsyncBack
    // - github ci: 40~100 slower than MT_AsyncBack

    MT_AsyncBack asyncBack(maxThread);
    start = high_resolution_clock::now();
    for (size_t i = 0; i < maxThread; i++)
        EXPECT_TRUE(asyncBack.newTaskOK(
            []  // entryFn
            {
                std::this_thread::yield();  // hung like real time-cost task
                return make_over<bool>(true);
            },
            [](SafePtr<void>) {}  // backFn
        ));
    for (size_t nHandled = 0; nHandled < maxThread; nHandled += asyncBack.hdlDoneFut())
        timedwait();
    dur = duration_cast<microseconds>(high_resolution_clock::now() - start);
    HID("MT_AsyncBack cost=" << dur.count() << "us");
}

// ***********************************************************************************************
// task1 returns only after stop, so the worker exits without taking the queued task2
TEST_F(ThPoolBackTest, dtor_discards_finished_and_queued_backFN)
{
    g_inTask = false;
    std::atomic<int> nBack{0};
    {
        MT_ThPoolBack pool(1);
        g_pool = &pool;
        EXPECT_TRUE(pool.newTaskOK(
            []() -> SafePtrOver<void> {
                g_inTask = true;
                while (g_pool && !g_pool->mt_stopping_forUt()) std::this_thread::yield();
                return make_over<bool>(true);
            },
            [&](SafePtr<void>) { nBack += 1; }
        ));
        while (!g_inTask) std::this_thread::yield();  // else stop may come before task1 starts
        EXPECT_TRUE(pool.newTaskOK(
            [] { return make_over<bool>(true); },
            [&](SafePtr<void>) { nBack += 10; }
        ));
    }
    g_pool = nullptr;
    EXPECT_EQ(0, nBack.load()) << "REQ: dtor drops the finished backFN and the queued one";
}

// ***********************************************************************************************
TEST_F(ThPoolBackTest, hugeCap_forcesDefault)
{
    MT_ThPoolBack pool(size_t(-1));
    EXPECT_EQ(MT_ThPoolBack{}.nMaxFly(), pool.nMaxFly())
        << "REQ: above default is forced to the default pool size";
}

}  // namespace
