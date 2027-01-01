/**
 * Copyright 2022 Nokia
 * Copyright 2026 Shi-Zhong Chen
 * Licensed under the BSD 3 Clause license
 * SPDX-License-Identifier: BSD-3-Clause
 */
// ***********************************************************************************************
// - why: simplify multi UT cases' init
// ***********************************************************************************************
#pragma once

#include <gtest/gtest.h>

#include "UtSoak.hpp"

#include "ObjAnywhere.hpp"
#include "AsyncBack.hpp"
#include "LimitThreadBack.hpp"
#include "DataDomino.hpp"
#include "WbasicDatDom.hpp"
#include "HdlrDomino.hpp"
#include "MultiHdlrDomino.hpp"
#include "PriDomino.hpp"
#include "FreeHdlrDomino.hpp"
#include "RmEvDom.hpp"
#include "ThPoolBack.hpp"

// ***********************************************************************************************
// UT req: combined domino shall pass all UT
#define PARA_DOM (ObjAnywhere::getObj<TypeParam>().get())

using namespace testing;

namespace rlib
{
using MinHdlrDom  =                 HdlrDomino<Domino>;
using MinMhdlrDom = MultiHdlrDomino<MinHdlrDom>;
using MinPriDom   =       PriDomino<MinHdlrDom>;
using MinFreeDom  =  FreeHdlrDomino<MinHdlrDom>;

using MinDatDom =                                                              DataDomino<Domino>;
using MinWbasicDatDom =                                           WbasicDatDom<MinDatDom>;
using MaxNofreeDom = RmEvDom<PriDomino<MultiHdlrDomino<HdlrDomino<MinWbasicDatDom>>>>;  // diff order

using MinRmEvDom =                                                                         RmEvDom<Domino>;
using MaxDom = WbasicDatDom<MultiHdlrDomino<DataDomino<FreeHdlrDomino<PriDomino<HdlrDomino<MinRmEvDom>>>>>>;

// ***********************************************************************************************
template<class aT, class = void>
struct CanRmEV : std::false_type {};
template<class aT>
struct CanRmEV<aT, std::void_t<decltype(std::declval<aT>().rmEvOK(std::declval<const Domino::EvName&>()))>>
    : std::true_type {};

// ***********************************************************************************************
template<class aT, class = void>
struct CanRmAllHdlr : std::false_type {};
template<class aT>
struct CanRmAllHdlr<aT, std::void_t<decltype(std::declval<aT>().rmAllHdlr())>>
    : std::true_type {};

// Names this case created. Absent key = first run, drop the whole graph.
inline std::unordered_map<const TestInfo*, std::vector<Domino::EvName>> s_caseEv_;
inline const Domino* s_noteDom_ = nullptr;
inline std::vector<Domino::EvName>* s_noteNames_ = nullptr;

inline void noteNewEv_forUt(const Domino& dom, const Domino::EvName& name) noexcept
{
    if (&dom == s_noteDom_)
        s_noteNames_->push_back(name);
}

// ***********************************************************************************************
// - simulate real world: init all objs via ObjAnywhere
// - all cases then use these objs
struct UtInitObjAnywhere : public UniLog, public Test
{
    UtInitObjAnywhere() : UniLog(UnitTest::GetInstance()->current_test_info()->name())
    {
        if (!ObjAnywhere::isInit())
        {
            mt_getMainTH();  // before any pool: this gtest thread is the one workers ping
            ObjAnywhere::init(*this);  // 1 ObjAnywhere in soak process since static

            EXPECT_TRUE(ObjAnywhere::emplaceObjOK(make_ptr<MsgSelf>(uniLogName()), *this))
                << "REQ: init MsgSelf";

            EXPECT_TRUE(ObjAnywhere::emplaceObjOK(make_ptr<Domino>         (uniLogName()), *this))
                << "REQ: init Domino";
            EXPECT_TRUE(ObjAnywhere::emplaceObjOK(make_ptr<MinDatDom>      (uniLogName()), *this))
                << "REQ: init MinDatDom";
            EXPECT_TRUE(ObjAnywhere::emplaceObjOK(make_ptr<MinWbasicDatDom>(uniLogName()), *this))
                << "REQ: init MinWbasicDatDom";
            EXPECT_TRUE(ObjAnywhere::emplaceObjOK(make_ptr<MinHdlrDom>     (uniLogName()), *this))
                << "REQ: init MinHdlrDom";
            EXPECT_TRUE(ObjAnywhere::emplaceObjOK(make_ptr<MinMhdlrDom>    (uniLogName()), *this))
                << "REQ: init MinMhdlrDom";
            EXPECT_TRUE(ObjAnywhere::emplaceObjOK(make_ptr<MinPriDom>      (uniLogName()), *this))
                << "REQ: init MinPriDom";
            EXPECT_TRUE(ObjAnywhere::emplaceObjOK(make_ptr<MinFreeDom>     (uniLogName()), *this))
                << "REQ: init MinFreeDom";
            EXPECT_TRUE(ObjAnywhere::emplaceObjOK(make_ptr<MinRmEvDom>     (uniLogName()), *this))
                << "REQ: init MinRmEvDom";

            EXPECT_TRUE(ObjAnywhere::emplaceObjOK(make_ptr<MaxDom>         (uniLogName()), *this))
                << "REQ: init MaxDom";
            EXPECT_TRUE(ObjAnywhere::emplaceObjOK(make_ptr<MaxNofreeDom>   (uniLogName()), *this))
                << "REQ: init MaxNofreeDom";

            EXPECT_TRUE(ObjAnywhere::newObjOK<MT_AsyncBack >()) << "REQ: init MT_AsyncBack";
            EXPECT_TRUE(ObjAnywhere::newObjOK<MT_ThPoolBack>()) << "REQ: init MT_ThPoolBack";
            EXPECT_TRUE(ObjAnywhere::newObjOK<LimitThreadBack<MT_ThPoolBack>>()) << "REQ: init LimitThreadBack<MT_ThPoolBack>";
            EXPECT_TRUE(ObjAnywhere::newObjOK<LimitThreadBack<MT_AsyncBack>>()) << "REQ: init LimitThreadBack<MT_AsyncBack>";
        }

        // - example how main() callback MsgSelf to handle all msgs
        // - this lambda hides all impl details but a common interface = function<void()>
        pongMsgSelf_ = [ms = getMsgSelf()]{ ms->handleAllMsg(); };
    }
    virtual void dumpIfFail()
    {
        if (!HasFailure()) return;
        std::cerr << "nMsg=" << (getMsgSelf() ? getMsgSelf()->nMsg() : 0) << '\n';
    }
    virtual void cleanup_() {}
    void TearDown() override
    {
        dumpIfFail();
        if (isSoak() && HasFailure()) soakReplayAndAbort();  // body fail; graph still intact
        cleanup_();  // before drain MsgSelf, so rm-ed hdlr/dom won't fire
        // rm CB still in queue, may impact low-pri (1/ping-pong)
        if (getMsgSelf())
            while (getMsgSelf()->nMsg()) getMsgSelf()->handleAllMsg();  // low-pri: 1 msg per handleAllMsg
        dumpIfFail();
        if (isSoak() && HasFailure()) soakReplayAndAbort();
    }
    ~UtInitObjAnywhere()
    {
        GTEST_LOG_FAIL
        finishUniLogAfterCase(HasFailure());  // gmock Times is in derived dtor, before this
    }

