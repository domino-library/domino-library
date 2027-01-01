/**
 * Copyright 2024 Nokia
 * Copyright 2026 Shi-Zhong Chen
 * Licensed under the BSD 3 Clause license
 * SPDX-License-Identifier: BSD-3-Clause
 */
// ***********************************************************************************************
// - MT_/mt_ prefix: remind the reader to be careful with multi-thread
//   . cross-thread class: MT_ prefix
//   . cross-thread variable: mt_ prefix, except:
//     . mutex: obvious
//     . local / by-value param
//   . function: main-thread only = no prefix; otherwise mt_
//     . ctor / dtor / operator: no prefix
//   . filename: no MT_ (no need)
// ***********************************************************************************************
// - Why this class:
//   * common interface so can replace diff solutions eg MT_AsyncBack or MT_ThPoolBack
//   . common here, special in MT_AsyncBack or MT_ThPoolBack
//
// - Scenario (MT_ThPoolBack + MT_AsyncBack cover 92%):
//   | Scenario          | Prob | Best            | Also OK         |
//   |-------------------|------|-----------------|-----------------|
//   | General server    | 35%  | MT_ThPoolBack** | bounded-Q       |
//   | IO-bound          | 25%  | MT_ThPoolBack** | MT_AsyncBack*   |
//   | Low-freq backend  | 20%  | MT_AsyncBack*   | MT_ThPoolBack** |
//   | CPU-bound         | 10%  | work-steal      | MT_ThPoolBack** |
//   | Low-latency       |  5%  | NUMA-affin      | lock-free       |
//   | Ultra-throughput  |  3%  | lock-free       | work-steal      |
//   | Embedded          |  2%  | MT_ThPoolBack** | bounded-Q       |
//   |-------------------|------|-----------------|-----------------|
//
// - Score:
//   | Sum | Method              | Correct | ImpCost | ClkImm | Ctrl | Fair | Thrupt | Latency | Resource |
//   |     | (weight)            | 25%     | 20%     | 15%    | 10%  | 10%  | 8%     | 7%      | 5%       |
//   |-----|---------------------|---------|---------|--------|------|------|--------|---------|----------|
//   | 89  | sema(glibc2.30+)    | 92      | 90      | 90     | 84   | 100  | 85     | 82      | 80       |
//   | 87  | MT_ThPoolBack**(cv) | 90      | 84      | 88     | 86   | 100  | 80     | 76      | 74       |
//   | 82  | sema(<2.30)         | 92      | 90      | 40     | 84   | 100  | 85     | 82      | 80       |
//   | 80  | bounded-Q           | 86      | 74      | 85     | 88   | 76   | 72     | 70      | 82       |
//   | 75  | dynamic-pool        | 78      | 68      | 84     | 80   | 68   | 75     | 71      | 66       |
//   | 75  | priority-queue      | 79      | 64      | 84     | 92   | 62   | 70     | 72      | 70       |
//   | 74  | work-steal          | 74      | 60      | 84     | 62   | 100  | 80     | 66      | 72       |
//   | 74  | MT_AsyncBack*       | 76      | 72      | 86     | 70   | 80   | 60     | 68      | 58       |
//   | 63  | lock-free           | 62      | 38      | 90     | 42   | 54   | 83     | 82      | 88       |
// ***********************************************************************************************
#pragma once

#include <functional>
#include <type_traits>
#include <utility>

#include "MT_PingMainTH.hpp"
#include "MT_SafeThEntryFN.hpp"
#include "UniLog.hpp"

