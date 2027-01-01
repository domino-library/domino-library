/**
 * Copyright 2026 Shi-Zhong Chen
 * Licensed under the PolyForm Small Business License 1.0.0
 * SPDX-License-Identifier: PolyForm-Small-Business-1.0.0
 * https://polyformproject.org/licenses/small-business/1.0.0
 * Required Notice: Copyright 2026 Shi-Zhong Chen
 */
// ***********************************************************************************************
// - why/req/value: manage LimitThreadBack's strand instead of ID
//   . create: start a new strand
//   . destroy: end the strand (RAII), including on an exception
//   . move: lifetime can exceed function scope
//   . newTaskOK: submit a new task to the strand
// ***********************************************************************************************
#pragma once

#include <list>
#include <utility>

#include "MT_SafeThEntryFN.hpp"
#include "ThreadBack.hpp"
#include "UniPtr.hpp"

namespace rlib
{
template<class> class LimitThreadBack;

// ***********************************************************************************************
class Strand
{
public:
    Strand() noexcept = default;  // REQ: start a strand
    ~Strand() { endStrand_(); }   // REQ: end the strand (RAII)

    // - false, before the entry is built: not taken, no callback, arguments stay
    //   . empty aBackFN, invalid strand, or a full buffer (that strand ends first)
    // - true, once entry construction starts: aBackFN owns the result
    //   . nullptr means failure. Cancel or shutdown may drop the callback
    template<class aUsrEntryFN, class... aEntryArgPack>
    [[nodiscard]] bool newTaskOK(aUsrEntryFN, UsrBackFN, aEntryArgPack&&...) noexcept;

    // -------------------------------------------------------------------------------------------
    [[nodiscard]] bool invalid() const noexcept { return !hostLink_ || !hostLink_->host_; }

    // mv: lifetime can exceed function scope
    Strand(Strand&&) noexcept = default;
    Strand& operator=(Strand&&) noexcept;

    // forbid cp:
    Strand(const Strand&) = delete;
    Strand& operator=(const Strand&) = delete;

private:
    void endStrand_() noexcept;
    void rmTakenTasks_() noexcept;

    struct Task
    {
        Task(MT_SafeThEntryFN aEntry, UsrBackFN aBack) noexcept
            : mt_entryFN_(std::move(aEntry)), backFN_(std::move(aBack)) {}

        MT_SafeThEntryFN mt_entryFN_;
        UsrBackFN        backFN_;
    };

    template<class> friend class LimitThreadBack;
    class  Host;  // base of LimitThreadBack, avoid template broadcast outside the limiter
    struct HostLink { Host* host_ = nullptr; };

    // -------------------------------------------------------------------------------------------
    std::list<SPtr<Task>> tasks_{};
    SPtr<HostLink>        hostLink_{};
};

// ***********************************************************************************************
class Strand::Host
{
public:  // let Strand access
    virtual bool bufFull_() const noexcept = 0;
    virtual void newTask_(Strand&, MT_SafeThEntryFN, UsrBackFN) noexcept = 0;
    virtual void rmStrand_() noexcept = 0;

protected:  // avoid outside delete Host
    ~Host() = default;  // no need virtual (not public base)
};

// ***********************************************************************************************
template<class aUsrEntryFN, class... aEntryArgPack>
bool Strand::newTaskOK(aUsrEntryFN aEntryFN, UsrBackFN aBackFN, aEntryArgPack&&... aEntryArg) noexcept
{
    static_assert(is_entry_fn<aUsrEntryFN>::value, "(Strand) MT task must be capture-less");
    if (!aBackFN) {
        ERR("(Strand) aBackFN=null doesn't make sense!!! Why not async() directly?");
        return false;
    }
    // Before the entry is built: refusal leaves the caller's arguments and does not call back.
    if (invalid())
        return false;
    rmTakenTasks_();  // garbage collection
    auto* host = hostLink_->host_;
    if (host->bufFull_()) {
        ERR("(Strand) buffer full, fail this strand with nTask=" << tasks_.size());
        endStrand_();
        return false;
    }
    MT_SafeThEntryFN entry(aEntryFN, std::forward<aEntryArgPack>(aEntryArg)...);
    if (!entry) {
        ERR("(Strand) entry=null doesn't make sense!!!");
        failBack_(aBackFN);  // unify: usr viaMsgSelf(aBackFN) to avoid reentry
        return true;
    }

    host->newTask_(*this, std::move(entry), std::move(aBackFN));
    return true;
}

}  // namespace
// ***********************************************************************************************
// YYYY-MM-DD  Who       v)Modification Description
// ..........  .........   .......................................................................
// 2026-12-13  CSZ       1)create
// ***********************************************************************************************