    // -------------------------------------------------------------------------------------------
    MsgCB pongMsgSelf_;
};

// ***********************************************************************************************
// Soak keeps one dom per type. First run of a case has no record, so drop every event;
// later runs drop only the names this case created.
template<class aDom>
void soakReuseDom_forUt(aDom& aDom_)
{
    if constexpr (CanRmEV<aDom>::value)
    {
        const auto [rec, firstRun] = s_caseEv_.try_emplace(UnitTest::GetInstance()->current_test_info());
        if (firstRun)
        {
            for (auto&& en : aDom_.evNames())
                EXPECT_TRUE(aDom_.rmEvOK(en));
        }
        else
        {
            for (auto&& en : rec->second)
                (void)aDom_.rmEvOK(en);
            rec->second.clear();  // keep capacity
        }
        EXPECT_EQ(0u, getMsgSelf()->nMsg()) << "REQ: no msg left to avoid CB invalid *this";
        s_noteDom_ = &aDom_;
        s_noteNames_ = &rec->second;
        Domino::newEvHook_forUt = noteNewEv_forUt;
    }
}

// Drop handlers that close over the dying fixture. Events stay for the next run.
template<class aDom>
void soakReleaseDom_forUt(aDom& aDom_)
{
    Domino::newEvHook_forUt = nullptr;
    if constexpr (CanRmAllHdlr<aDom>::value)
        aDom_.rmAllHdlr();
}

// ***********************************************************************************************
// - gtest req template for dom cases (TYPED_TEST_)
template<class TypeParam>
struct UtParaDom : public UtInitObjAnywhere
{
    void dumpIfFail() override
    {
        if (!HasFailure()) return;
        if (PARA_DOM)
            for (auto&& en : PARA_DOM->evNames())
                std::cerr << en << '=' << PARA_DOM->state(en)
                    << " why=" << PARA_DOM->whyFalse(PARA_DOM->getEventBy(en)) << '\n';
        UtInitObjAnywhere::dumpIfFail();
    }
    void SetUp() override
    {
        if constexpr (CanRmEV<TypeParam>::value)
            soakReuseDom_forUt(*PARA_DOM);
    }
    void cleanup_() override
    {
        if constexpr (CanRmEV<TypeParam>::value)
            soakReleaseDom_forUt(*PARA_DOM);
        else
        {
            EXPECT_TRUE(ObjAnywhere::emplaceObjOK<TypeParam>(nullptr, *this));
            EXPECT_TRUE(ObjAnywhere::newObjOK<TypeParam>(uniLogName()));
        }
    }
};

}  // namespace
