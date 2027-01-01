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
//       . overload can be external (cpu/mem/network/disk/..), internal (thread/strand/..), or mixed
//     . usr can end/abort an accepted strand
//     * on MT_ThreadBack/time-cost only: real painpoint, most & common
//     * max all SW qualities eg: refactorable, extensible, maintainable, readable, low coupling & high cohesion
//   . usr cost:
//     . 0-cost-overhead:
//       . aBackType always accepts, leaving all limits/overloads to LimitThreadBack
//     . min impl
//     . max perf
//     . min mem
//   * usr duty:
//     . serialize some tasks in 1 strand if needed, so LimitThreadBack can focus on limit
//     . must not reenter (eg via CB/EntryFN/BackFN/..; avoid by MsgSelf/simplify/focus/..)
//   * max usr-value/usr-cost
//
// - how:
//   . eg: LimitThreadBack<MT_ThPoolBack> / LimitThreadBack<MT_AsyncBack>
//     . LimitThreadBack focuses on limit, MT_ThPoolBack/MT_AsyncBack focus on unlimit
//   . main thread only
//   . class Strand: lifetime
//   . if can tolerate failed strand, larger aMaxFly -> more resrc efficiency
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
    // - aMaxFly: fly cap, also aBackType's nMaxFly. 0 or above aBackType default -> that default
    //   . at most aMaxFly normal strands. A full cap also rejects a new service
    // - aMaxBuf: queued tasks. 0 or > MAX_BUF -> MAX_BUF
    //   . suggest aMaxFly * avg-task-per-strand: less waste with more strands
    LimitThreadBack();
    explicit LimitThreadBack(size_t aMaxFly, size_t aMaxBuf = MAX_BUF);
    ~LimitThreadBack() noexcept;

    [[nodiscard]] Strand tryStartStrand() noexcept;      // normal strand
    template<class aUsrEntryFN, class... aEntryArgPack>  // solo-task Strand
    [[nodiscard]] bool newTaskOK(aUsrEntryFN, UsrBackFN, aEntryArgPack&&...) noexcept;

    void outerOverload(bool aOn) noexcept { outerOverload_ = aOn; }
    [[nodiscard]] bool isOverload() const noexcept;

    using aBackType::nFut;                       // submitted, backFN not yet run
    using aBackType::nFly;                       // not finished yet; not from backFN
    using aBackType::nMaxFly;                    // fly cap, after aBackType clamp
    [[nodiscard]] size_t nBuf() const noexcept;  // buf tasks
    [[nodiscard]] size_t nMaxBuf() const noexcept { return maxBuf_; }

    [[nodiscard]] size_t hdlDoneFut(UniLog& = UniLog::defaultUniLog_) noexcept override;

    static constexpr size_t MAX_BUF = 10'000;  // default and upper bound

private:
    // -------------------------------------------------------------------------------------------
    [[nodiscard]] bool bufFull_() const noexcept override;
    void fillFromBuf_() noexcept;  // buf -> fly whenever possible
    void newTask_(Strand&, MT_SafeThEntryFN, UsrBackFN) noexcept override;
    void rmStrand_() noexcept override { --nStrand_; }

    // -------------------------------------------------------------------------------------------
    mutable std::list<WPtr<Strand::Task>> buf_{};  // FIFO task buf; WPtr so auto-invalid when Strand over
    const size_t maxBuf_;

    size_t nStrand_ = 0;
    const size_t maxFly_;
    bool outerOverload_ = false;

    // ~() clears shared host_ to invalidate all Strands
    SPtr<Strand::HostLink> hostLink_ = make_ptr<Strand::HostLink>(Strand::HostLink{this});
};

// ***********************************************************************************************
template<class aBackType>
LimitThreadBack<aBackType>::LimitThreadBack()
    : aBackType()
    , maxBuf_(MAX_BUF)
    , maxFly_(aBackType::nMaxFly())
{}

// ***********************************************************************************************
template<class aBackType>
LimitThreadBack<aBackType>::LimitThreadBack(size_t aMaxFly, size_t aMaxBuf)
    : aBackType(aMaxFly)  // aBackType maps 0 or above its default to that default
    , maxBuf_(aMaxBuf == 0 || aMaxBuf > MAX_BUF ? MAX_BUF : aMaxBuf)
    , maxFly_(aBackType::nMaxFly())
{
    if (aMaxBuf == 0 || aMaxBuf > MAX_BUF)
        WRN("(LimitThreadBack) aMaxBuf=" << aMaxBuf << " invalid, force to " << MAX_BUF);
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
    if (this->nFut() + buf_.size() < maxFly_ + maxBuf_)  // quick check
        return false;
    return this->nFut() + nBuf() >= maxFly_ + maxBuf_;   // slow check: nBuf() garbage collect
}

// ***********************************************************************************************
template<class aBackType>
void LimitThreadBack<aBackType>::fillFromBuf_() noexcept
{
    while (!buf_.empty() && this->nFly() < maxFly_) {  // buf -> fly; nFly later since mutex
        auto task = buf_.front().lock();
        buf_.pop_front();
        if (!task)  continue;  // rm invalid tasks (eg Strand over)
        aBackType::newTask_(std::move(task->mt_entryFN_), std::move(task->backFN_), UniLog::defaultUniLog_);
    }
}

// ***********************************************************************************************
template<class aBackType>
size_t LimitThreadBack<aBackType>::hdlDoneFut(UniLog& oneLog) noexcept
{
    fillFromBuf_();  // opt: do not wait for backFN
    const size_t n = aBackType::hdlDoneFut(oneLog);
    // no need fillFromBuf_() here: main thread task is not time-cost
    return n;
}

// ***********************************************************************************************
template<class aBackType>
bool LimitThreadBack<aBackType>::isOverload() const noexcept
{
    return outerOverload_
        || nStrand_ >= maxFly_       // inner strand overload
        || this->nFut() >= maxFly_;  // inner task overload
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
void LimitThreadBack<aBackType>::newTask_(Strand& aStrand, MT_SafeThEntryFN aEntry, UsrBackFN aBack) noexcept
{
    fillFromBuf_();  // opt only

    if (buf_.empty() && this->nFly() < maxFly_) {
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
template<class aUsrEntryFN, class... aEntryArgPack>
bool LimitThreadBack<aBackType>::newTaskOK(aUsrEntryFN aEntryFN, UsrBackFN aBackFN,
    aEntryArgPack&&... aEntryArg) noexcept
{
    return tryStartStrand().newTaskOK(std::move(aEntryFN), std::move(aBackFN),
        std::forward<aEntryArgPack>(aEntryArg)...);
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
// ***********************************************************************************************
