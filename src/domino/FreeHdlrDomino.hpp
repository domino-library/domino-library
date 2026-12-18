/**
 * Copyright 2019 Nokia
 * Copyright 2026 Shi-Zhong Chen
 * Licensed under the BSD 3 Clause license
 * SPDX-License-Identifier: BSD-3-Clause
 */
// ***********************************************************************************************
// - what: auto rm hdlr after calling it
// - why:
//   . free mem (eg when huge hdlrs)
//   . save manual-del-hdlr code (MOST SWM hdlrs are not repeated hdlr)
//   * safer to reduce wrong call, etc. [MUST-HAVE!]
//
// - REQ:
//   * facilitate user so must be safe-simple (avoid complex/dangerous, manual can handle them)
//   . whenever hdlr on road, rm hdlr still can cancel it
//   * no gap between call-hdlr & rm-hdlr - safe as user's expectation
//
// - class safe: yes
//   . forbid change flag when hdlr available, avoid complex scenario eg hdlr on-road
// ***********************************************************************************************
#pragma once

#include "Domino.hpp"
#include "MsgSelf.hpp"

namespace rlib
{
// ***********************************************************************************************
template<class aDominoType>
class FreeHdlrDomino : public aDominoType
{
public:
    explicit FreeHdlrDomino(const LogName& aUniLogName = ULN_DEFAULT) : aDominoType(aUniLogName) {}

    Domino::Event repeatedHdlr(const Domino::EvName&, const bool isRepeated = true) noexcept;  // set false = simple rm
    [[nodiscard]] bool isRepeatHdlr(Domino::Event) const noexcept;

protected:
    MsgCB bindHdlr_(const SharedMsgCB& aValidHdlr, Domino::Event aValidEv) override;

    void rmEv_(Domino::Event aValidEv) noexcept override;

    static void cb_hdlr_(FreeHdlrDomino*, Domino::Event, const WeakMsgCB&) noexcept;
private:
    // - bitmap & dyn expand, [event]=t/f
    // - don't know if repeated hdlrs are much less than non-repeated, so bitmap is simpler than set<Event>
    std::vector<bool> isRepeatHdlr_;
public:
    using aDominoType::oneLog;
};

// ***********************************************************************************************
// - static, & aSelfDom than "this": avoid deref invalid "this" at very beginning of cb_hdlr_()
// - member fn: FreeHdlrDomino* is a template
template<class aDominoType>
void FreeHdlrDomino<aDominoType>::cb_hdlr_(FreeHdlrDomino* aSelfDom, Domino::Event aValidEv, const WeakMsgCB& aWeakHdlr) noexcept
{
    auto hdlr = aWeakHdlr.lock();
    if (! hdlr)
        return;  // cb already dropped: the dom is gone, or this hdlr was removed
    // cb still owned by the dom, so aSelfDom is alive
    aSelfDom->rmOneHdlrOK_(aValidEv, hdlr);  // need at least HdlrDomino.rmOneHdlrOK_()
    try { (*hdlr.get())(); }  // setHdlr() forbid cb==null
    catch(...) {
        EMG("(FreeHdlrDomino) hdlr() except=%s, ev=%zu", mt_exceptInfo(), aValidEv);
    }
}

// ***********************************************************************************************
template<class aDominoType>
bool FreeHdlrDomino<aDominoType>::isRepeatHdlr(Domino::Event aEv) const noexcept
{
    return aEv < isRepeatHdlr_.size()
        ? isRepeatHdlr_[aEv]
        : false;
}

// ***********************************************************************************************
template<class aDominoType>
Domino::Event FreeHdlrDomino<aDominoType>::repeatedHdlr(const Domino::EvName& aEvName, const bool isRepeated) noexcept
{
    // validate
    if (this->nHdlr(aEvName) > 0)  // need at least HdlrDomino.nHdlr()
    {
        ERR("(FreeHdlrDom) FAILED since exist hdlr(s) in en=" << aEvName << ", avoid complex/misleading result");
        return Domino::D_EVENT_FAILED_RET;
    }

    // set flag
    auto&& newEv = this->newEvent(aEvName);
    if (newEv >= isRepeatHdlr_.size())
        isRepeatHdlr_.resize(newEv + 1);
    isRepeatHdlr_[newEv] = isRepeated;
    return newEv;
}

// ***********************************************************************************************
template<typename aDominoType>
void FreeHdlrDomino<aDominoType>::rmEv_(Domino::Event aValidEv) noexcept
{
    if (aValidEv < isRepeatHdlr_.size())
        isRepeatHdlr_[aValidEv] = false;

    aDominoType::rmEv_(aValidEv);
}

// ***********************************************************************************************
template<class aDominoType>
MsgCB FreeHdlrDomino<aDominoType>::bindHdlr_(const SharedMsgCB& aValidHdlr, Domino::Event aValidEv)
{
    if (isRepeatHdlr(aValidEv))
        return aDominoType::bindHdlr_(aValidHdlr, aValidEv);
    return [self = this, aValidEv, weakHdlr = WeakMsgCB(aValidHdlr)]() noexcept {
        cb_hdlr_(self, aValidEv, weakHdlr);
    };
}

}  // namespace
// ***********************************************************************************************
// YYYY-MM-DD  Who       v)Modification Description
// ..........  .........   ......................................................................
// 2019-09-06  CSZ       1)Create
// 2020-12-30  CSZ       2)rm on-road hdlr
//                       - clean ut
// 2021-04-01  CSZ       - coding req
// 2022-03-26  CSZ       - ut's PARA_DOM include self class & ALL its base class(es)
// 2022-03-27  CSZ       - if ut case can test base class, never specify derive
// 2022-08-18  CSZ       - replace CppLog by UniLog
// 2022-12-04  CSZ       - simple & natural
// 2025-02-13  CSZ       - support both SafePtr & shared_ptr
// 2025-04-05  CSZ       3)tolerate exception
// 2026-10-02  CSZ       - cb_hdlr_: enhance safety
// 2026-10-16  CSZ       - EMG in rare err
// 2026-11-24  CSZ       - call through callHdlr_() so StrandDom sees this hdlr
// 2026-12-13  CSZ       - bindHdlr_() so a posted msg can carry the strand from post time
// 2026-12-18  CSZ       - call the hdlr directly; callHdlr_() is gone
// 2026-12-18  CSZ       - bindHdlr_() chooses the callback; posting stays in HdlrDomino
// ***********************************************************************************************
