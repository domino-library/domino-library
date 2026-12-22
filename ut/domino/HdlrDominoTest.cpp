/**
 * Copyright 2020 Nokia. All rights reserved.
 * Copyright 2026 Shi-Zhong Chen
 * Licensed under the BSD 3 Clause license
 * SPDX-License-Identifier: BSD-3-Clause
 */
// ***********************************************************************************************
#include <gmock/gmock.h>
#include <atomic>
#include <memory>
#include <set>
#include <stdexcept>
#include <type_traits>

#include "AsyncBack.hpp"
#include "HdlrDomino.hpp"
#include "LimitThreadBack.hpp"
#include "MT_PingMainTH.hpp"
#include "ThPoolBack.hpp"
#include "UtInitObjAnywhere.hpp"

using std::set;

namespace rlib
{
// ***********************************************************************************************
template<class aParaDom>
struct HdlrDominoTest : public UtParaDom<aParaDom>
{
    MOCK_METHOD(void, hdlr0, ());
    MOCK_METHOD(void, hdlr1, ());
    MOCK_METHOD(void, hdlr2, ());

    // -------------------------------------------------------------------------------------------
    MsgCB hdlr0_ = [this](){ this->hdlr0(); };
    MsgCB hdlr1_ = [this](){ this->hdlr1(); };
    MsgCB hdlr2_ = [this](){ this->hdlr2(); };

