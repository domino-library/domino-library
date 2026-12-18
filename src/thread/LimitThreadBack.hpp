/**
 * Copyright 2026 Shi-Zhong Chen
 * Licensed under the PolyForm Small Business License 1.0.0
 * SPDX-License-Identifier: PolyForm-Small-Business-1.0.0
 * https://polyformproject.org/licenses/small-business/1.0.0
 * Required Notice: Copyright 2026 Shi-Zhong Chen
 */
// ***********************************************************************************************
// - why/req:
//   . usr value:
//     * when overloaded, reject a new service so accepted ones can finish
//       . a service is a Strand; newTaskOK() is a Strand of one task
//       . keep handling or buffering accepted strands' tasks (FIFO); reject new and failed strands'
//       . if buffer full (rare): fail the coming task's strand (simple)
//       . overload can be external (cpu/mem/network/disk/..), internal (thread/..), or both
//     . usr can end/abort an accepted strand
//     * on ThreadBack/time-cost only: real painpoint, most & common
//   . usr cost:
//     . 0-cost-overhead:
//       . aBackType always accepts, leaving all limits/overloads to LimitThreadBack
//     . min impl
//     . max perf
//     . min mem
//   * usr duty:
//     . must not reenter (eg via CB/EntryFN/BackFN/..; avoid by MsgSelf/simplify/focus/..)
//
// - how:
//   . eg: LimitThreadBack<ThPoolBack> / LimitThreadBack<AsyncBack>
//     . LimitThreadBack focuses on limit, ThPoolBack/AsyncBack focus on unlimit
//   . main thread only
//   . class Strand: lifetime
// ***********************************************************************************************
#pragma once

#include <cstddef>
#include <list>
#include <utility>

#include "Strand.hpp"
#include "ThreadBack.hpp"
#include "UniPtr.hpp"

namespace rlib
{
// ***********************************************************************************************
template<class aBackType>
class LimitThreadBack : private aBackType, private Strand::Host
{
public:
    // - aMaxInFlight: in-flight cap, also aBackType's size. 0 -> MAX_IN_FLIGHT
    //   . at most aMaxInFlight services. A full cap also rejects a new service
    // - aMaxBuf: queued tasks. 0 -> MAX_BUF
    //   . suggest aMaxInFlight * avg-task-per-strand: less waste with more strands
    explicit LimitThreadBack(size_t aMaxInFlight = MAX_IN_FLIGHT, size_t aMaxBuf = MAX_BUF);
    ~LimitThreadBack() noexcept;

    [[nodiscard]] Strand tryStartStrand() noexcept;      // normal strand
    template<class aUsrEntryFN, class... aEntryArgPack>  // solo-task Strand
    [[nodiscard]] bool newTaskOK(aUsrEntryFN, UsrBackFN, aEntryArgPack&&...) noexcept;

    void outerOverload(bool aOn) noexcept { outerOverload_ = aOn; }
    [[nodiscard]] bool isOverload() const noexcept;

    using aBackType::nFut;                       // in-flight tasks
    [[nodiscard]] size_t nBuf() const noexcept;  // buf tasks

    [[nodiscard]] size_t hdlDoneFut(UniLog& = UniLog::defaultUniLog_) noexcept override;

    static constexpr size_t MAX_IN_FLIGHT = 100;  // same scale as ThPoolBack / AsyncBack defaults
    static constexpr size_t MAX_BUF = 10'000;

private:
    // -------------------------------------------------------------------------------------------
    [[nodiscard]] bool bufFull_() const noexcept override;
    void newTask_(Strand&, MT_SafeThEntryFN, UsrBackFN) noexcept override;
    void rmStrand_() noexcept override { --nStrand_; }

    // -------------------------------------------------------------------------------------------
    mutable std::list<WPtr<Strand::Task>> buf_{};  // FIFO task buf; WPtr so auto-invalid when Strand over
    const size_t maxBuf_;

    size_t nStrand_ = 0;
    const size_t maxInFlight_;
    bool outerOverload_ = false;