namespace rlib
{
// ***********************************************************************************************
using UsrBackFN = std::function<void(SafePtr<void>)>;  // main thread. nullptr means failure.

// nullptr: submission or execution failed. May run before newTaskOK() returns.
// viaMsgSelf() defers the user's code. An empty aBackFN is not called.
inline void failBack_(UsrBackFN& aBackFN) noexcept
{
    try { aBackFN(SafePtr<void>{}); }
    catch (...) { ERR("(MT_ThreadBack) backFN except=" << mt_exceptInfo()); }
}

// ***********************************************************************************************
class MT_ThreadBack
{
public:
    // min for safety:
    // - discard backFN(): avoid longer & more complex scenario
    // - wait workers FOREVER: safe (& no choice)
    // - Call from the logical main. A worker must not see this object.
    MT_ThreadBack() noexcept = default;
    virtual ~MT_ThreadBack() noexcept = default;
    // forbid:
    MT_ThreadBack(const MT_ThreadBack&) = delete;
    MT_ThreadBack& operator=(const MT_ThreadBack&) = delete;
    MT_ThreadBack(MT_ThreadBack&&) = delete;
    MT_ThreadBack& operator=(MT_ThreadBack&&) = delete;

    // - aUsrEntryFN: like std::thread(aFN, aArgPack...). A null return means failure.
    // - UsrBackFN: invoked on the main thread
    // - false: not taken; no callback; entry arguments untouched. Empty aBackFN.
    // - true: entry construction started, so aBackFN owns the result
    //   . nullptr means failure. Cancellation or shutdown may discard the callback.
    template<class aUsrEntryFN, class... aEntryArgPack>
    [[nodiscard]] bool newTaskOK(aUsrEntryFN, UsrBackFN, aEntryArgPack&&...) noexcept;

    // @brief: Processes completed tasks and invokes their callbacks on the main thread.
    // @param UniLog: The logger to use for this operation.
    // @return: The number of completed tasks processed.
    [[nodiscard]] virtual size_t hdlDoneFut(UniLog& = UniLog::defaultUniLog_) noexcept = 0;

    [[nodiscard]] virtual size_t nFut() const noexcept = 0;

protected:
    // -------------------------------------------------------------------------------------------
    // PRE: valid entry and aBackFN. Takes ownership of both.
    // A launch failure calls aBackFN(nullptr).
    virtual void newTask_(MT_SafeThEntryFN, UsrBackFN, UniLog& = UniLog::defaultUniLog_) noexcept = 0;
};

// ***********************************************************************************************
template<class aUsrEntryFN, class... aEntryArgPack>
bool MT_ThreadBack::newTaskOK(aUsrEntryFN aFN, UsrBackFN aBackFN, aEntryArgPack&&... aArgPack) noexcept
{
    static_assert(is_entry_fn<aUsrEntryFN>::value, "(MT_ThreadBack) MT task must be capture-less");
    if (!aBackFN)
    {
        ERR("(MT_ThreadBack) aBackFN=null doesn't make sense!!! Why not async() directly?");
        return false;
    }
    MT_SafeThEntryFN entry(aFN, std::forward<aEntryArgPack>(aArgPack)...);
    if (!entry) {
        failBack_(aBackFN);
        return true;
    }
    newTask_(std::move(entry), std::move(aBackFN), UniLog::defaultUniLog_);
    return true;
}

}  // namespace
// ***********************************************************************************************
// YYYY-MM-DD  Who       v)Modification Description
// ..........  .........   .......................................................................
// 2024-07-09  CSZ       1)create
// 2024-08-05  CSZ       - mt_nDoneFut_ to improve iteration of fut_backFN_S_
//                       - MT_TaskEntryFN ret SafePtr<void> instead of bool
// 2025-03-21  CSZ       2)enable exception: tolerate except is safer; can't recover except->terminate
// 2026-10-13  CSZ       - enhance & unify dtor
// 2026-10-14  CSZ       3)refactor since professional MT_ThPoolBack
// 2026-10-19  CSZ       - delete copy/move (polymorphic base)
// 2026-11-05  CSZ       4)enhance entry-fn safety
// 2026-11-13  CSZ       - backFN takes SafePtr: thread already crossed
// 2026-11-23  CSZ       5)focus on unlimited resource; mv limited to LimitThreadBack
// ***********************************************************************************************
// - why SafePtrOver
//   . entry args and the entry return stay SafePtrOver: one owner across the thread
//   . backFN is already on the main thread: SafePtr<void>(std::move(over))
