/**
 * Copyright 2022 Nokia
 * Copyright 2026 Shi-Zhong Chen
 * Licensed under the BSD 3 Clause license
 * SPDX-License-Identifier: BSD-3-Clause
 */
#define  THREAD_BACK_TYPE  MT_AsyncBack
#define  THREAD_BACK_TEST  AsyncBackTest
#include "ThreadBackTest.hpp"
#undef   THREAD_BACK_TYPE
#undef   THREAD_BACK_TEST

namespace rlib
{
namespace {
std::atomic<bool> g_canEnd{false};      // worker may poll; a pointer arg is not an entry arg
}

// MT_ThPoolBack has no ready-count: a completion is either on the done list or not.
// This race exists only on the future path (count +1 before future::ready).
TEST_F(AsyncBackTest, bugFix_nDoneFut_before_futureReady)
{
    g_canEnd = false;
    EXPECT_TRUE(threadBack_.newTaskOK(
        []() -> SafePtrOver<void>
        {
            while (not g_canEnd)
                std::this_thread::yield();
            return make_over<bool>(true);
        },
        [](SafePtr<void>) {}
    )) << "REQ: newTaskOK";

    threadBack_.nDoneFut_forUt()++;  // force +1 before future ready
    EXPECT_EQ(0u, threadBack_.hdlDoneFut()) << "REQ: no crash, nothing ready";

    g_canEnd = true;
    threadBack_.waitAllFut_forUt();
    EXPECT_EQ(2u, threadBack_.nDoneFut_forUt().load()) << "REQ: +1 visible once future ready";
    EXPECT_EQ(1u, threadBack_.hdlDoneFut());
    threadBack_.nDoneFut_forUt()--;  // undo the forced +1; leave the real count at 0
    EXPECT_EQ(0u, threadBack_.nDoneFut_forUt().load());
}

TEST_F(AsyncBackTest, hugeCap_forcesDefault)
{
    MT_AsyncBack back(size_t(-1));
    EXPECT_EQ(MT_AsyncBack{}.nMaxFly(), back.nMaxFly())
        << "REQ: above default is forced to the default reserve";
}

}  // namespace