    set<Domino::Event> uniqueEVs_;
};
TYPED_TEST_SUITE_P(HdlrDominoTest);

// ***********************************************************************************************
template<class aParaDom> using NofreeHdlrDominoTest = HdlrDominoTest<aParaDom>;  // for no-free testcase
TYPED_TEST_SUITE_P(NofreeHdlrDominoTest);

#define ADD_AND_CALL
// ***********************************************************************************************
// add & call hdlr
// ***********************************************************************************************
TYPED_TEST_P(HdlrDominoTest, GOLD_add_and_call)
{
    PARA_DOM->setHdlr("event", this->hdlr0_);  // req: add hdlr
    EXPECT_CALL(*this, hdlr0());
    PARA_DOM->setState({{"event", true}});  // req: F->T trigger the call
    this->pongMsgSelf_();

    EXPECT_CALL(*this, hdlr1()).Times(0);  // REQ: T->T no call (only F->T is trigger)
    PARA_DOM->setState({{"event", true}});
    this->pongMsgSelf_();

    EXPECT_CALL(*this, hdlr1()).Times(0);  // REQ: T->F no call
    PARA_DOM->setState({{"event", false}});
    this->pongMsgSelf_();

    EXPECT_CALL(*this, hdlr1()).Times(0);  // REQ: F->F no call
    PARA_DOM->setState({{"event", false}});
    this->pongMsgSelf_();
}
TYPED_TEST_P(HdlrDominoTest, immediate_call)
{
    PARA_DOM->setState({{"event", true}});
    EXPECT_CALL(*this, hdlr0());
    PARA_DOM->setHdlr("event", this->hdlr0_);  // req: immediate call since already T from default (always=F)
    this->pongMsgSelf_();
}
TYPED_TEST_P(NofreeHdlrDominoTest, UC_reTrigger_reCall)
{
    PARA_DOM->setHdlr("event", this->hdlr0_);
    EXPECT_CALL(*this, hdlr0()).Times(2);
    PARA_DOM->setState({{"event", true}});  // 1st trigger
    PARA_DOM->setState({{"event", false}});
    PARA_DOM->setState({{"event", true}});  // 2nd trigger
    this->pongMsgSelf_();
}
TYPED_TEST_P(HdlrDominoTest, except_hdlr)
{
    int step = 0;
    PARA_DOM->setHdlr("event", [&step](){
        step = 1;
        throw std::runtime_error("hdlr except");
        step = 2;
    });
    PARA_DOM->setState({{"event", true}});
    this->pongMsgSelf_();
    EXPECT_EQ(1, step) << "REQ: HdlrDom shall tolerate except hdlr";
}

#define CHAIN
// ***********************************************************************************************
// chain satisfy -> hdlr
// ***********************************************************************************************
TYPED_TEST_P(HdlrDominoTest, GOLD_trigger_chain_call)
{
    PARA_DOM->setHdlr("event", this->hdlr0_);      // downstream
    PARA_DOM->setPrev("event", {{"prev", true}});  // upstream

    EXPECT_CALL(*this, hdlr0());  // REQ: upstream trigger downstream call
    PARA_DOM->setState({{"prev", true}});
    this->pongMsgSelf_();
}
TYPED_TEST_P(HdlrDominoTest, immediate_chain_call)
{
    PARA_DOM->setHdlr("event", this->hdlr0_);
    PARA_DOM->setState({{"prev", true}});
    EXPECT_CALL(*this, hdlr0());  // REQ: immediate call
    PARA_DOM->setPrev("event", {{"prev", true}});
    this->pongMsgSelf_();
}
TYPED_TEST_P(NofreeHdlrDominoTest, GOLD_trigger_chain_many_calls)
{
    PARA_DOM->setHdlr("e0", this->hdlr0_);
    PARA_DOM->setLinkedHdlr("e1", this->hdlr1_, "e0");
    PARA_DOM->setLinkedHdlr("e2", this->hdlr2_, "e1");

    EXPECT_CALL(*this, hdlr0());
    EXPECT_CALL(*this, hdlr1());
    EXPECT_CALL(*this, hdlr2());
    PARA_DOM->setState({{"e0", true}});  // T->T->T, req: trigger all calls
    this->pongMsgSelf_();

    EXPECT_CALL(*this, hdlr0());
    EXPECT_CALL(*this, hdlr1());
    EXPECT_CALL(*this, hdlr2());
    PARA_DOM->setState({{"e0", false}});  // F->F->F
    PARA_DOM->setState({{"e0", true}});   // T->T->T, req: trigger all calls
    this->pongMsgSelf_();
}
// A rises once. Link order makes C rise, fall, rise inside that one deduction.
// C: A true & X false. X: A true & Y false. Y: A true.
TYPED_TEST_P(NofreeHdlrDominoTest, deduceFTFT_oneCB)
{
    PARA_DOM->setPrev("C", {{"A", true}, {"X", false}});
    PARA_DOM->setPrev("X", {{"A", true}, {"Y", false}});
    PARA_DOM->setPrev("Y", {{"A", true}});
    PARA_DOM->setHdlr("C", this->hdlr0_);

    EXPECT_CALL(*this, hdlr0());  // REQ: one F->T, one call
    PARA_DOM->setState({{"A", true}});
    EXPECT_TRUE(PARA_DOM->state("C"));
    this->pongMsgSelf_();
}
// C is already true. B rising makes X flicker true, so C falls and rises again.
// C: A true & X false. X: B true & Y false. Y: B true.
TYPED_TEST_P(NofreeHdlrDominoTest, deduceTFT_noCB)
{
    PARA_DOM->setPrev("C", {{"A", true}, {"X", false}});
    PARA_DOM->setPrev("X", {{"B", true}, {"Y", false}});
    PARA_DOM->setPrev("Y", {{"B", true}});
    PARA_DOM->setHdlr("C", this->hdlr0_);

    EXPECT_CALL(*this, hdlr0());
    PARA_DOM->setState({{"A", true}});
    this->pongMsgSelf_();

    EXPECT_CALL(*this, hdlr0()).Times(0);  // REQ: true -> true, no call
    PARA_DOM->setState({{"B", true}});
    EXPECT_TRUE(PARA_DOM->state("C"));
    EXPECT_FALSE(PARA_DOM->state("X"));
    this->pongMsgSelf_();
}
TYPED_TEST_P(HdlrDominoTest, wrongOrderPrev_wrongCallback)
{
    EXPECT_CALL(*this, hdlr0()).Times(0);  // REQ: no callback
    PARA_DOM->setHdlr("event with simu prev setting", this->hdlr0_);
    PARA_DOM->setPrev("event with simu prev setting", {{"prev1", true}, {"prev2", false}});  // simu prev
    this->pongMsgSelf_();

    EXPECT_CALL(*this, hdlr0());  // REQ: wrong callback
    PARA_DOM->setHdlr("event with wrong prev setting", this->hdlr0_);
    PARA_DOM->setPrev("event with wrong prev setting", {{"prev2", false}});  // wrong order
    PARA_DOM->setPrev("event with wrong prev setting", {{"prev1", true}});
    this->pongMsgSelf_();
}
TYPED_TEST_P(HdlrDominoTest, GOLD_safeUpgrade_allPrevBeforeState)
{
    // REQ: eNB-upgrade-like safe pattern — build entire dependency graph first, then trigger
    //   download_ok ──(T)──┐
    //   version_ok ──(T)──├── install_ready ──(T)── install_done
    //   no_abort   ──(F)──┘
    //   (3 independent heads → 1 gate → 1 action)
    PARA_DOM->setHdlr("install_ready", this->hdlr0_);
    PARA_DOM->setPrev("install_ready", {{"download_ok", true}, {"version_ok", true}, {"no_abort", false}});
    PARA_DOM->setPrev("install_done", {{"install_ready", true}});

    // REQ: no premature trigger — none of the prerequisites are met yet
    EXPECT_CALL(*this, hdlr0()).Times(0);
    this->pongMsgSelf_();

    // partial satisfaction — still no trigger
    PARA_DOM->setState({{"download_ok", true}});
    EXPECT_CALL(*this, hdlr0()).Times(0);
    this->pongMsgSelf_();

    // all satisfied → trigger
    PARA_DOM->setState({{"version_ok", true}});
    EXPECT_CALL(*this, hdlr0());
    this->pongMsgSelf_();
    EXPECT_TRUE(PARA_DOM->state("install_done")) << "REQ: downstream propagated";

    // diagnose: intentionally break by abort → should propagate F
    PARA_DOM->setState({{"no_abort", true}});  // abort happened!
    EXPECT_FALSE(PARA_DOM->state("install_ready"));
    EXPECT_FALSE(PARA_DOM->state("install_done")) << "REQ: abort propagated to end";
    EXPECT_EQ("no_abort==true", PARA_DOM->whyFalse(PARA_DOM->getEventBy("install_ready")))
        << "REQ: whyFalse diagnoses the root cause";
}

#define MULTI_HDLR  // multi hdlr by alias event
// ***********************************************************************************************
TYPED_TEST_P(HdlrDominoTest, multiHdlr_onOneEvent_nok)
{
    PARA_DOM->setHdlr("event", this->hdlr0_);
    PARA_DOM->setHdlr("event", this->hdlr1_);  // req: refuse

    EXPECT_CALL(*this, hdlr0());
    EXPECT_CALL(*this, hdlr1()).Times(0);
    PARA_DOM->setState({{"event", true}});
    this->pongMsgSelf_();
}
TYPED_TEST_P(HdlrDominoTest, GOLD_multiHdlr_onDiffEvent_ok)
{
    PARA_DOM->setHdlr("event", this->hdlr0_);
    PARA_DOM->setLinkedHdlr("alias event", this->hdlr1_, "event");  // req: accept on alias ev
    PARA_DOM->setLinkedHdlr("alias-2", this->hdlr2_, "event");      // req: accept on diff alias

    EXPECT_CALL(*this, hdlr0());
    EXPECT_CALL(*this, hdlr1());
    EXPECT_CALL(*this, hdlr2());
    PARA_DOM->setState({{"event", true}});
    this->pongMsgSelf_();
}
TYPED_TEST_P(HdlrDominoTest, multiHdlr_onOneAliasEvent_nok)
{
    PARA_DOM->setHdlr("event", this->hdlr0_);
    PARA_DOM->setLinkedHdlr("alias event", this->hdlr1_, "event");
    EXPECT_EQ(Domino::D_EVENT_FAILED_RET, PARA_DOM->setLinkedHdlr("alias event", this->hdlr2_, "event"))
        << "REQ: refuse overwrite hdlr";
    PARA_DOM->newEvent("create alias");
    EXPECT_EQ(Domino::D_EVENT_FAILED_RET, PARA_DOM->setLinkedHdlr("create alias", this->hdlr2_, "event"))
        << "REQ: refuse existing ev as alias to avoid handling complex scenario";

    EXPECT_CALL(*this, hdlr0());
    EXPECT_CALL(*this, hdlr1());
    EXPECT_CALL(*this, hdlr2()).Times(0);
    PARA_DOM->setState({{"event", true}});
    this->pongMsgSelf_();
}
TYPED_TEST_P(HdlrDominoTest, setLinkedHdlr_selfLoop_failure_is_atomic)
{
    EXPECT_CALL(*this, hdlr0()).Times(0);
    EXPECT_EQ(Domino::D_EVENT_FAILED_RET,
        PARA_DOM->setLinkedHdlr("same", this->hdlr0_, "same"));

    EXPECT_EQ(Domino::D_EVENT_FAILED_RET, PARA_DOM->getEventBy("same"))
        << "REQ: failed setLinkedHdlr() leaves no event";
    EXPECT_EQ(0u, PARA_DOM->nHdlr("same"))
        << "REQ: failed setLinkedHdlr() leaves no handler";
    EXPECT_EQ(0u, getMsgSelf()->nMsg())
        << "REQ: failed setLinkedHdlr() leaves no callback";
}
TYPED_TEST_P(HdlrDominoTest, BugFix_invalidHdlr_noCrash)
{
    PARA_DOM->setHdlr("e1", nullptr);
    EXPECT_EQ(Domino::D_EVENT_FAILED_RET, PARA_DOM->getEventBy("e1")) << "REQ: not create new Ev";

    PARA_DOM->setLinkedHdlr("alias e1", nullptr, "e1");
    EXPECT_EQ(Domino::D_EVENT_FAILED_RET, PARA_DOM->getEventBy("alias e1")) << "REQ: not create new Ev";

    PARA_DOM->setState({{"e1", true}});  // req: no crash

    EXPECT_CALL(*this, hdlr0());  // REQ: can add hdlr upon null
    PARA_DOM->setHdlr("e1", this->hdlr0_);
    this->pongMsgSelf_();

    EXPECT_CALL(*this, hdlr1());  // REQ: can add hdlr upon null
    PARA_DOM->setLinkedHdlr("alias e1", this->hdlr1_, "e1");
    this->pongMsgSelf_();
}

#define RM_HDLR
// ***********************************************************************************************
// rm hdlr, then F->T can't cb
// ***********************************************************************************************
TYPED_TEST_P(HdlrDominoTest, rmHdlr_thenNoCallback)
{
    PARA_DOM->setHdlr("event", this->hdlr0_);
    ASSERT_TRUE(PARA_DOM->rmOneHdlrOK("event"));

    EXPECT_CALL(*this, hdlr0()).Times(0);  // REQ: no call since rm
    PARA_DOM->setState({{"event", true}});
    this->pongMsgSelf_();
}
TYPED_TEST_P(HdlrDominoTest, rmHdlr_fail)
{
    //EXPECT_FALSE(PARA_DOM->rmOneHdlrOK(Domino::D_EVENT_FAILED_RET, nullptr)) << "REQ: rm null hdlr";

    PARA_DOM->setHdlr("event", this->hdlr0_);
    EXPECT_TRUE(PARA_DOM->rmOneHdlrOK("event"));
    EXPECT_FALSE(PARA_DOM->rmOneHdlrOK("event")) << "REQ: rm unexist hdlr";

    EXPECT_FALSE(PARA_DOM->rmOneHdlrOK("not exist event")) << "REQ: rm unexist ev";

    //EXPECT_FALSE(PARA_DOM->rmOneHdlrOK(PARA_DOM->getEventBy("event"), nullptr)) << "REQ: rm null hdlr";
}
// ***********************************************************************************************
// rm on-road-hdlr
// ***********************************************************************************************
TYPED_TEST_P(HdlrDominoTest, rmHdlrOnRoad_noCallback)
{
    PARA_DOM->setLinkedHdlr("e0", this->hdlr0_, "e");
    PARA_DOM->setLinkedHdlr("e1", this->hdlr1_, "e");
    PARA_DOM->setState({{"e", true}});  // cb on road
    EXPECT_TRUE(getMsgSelf()->nMsg());
    EXPECT_TRUE(PARA_DOM->rmOneHdlrOK("e0")) << "REQ: rm hdlr on-road";

    EXPECT_CALL(*this, hdlr0()).Times(0);
    EXPECT_CALL(*this, hdlr1());
    this->pongMsgSelf_();  // manual trigger on road cb
}

// ***********************************************************************************************
// rm all hdlr: eg hdlr owner dies but dom stays
// ***********************************************************************************************
TYPED_TEST_P(HdlrDominoTest, rmAllHdlr_thenNoCallback_evStay)
{
    PARA_DOM->setHdlr("e0", this->hdlr0_);
    PARA_DOM->setLinkedHdlr("e1", this->hdlr1_, "e");
    const auto e0 = PARA_DOM->getEventBy("e0");

    PARA_DOM->rmAllHdlr();
    EXPECT_EQ(0u, PARA_DOM->nHdlr("e0")) << "REQ: rm-ed";
    EXPECT_EQ(0u, PARA_DOM->nHdlr("e1")) << "REQ: rm-ed";
    EXPECT_EQ(e0, PARA_DOM->getEventBy("e0")) << "REQ: ev stays";

    EXPECT_CALL(*this, hdlr0()).Times(0);  // REQ: no call since rm
    EXPECT_CALL(*this, hdlr1()).Times(0);
    PARA_DOM->setState({{"e0", true}, {"e", true}});
    EXPECT_TRUE(PARA_DOM->state("e1")) << "REQ: link stays";
    this->pongMsgSelf_();
}
TYPED_TEST_P(HdlrDominoTest, rmAllHdlrOnRoad_noCallback)
{
    PARA_DOM->setHdlr("e0", this->hdlr0_);
    PARA_DOM->setLinkedHdlr("e1", this->hdlr1_, "e");
    PARA_DOM->setState({{"e0", true}, {"e", true}});  // cb on road
    EXPECT_TRUE(getMsgSelf()->nMsg());
    PARA_DOM->rmAllHdlr();

    EXPECT_CALL(*this, hdlr0()).Times(0);  // REQ: rm hdlr on-road
    EXPECT_CALL(*this, hdlr1()).Times(0);
    this->pongMsgSelf_();
}
TYPED_TEST_P(HdlrDominoTest, rmAllHdlr_thenReAdd_ok)
{
    PARA_DOM->rmAllHdlr();  // req: no crash when no hdlr
    PARA_DOM->setHdlr("e0", this->hdlr0_);
    PARA_DOM->rmAllHdlr();

    EXPECT_NE(Domino::D_EVENT_FAILED_RET, PARA_DOM->setHdlr("e0", this->hdlr0_)) << "REQ: can re-add";
    EXPECT_CALL(*this, hdlr0());
    PARA_DOM->setState({{"e0", true}});
    this->pongMsgSelf_();
}
TYPED_TEST_P(HdlrDominoTest, rmAllHdlr_hdlrDtorReAdd_safe)
{
    struct CallInDtor
    {
        MsgCB cb_;
        ~CallInDtor() { cb_(); }
    };
    auto callInDtor = std::make_shared<CallInDtor>();
    callInDtor->cb_ = [this]{ PARA_DOM->setHdlr("e1", this->hdlr1_); };
    PARA_DOM->setHdlr("e0", [callInDtor = std::move(callInDtor)]{});

    PARA_DOM->rmAllHdlr();  // REQ: re-enter dom in hdlr's dtor
    EXPECT_EQ(0u, PARA_DOM->nHdlr("e0")) << "REQ: rm-ed";
    EXPECT_EQ(1u, PARA_DOM->nHdlr("e1")) << "REQ: hdlr added by dtor stays";

    EXPECT_CALL(*this, hdlr1());
    PARA_DOM->setState({{"e1", true}});
    this->pongMsgSelf_();
}
TYPED_TEST_P(NofreeHdlrDominoTest, rmHdlrOnRoad_thenReAdd_noCallbackUntilReTrigger)
{
    PARA_DOM->setHdlr("event", this->hdlr0_);
    PARA_DOM->setState({{"event", true}});
    EXPECT_EQ(1U, getMsgSelf()->nMsg(EMsgPri_NORM));  // 1 cb on road

    PARA_DOM->setState({{"event", false}});
    PARA_DOM->setState({{"event", true}});
    EXPECT_EQ(2U, getMsgSelf()->nMsg(EMsgPri_NORM));  // 2 cb on road

    EXPECT_TRUE(PARA_DOM->rmOneHdlrOK("event")) << "REQ: rm hdlr include all on-road";

    PARA_DOM->setState({{"event", false}});  // not auto-cb
    PARA_DOM->setHdlr("event", this->hdlr0_);  // re-add hdlr

    EXPECT_CALL(*this, hdlr0()).Times(0);  // REQ: no cb since rm-ed
    this->pongMsgSelf_();

    PARA_DOM->setState({{"event", true}});
    ASSERT_TRUE(getMsgSelf()->nMsg());
    EXPECT_CALL(*this, hdlr0());  // REQ: new cb
    this->pongMsgSelf_();
}
TYPED_TEST_P(NofreeHdlrDominoTest, hdlrOnRoad_thenRmDom_noCrash_noLeak)
{
    {
        auto dom = make_ptr<TypeParam>(this->uniLogName());  // local; process dom stays
        dom->setHdlr("event", this->hdlr0_);
        dom->setState({{"event", true}});
        EXPECT_EQ(1U, getMsgSelf()->nMsg(EMsgPri_NORM));  // 1 cb on road
    }  // REQ: rm dom
    EXPECT_CALL(*this, hdlr0()).Times(0);  // REQ: no cb
    this->pongMsgSelf_();
}

#define FORCE_CALL
// ***********************************************************************************************
// eg allow DatDom call hdlr directly after data changed, need not state F->T
// ***********************************************************************************************
TYPED_TEST_P(HdlrDominoTest, GOLD_force_call)
{
    EXPECT_CALL(*this, hdlr0()).Times(0);  // REQ: no call
    PARA_DOM->forceAllHdlr("e1");
    this->pongMsgSelf_();

    PARA_DOM->setHdlr("e1", this->hdlr0_);
    EXPECT_CALL(*this, hdlr0());  // REQ: force call
    PARA_DOM->forceAllHdlr("e1");
    this->pongMsgSelf_();
}
TYPED_TEST_P(NofreeHdlrDominoTest, repeat_force_call)
{
    PARA_DOM->setHdlr("e1", this->hdlr0_);
    EXPECT_CALL(*this, hdlr0());
    PARA_DOM->forceAllHdlr("e1");
    this->pongMsgSelf_();

    EXPECT_CALL(*this, hdlr0());  // REQ: repeat force call
    PARA_DOM->forceAllHdlr("e1");
    this->pongMsgSelf_();

    EXPECT_CALL(*this, hdlr0()).Times(0);  // REQ: no call
    EXPECT_TRUE(PARA_DOM->rmOneHdlrOK("e1")) << "REQ: rm hdlr";
    PARA_DOM->forceAllHdlr("e1");
    this->pongMsgSelf_();
}
TYPED_TEST_P(NofreeHdlrDominoTest, replaceHdlr_newOneCalled)
{
    // REQ: eNB upgrade v1→v2: replace install handler, verify new one fires
    PARA_DOM->setHdlr("install", this->hdlr0_);
    EXPECT_TRUE(PARA_DOM->rmOneHdlrOK("install"));
    PARA_DOM->setHdlr("install", this->hdlr1_);  // different hdlr

    EXPECT_CALL(*this, hdlr0()).Times(0);  // REQ: old hdlr NOT called
    EXPECT_CALL(*this, hdlr1());            // REQ: new hdlr called
    PARA_DOM->setState({{"install", true}});
    this->pongMsgSelf_();
}
TYPED_TEST_P(NofreeHdlrDominoTest, lateRegister_immediateThenReTrigger)
{
    // REQ: monitor late-starts when condition already T → immediate call, then n-go retrigger
    PARA_DOM->setState({{"ready", true}});
    EXPECT_CALL(*this, hdlr0());
    PARA_DOM->setHdlr("ready", this->hdlr0_);  // immediate trigger
    this->pongMsgSelf_();

    // n-go cycle: F→T should retrigger the same hdlr
    PARA_DOM->setState({{"ready", false}});
    EXPECT_CALL(*this, hdlr0());
    PARA_DOM->setState({{"ready", true}});  // retrigger
    this->pongMsgSelf_();
}
TYPED_TEST_P(HdlrDominoTest, force_call_invalidEv)
{
    PARA_DOM->forceAllHdlr("invalid ev");
    EXPECT_EQ(0, getMsgSelf()->nMsg()) << "inc code cov";
}

#define N_HDLR
// ***********************************************************************************************
// eg swm DownMgr use nHdlr to priority files
// ***********************************************************************************************
TYPED_TEST_P(HdlrDominoTest, n_hdlr)
{
    EXPECT_EQ(0u, PARA_DOM->nHdlr("e1")) << "REQ: init no hdlr";

    PARA_DOM->setHdlr("e1", this->hdlr0_);
    EXPECT_EQ(1u, PARA_DOM->nHdlr("e1")) << "REQ: after added";

    EXPECT_TRUE(PARA_DOM->rmOneHdlrOK("e1")) << "REQ: rm hdlr";
    EXPECT_EQ(0u, PARA_DOM->nHdlr("e1")) << "REQ: after del";
}

#define ID_STATE
// ***********************************************************************************************
// event & EvName are ID
// ***********************************************************************************************
TYPED_TEST_P(HdlrDominoTest, nonConstInterface_shall_createUnExistEvent_withStateFalse)
{
    PARA_DOM->setHdlr("e1", this->hdlr0_);
    PARA_DOM->setHdlr("e1", this->hdlr0_);
    this->uniqueEVs_.insert(PARA_DOM->getEventBy("e1"));
    EXPECT_EQ(1u, this->uniqueEVs_.size());
    EXPECT_FALSE(PARA_DOM->state("e1"));

    PARA_DOM->setLinkedHdlr("e2", this->hdlr2_, "e3");
    PARA_DOM->setLinkedHdlr("e2", this->hdlr2_, "e3");
    this->uniqueEVs_.insert(PARA_DOM->getEventBy("e2"));
    EXPECT_EQ(2u, this->uniqueEVs_.size());
    this->uniqueEVs_.insert(PARA_DOM->getEventBy("e3"));
    EXPECT_EQ(3u, this->uniqueEVs_.size());
    EXPECT_FALSE(PARA_DOM->state("e2"));
    EXPECT_FALSE(PARA_DOM->state("e3"));

    this->uniqueEVs_.insert(Domino::D_EVENT_FAILED_RET);
    EXPECT_EQ(4u, this->uniqueEVs_.size());

    const auto e4 = PARA_DOM->getEventBy("e4");
    EXPECT_FALSE(PARA_DOM->rmOneHdlrOK("e4")) << "REQ: rm nonexist hdlr";
    EXPECT_EQ(e4, PARA_DOM->getEventBy("e4")) << "REQ: does not create";

    const auto e5 = PARA_DOM->getEventBy("e5");
    PARA_DOM->forceAllHdlr("e5");
    EXPECT_EQ(e5, PARA_DOM->getEventBy("e5")) << "REQ: does not create";

    const auto e6 = PARA_DOM->getEventBy("e6");
    PARA_DOM->nHdlr("e6");
    EXPECT_EQ(e6, PARA_DOM->getEventBy("e6")) << "REQ: does not create";
}

#define MSG_SELF_RELATED
// ***********************************************************************************************
TYPED_TEST_P(HdlrDominoTest, replace_msgSelf)  // checked by CI valgrind
{
    ASSERT_FALSE(PARA_DOM->setMsgSelfOK(nullptr)) << "REQ: msgSelf=null is not safe for HdlrDomino";

    PARA_DOM->setHdlr("event", this->hdlr0_);
    PARA_DOM->setState({{"event", true}});  // 1 msg in old msgSelf
    auto newMsgSelf = make_ptr<MsgSelf>(this->uniLogName());
    ASSERT_FALSE(PARA_DOM->setMsgSelfOK(newMsgSelf)) << "REQ: can NOT set new msgSelf when unhandled msg in old";

    EXPECT_CALL(*this, hdlr0());  // drain old queue fires the pending hdlr
    this->pongMsgSelf_();
    ASSERT_TRUE(PARA_DOM->setMsgSelfOK(newMsgSelf)) << "REQ: can set new msgSelf";
    EXPECT_TRUE(PARA_DOM->setMsgSelfOK(getMsgSelf()));  // restore process MsgSelf for soak test
}
TYPED_TEST_P(HdlrDominoTest, bugFix_invalidMsgSelf)  // checked by CI valgrind
{
    auto kept = getMsgSelf();
    EXPECT_TRUE(ObjAnywhere::emplaceObjOK<MsgSelf>(nullptr, *this));  // rm MsgSelf from ObjAnywhere
    EXPECT_THROW(TypeParam(), std::runtime_error) << "REQ: TypeParam() shall throw when MsgSelf absent";

    EXPECT_TRUE(ObjAnywhere::emplaceObjOK(kept, *this));  // restore MsgSelf to ObjAnywhere
    EXPECT_FALSE(PARA_DOM->setMsgSelfOK(nullptr)) << "REQ: msgSelf=null is not allowed";
}

template<class aT, class = void>
struct HasRepeatedHdlr : std::false_type {};
template<class aT>
struct HasRepeatedHdlr<aT, std::void_t<decltype(std::declval<aT&>().repeatedHdlr(Domino::EvName{}))>>
    : std::true_type {};

// local DOM: the process-lifetime PARA DOM must not be destroyed
TYPED_TEST_P(HdlrDominoTest, queuedHdlr_thenRmDom_noCallback)
{
    auto dom = make_ptr<TypeParam>(this->uniLogName());
    int ran = 0;
    dom->setHdlr("e", [&ran]{ ++ran; });
    dom->setState({{"e", true}});
    ASSERT_EQ(1u, getMsgSelf()->nMsg());

    dom = nullptr;
    while (getMsgSelf()->nMsg()) getMsgSelf()->handleAllMsg();
    EXPECT_EQ(0, ran);
    EXPECT_EQ(0u, getMsgSelf()->nMsg());
}
TYPED_TEST_P(HdlrDominoTest, hdlr_destroysDom_returnAndThrow)
{
    auto run = [this](bool doThrow, bool repeated) {
        auto dom = make_ptr<TypeParam>(this->uniLogName());
        int ran = 0;
        if constexpr (HasRepeatedHdlr<TypeParam>::value) {
            if (repeated) dom->repeatedHdlr("e");  // base cb_hdlr_; else FreeHdlrDomino::cb_hdlr_
        } else {
            (void)repeated;
        }
        dom->setHdlr("e", [&]{
            ++ran;
            dom = nullptr;
            if (doThrow) throw std::runtime_error("die");
        });
        dom->setState({{"e", true}});
        EXPECT_EQ(1u, getMsgSelf()->nMsg());
        while (getMsgSelf()->nMsg()) getMsgSelf()->handleAllMsg();
        EXPECT_EQ(1, ran);
        EXPECT_FALSE(dom);
    };
    run(false, false);
    run(true, false);
    if constexpr (HasRepeatedHdlr<TypeParam>::value) {
        run(false, true);
        run(true, true);
    }
}

// ***********************************************************************************************
REGISTER_TYPED_TEST_SUITE_P(HdlrDominoTest
    , GOLD_add_and_call
    , immediate_call
    , except_hdlr

    , GOLD_trigger_chain_call
    , immediate_chain_call
    , wrongOrderPrev_wrongCallback
    , GOLD_safeUpgrade_allPrevBeforeState

    , multiHdlr_onOneEvent_nok
    , GOLD_multiHdlr_onDiffEvent_ok
    , multiHdlr_onOneAliasEvent_nok
    , setLinkedHdlr_selfLoop_failure_is_atomic
    , BugFix_invalidHdlr_noCrash

    , rmHdlr_thenNoCallback
    , rmHdlr_fail
    , rmHdlrOnRoad_noCallback

    , rmAllHdlr_thenNoCallback_evStay
    , rmAllHdlrOnRoad_noCallback
    , rmAllHdlr_thenReAdd_ok
    , rmAllHdlr_hdlrDtorReAdd_safe

    , GOLD_force_call
    , force_call_invalidEv
    , n_hdlr

    , nonConstInterface_shall_createUnExistEvent_withStateFalse

    , replace_msgSelf
    , bugFix_invalidMsgSelf

    , queuedHdlr_thenRmDom_noCallback
    , hdlr_destroysDom_returnAndThrow
);
using AnyHdlrDom = Types<MinHdlrDom, MinMhdlrDom, MinFreeDom, MinPriDom, MaxNofreeDom, MaxDom>;
INSTANTIATE_TYPED_TEST_SUITE_P(PARA, HdlrDominoTest, AnyHdlrDom);

// ***********************************************************************************************
REGISTER_TYPED_TEST_SUITE_P(NofreeHdlrDominoTest
    , UC_reTrigger_reCall

    , GOLD_trigger_chain_many_calls
    , deduceFTFT_oneCB
    , deduceTFT_noCB

    , rmHdlrOnRoad_thenReAdd_noCallbackUntilReTrigger
    , hdlrOnRoad_thenRmDom_noCrash_noLeak

    , repeat_force_call
    , replaceHdlr_newOneCalled
    , lateRegister_immediateThenReTrigger
);
using AnyNofreeHdlrDom = Types<MinHdlrDom, MinMhdlrDom, MinPriDom, MaxNofreeDom>;
INSTANTIATE_TYPED_TEST_SUITE_P(PARA, NofreeHdlrDominoTest, AnyNofreeHdlrDom);

// ***********************************************************************************************
// The business object owns the Strand. Handlers are its functions. Domino only runs them.
// ***********************************************************************************************
namespace
{
std::atomic<int> g_unexpectedEntries{0};

SafePtrOver<void> unexpectedEntry()
{
    g_unexpectedEntries.fetch_add(1);
    return make_over<bool>(true);
}
UsrBackFN unexpectedBack()
{
    return [](SafePtr<void>) { ADD_FAILURE() << "REQ: a refusal does not call backFN"; };
}

struct StrandOwner {
    Strand strand_{};
    explicit StrandOwner(Strand aStrand) : strand_(std::move(aStrand)) {}
};

template<class aBack>
struct UserServiceTest : UtInitObjAnywhere
{
    UserServiceTest() { mt_getMainTH(); }
};
using ServiceBacks = Types<ThPoolBack, AsyncBack>;
TYPED_TEST_SUITE(UserServiceTest, ServiceBacks);

// A handler already posted for owner A submits on A's strand, even if B is admitted before it runs.
TYPED_TEST(UserServiceTest, GOLD_queuedHdlr_keepsTheUserWhoPostedIt)
{
    using Dom = HdlrDomino<Domino>;
    g_unexpectedEntries.store(0);
    LimitThreadBack<TypeParam> limiter(1, 4);
    Dom dom(this->uniLogName());
    ASSERT_TRUE(dom.setPrev("Query", {{"Login", true}}) != Domino::D_EVENT_FAILED_RET);

    StrandOwner first(limiter.tryStartStrand());
    ASSERT_FALSE(first.strand_.invalid());
    bool ran = false;
    bool took = true;
    ASSERT_NE(Domino::D_EVENT_FAILED_RET, dom.setHdlr("Query", [&] {
        ran = true;
        took = first.strand_.newTaskOK(unexpectedEntry, unexpectedBack());
    }));
    ASSERT_EQ(1u, dom.setState({{"Login", true}}));
    EXPECT_FALSE(ran);
    ASSERT_GT(getMsgSelf()->nMsg(), 0u);

    first.strand_ = {};
    StrandOwner second(limiter.tryStartStrand());
    ASSERT_FALSE(second.strand_.invalid());
    while (getMsgSelf()->nMsg())
        getMsgSelf()->handleAllMsg();

    EXPECT_TRUE(ran);
    EXPECT_FALSE(took) << "REQ: A's handler does not submit on B";
    EXPECT_FALSE(second.strand_.invalid());
    EXPECT_EQ(0, g_unexpectedEntries.load());
}

// Drop the handler, then the owner. The queued message keeps only a weak callback, so it does not run.
TYPED_TEST(UserServiceTest, GOLD_dropOwner_queuedHdlrDoesNotRun)
{
    using Dom = HdlrDomino<Domino>;
    LimitThreadBack<TypeParam> limiter(1, 4);
    Dom dom(this->uniLogName());
    int hits = 0;
    auto owner = std::make_unique<StrandOwner>(limiter.tryStartStrand());
    ASSERT_FALSE(owner->strand_.invalid());
    ASSERT_NE(Domino::D_EVENT_FAILED_RET, dom.setHdlr("Go", [&hits] { ++hits; }));
    ASSERT_EQ(1u, dom.setState({{"Go", true}}));
    EXPECT_EQ(0, hits);
    ASSERT_GT(getMsgSelf()->nMsg(), 0u);

    ASSERT_TRUE(dom.rmOneHdlrOK("Go"));
    EXPECT_TRUE(limiter.tryStartStrand().invalid()) << "REQ: removing the handler keeps the strand";
    owner.reset();
    auto next = limiter.tryStartStrand();
    ASSERT_FALSE(next.invalid()) << "REQ: destroying the owner frees its strand";
    while (getMsgSelf()->nMsg())
        getMsgSelf()->handleAllMsg();

    EXPECT_EQ(0, hits) << "REQ: a removed handler does not run after its owner is gone";
    EXPECT_FALSE(next.invalid()) << "REQ: the queued message does not end the new strand";
}

}  // namespace
}  // namespace