    // ~() clears shared host_ to invalidate all Strands
    SPtr<Strand::HostLink> hostLink_ = make_ptr<Strand::HostLink>(Strand::HostLink{this});
};

// ***********************************************************************************************
template<class aBackType>
LimitThreadBack<aBackType>::LimitThreadBack(size_t aMaxInFlight, size_t aMaxBuf)
    : aBackType(aMaxInFlight == 0 ? MAX_IN_FLIGHT : aMaxInFlight)
    , maxBuf_(aMaxBuf == 0 ? MAX_BUF : aMaxBuf)
    , maxInFlight_(aMaxInFlight == 0 ? MAX_IN_FLIGHT : aMaxInFlight)
{
    if (aMaxInFlight == 0)
        WRN("(LimitThreadBack) aMaxInFlight=0 is meaningless, force to " << MAX_IN_FLIGHT);
    if (aMaxBuf == 0)
        WRN("(LimitThreadBack) aMaxBuf=0 is meaningless, force to " << MAX_BUF);
}

// ***********************************************************************************************
template<class aBackType>
LimitThreadBack<aBackType>::~LimitThreadBack() noexcept
{
    if (nStrand_ > 0)
        WRN("(LimitThreadBack) discard nStrand=" << nStrand_);
    if (nBuf() > 0)
        WRN("(LimitThreadBack) discard nBuf=" << nBuf());

    if (hostLink_)
        hostLink_->host_ = nullptr;
}

// ***********************************************************************************************
template<class aBackType>
bool LimitThreadBack<aBackType>::bufFull_() const noexcept
{
    if (buf_.size() < maxBuf_)  // expired weaks only matter once the list looks full
        return false;
    return nBuf() >= maxBuf_;   // drop them, then decide
}

// ***********************************************************************************************
template<class aBackType>
size_t LimitThreadBack<aBackType>::hdlDoneFut(UniLog& oneLog) noexcept
{
    const size_t n = aBackType::hdlDoneFut(oneLog);
    // buf -> in-flight
    while (this->nFut() < maxInFlight_ && !buf_.empty()) {
        auto task = buf_.front().lock();
        buf_.pop_front();
        if (!task)
            continue;
        aBackType::newTask_(std::move(task->entryFN_), std::move(task->backFN_), UniLog::defaultUniLog_);
    }
    return n;
}

// ***********************************************************************************************
template<class aBackType>
bool LimitThreadBack<aBackType>::isOverload() const noexcept
{
    return outerOverload_
        || nStrand_ >= maxInFlight_       // inner strand overload
        || this->nFut() >= maxInFlight_;  // inner task overload
}

// ***********************************************************************************************
template<class aBackType>
size_t LimitThreadBack<aBackType>::nBuf() const noexcept
{
    buf_.remove_if([](const auto& task) { return task.expired(); });  // rm invalid tasks (eg Strand over)
    return buf_.size();
}

// ***********************************************************************************************
template<class aBackType>
template<class aUsrEntryFN, class... aEntryArgPack>
bool LimitThreadBack<aBackType>::newTaskOK(aUsrEntryFN aEntryFN, UsrBackFN aBackFN,
    aEntryArgPack&&... aEntryArg) noexcept
{
    return tryStartStrand().newTaskOK(std::move(aEntryFN), std::move(aBackFN),
        std::forward<aEntryArgPack>(aEntryArg)...);
}

// ***********************************************************************************************
template<class aBackType>
void LimitThreadBack<aBackType>::newTask_(Strand& aStrand, MT_SafeThEntryFN aEntry, UsrBackFN aBack) noexcept
{
    // A free slot runs now. Queued work exists only while every slot is taken, so FIFO holds.
    if (this->nFut() < maxInFlight_) {
        aBackType::newTask_(std::move(aEntry), std::move(aBack), UniLog::defaultUniLog_);
        return;
    }

    auto task = make_ptr<Strand::Task>(std::move(aEntry), std::move(aBack));
    if (!task) {
        failBack_(aBack);  // alloc failed before Task's constructor moved aBack
        return;
    }
    try {
        aStrand.tasks_.push_back(std::move(task));
    } catch (...) {  // GCOVR_EXCL_START bad_alloc only
        EMG("(LimitThreadBack) enqueue except=%s", mt_exceptInfo());
        if (task)
            failBack_(task->backFN_);
        return;
    }  // GCOVR_EXCL_STOP
    try {
        buf_.emplace_back(aStrand.tasks_.back());
    } catch (...) {  // GCOVR_EXCL_START bad_alloc only
        EMG("(LimitThreadBack) enqueue except=%s", mt_exceptInfo());
        auto back = std::move(aStrand.tasks_.back()->backFN_);
        aStrand.tasks_.pop_back();
        failBack_(back);
    }  // GCOVR_EXCL_STOP
}

// ***********************************************************************************************
template<class aBackType>
Strand LimitThreadBack<aBackType>::tryStartStrand() noexcept
{
    if (isOverload() || !hostLink_)
        return {};
    ++nStrand_;
    Strand out;
    out.hostLink_ = hostLink_;
    return out;
}

}  // namespace
// ***********************************************************************************************
// YYYY-MM-DD  Who       v)Modification Description
// ..........  .........   .......................................................................
// 2026-11-23  CSZ       1)create
// 2026-12-15  CSZ       - buf_ is a weak State per task; nBuf_ counts the live ones
// 2026-12-16  CSZ       - buf_ is a weak Task; a dead strand expires it, a full buffer scans
// 2026-12-16  CSZ       - task destructors must not reenter the limiter
// 2026-12-16  CSZ       - taken_ only retires a strand's own task; the FIFO keeps expired weaks
// 2026-12-16  CSZ       - canAccept_ reaps a full-looking queue; drain_ locks the front weak in place
// 2026-12-16  CSZ       - non-reentrant: no busy flag, no second overload check, hdlDoneFut drains
// 2026-12-16  CSZ       - one admission_(); overload ignores the queue, a full cap already covers it
// 2026-12-17  CSZ       - drain_ moves entryFN_; no taken_ flag
// 2026-12-17  CSZ       - aMaxBuf=0 is MAX_BUF; newTaskOK_() runs or queues
// 2026-12-17  CSZ       - newTaskOK() is a one-task Strand
// 2026-12-17  CSZ       - newTaskOK false only when aBackFN is empty; failure is backFN(nullptr)
// 2026-12-17  CSZ       - drain_ is fillSlots_: stop when every execution slot is taken
// 2026-12-17  CSZ       - fillSlots_ and dispatch_ are inlined; hdlDoneFut submits the buf
// ***********************************************************************************************
