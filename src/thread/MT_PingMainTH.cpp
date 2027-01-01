/**
 * Copyright 2023 Nokia. All rights reserved.
 * Copyright 2026 Shi-Zhong Chen
 * Licensed under the BSD 3 Clause license
 * SPDX-License-Identifier: BSD-3-Clause
 */
#include <atomic>

#include "MT_PingMainTH.hpp"
#include "UniLog.hpp"

namespace rlib
{
alignas(64) MT_Notifier mt_g_notifMainTH;

// ***********************************************************************************************
std::thread::id mt_getMainTH() noexcept
{
    static const auto s_mtMainTH = []
    {
        const auto id = std::this_thread::get_id();  // 1st caller is fixed as the logical main
        INF("(MainTH) 1st call, set current thread as the 1 & ONLY logical-main-thread=" << id);
        return id;
    }();
    return s_mtMainTH;
}

// ***********************************************************************************************
bool mt_reqMainTH(const char* aFn) noexcept
{
    if (mt_getMainTH() == std::this_thread::get_id())  // fast path: normal case
        return true;

    // EMG for rare: safe & min notification to usr
    EMG("(MainTH) !!! %s() must in main-thread", aFn ? aFn : "?");
    return false;
}
}  // namespace