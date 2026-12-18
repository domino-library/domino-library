/**
 * Copyright 2026 Shi-Zhong Chen
 * Licensed under the BSD 3 Clause license
 * SPDX-License-Identifier: BSD-3-Clause
 */
// ***********************************************************************************************
// Why/value:
// * one business under load: one dest, many subDest, many files, many attrs
// * each file owns a Strand on the process-wide LimitThreadBack
//   . entryFN returns at once; backFN completes it
//   . viaMsgSelf runs the completion later, so it cannot reenter the limiter
// * a file is Ready, Check, Full, or Verify. sigA or sigB runs first
//   . the rest of that file's graph is linked only after sig succeeds
//   . attrs, and then distr / verify, follow from that result
// * quo0 is true on every file, so sumFnc can open. The other five quos, per subDest:
//   two true on every file, two one file short, one per file
//   . a file sets its bits after sig. subDest quo / sumFnc are the AND of its files
// * half of the attr inputs are already waiting; the rest arrive shuffled, with pong steps
// * an attr task starts only after its sig is done and its own input has arrived
// * a few tasks spin on the worker, so completions are not one length
// * one outer overload: an admitted file keeps running, a new file waits, then admission resumes
//   . success, userAbort, and taskFailure must see that refusal and a non-empty queue
//   . randomAbort may end before either happens
// * userAbort cancels admitted files while the limiter is queuing, then aborts the dest
//   . one cancelled file already has a completion waiting, so that result is ignored
//   . the three abortReq are spread through the wind-down
//   . a new file takes a slot the local abort freed
// * randomAbort stops on a task that does not need a held-back input
//   . the 32 held attr inputs are applied after the abort
//   . that file may still be unlinked, open, or already closed
// * taskFailure is a real result: that file closes, the others finish, the dest reports taskFail
// * MinPriDom always drops its dom; the other two keep it about half the time
//
// LimitThreadBackTest keeps the contracts this business cannot pin down:
// FIFO across strands, a full buffer, a refusal that leaves the caller's argument,
// move / exception / limiter lifetime, and the same contract on AsyncBack.
// ***********************************************************************************************
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <numeric>
#include <random>
#include <string>
#include <tuple>
#include <vector>

#include "LimitThreadBack.hpp"
#include "ThreadBackViaMsgSelf.hpp"
#include "UtInitObjAnywhere.hpp"

namespace rlib
{
// ***********************************************************************************************
constexpr size_t nSub        = 50;   // 2 big, the rest small
constexpr size_t nSubBig     = 2;
constexpr size_t nFileBig    = 500;
constexpr size_t nFileSmall  = 10;
constexpr size_t nAttrInFile = 10;
constexpr size_t nFileAll    = nSubBig * nFileBig + (nSub - nSubBig) * nFileSmall;
constexpr size_t nAbortReq   = 3;
constexpr size_t nLocalAbort = 7;     // admitted files closed before the dest abort
constexpr size_t nAttrBurst  = 64;    // shuffled inputs per turn, then the pool runs
constexpr size_t nLateAttr   = 32;    // real attr inputs delivered only after randomAbort latches
constexpr uint32_t kSlowSpin = 20000; // rare worker-side spin, so completions are not one length
constexpr size_t kSlowEvery  = 32;

// dest
const std::string enAbortReq       = "[/dest/abortReq]";
const std::string enAbortExe       = "[/dest/abortExe]";
const std::string enBroken         = "[/dest/broken]";
const std::string enStep_0         = "[/dest/step_0]";
const std::string enSigSwitch      = "[/dest/sigSwitch]";
const std::string enBarExe         = "[/dest/barExe]";
const std::string enStep_1         = "[/dest/step_1]";
const std::string enAllSubDone     = "[/dest/allSubDone]";
const std::string enStep_post      = "[/dest/step_post]";
const std::string enLogExe         = "[/dest/logExe]";
const std::string enLogDone        = "[/dest/logDone]";
const std::string enReportExe      = "[/dest/reportExe]";
const std::string enPreCheck       = "[/dest/precheck]";
const std::string enPrecheckReport = "[/dest/precheckReport]";
const std::string enSucc           = "[/dest/succ]";
const std::string enFail           = "[/dest/fail]";
const std::string enTaskFail       = "[/dest/taskFail]";

// bar. update is LOW and waits for allow && changed.
const std::string enBarAllow   = "[/bar/allow]";
const std::string enBarChanged = "[/bar/changed]";
const std::string enBarUpdate  = "[/bar/update]";

// subDest leaves, under /dest/subDest-XXXX/<leaf>
const char SubStep_0[]     = "step_0";
const char SubStep_fnc[]   = "step_fnc";
const char SubSigReq[]     = "sigReq";
const char SubSigExe[]     = "sigExe";
const char SubSigDone[]    = "sigDone";
const char SubSumFnc[]     = "sumFnc";
const char SubPrepReq[]    = "prepReq";
const char SubPrepExe[]    = "prepExe";
const char SubPrepDone[]   = "prepDone";
const char SubAllFileDone[]= "allFileDone";
const char SubStep1_done[] = "step1_done";
const char SubPostExe[]    = "postExe";
const char SubPostDone[]   = "postDone";
const char SubCleanExe[]   = "cleanExe";
const char SubCleanDone[]  = "cleanDone";
const char SubSaveExe[]    = "saveExe";
const char SubSaveDone[]   = "saveDone";
const char SubEnd[]        = "end";

// file leaves, under /dest/subDest-XXXX/file-YYYY/<leaf>
const char FileJoin[]  = "join";
const char FileSigA[]  = "sigA";
const char FileSigB[]  = "sigB";
const char FileDistr[] = "distr";
const char FileDone[]  = "done";
const char FileAbort[] = "abort";

// Six parallel fileQuos. None are true at boot.
// fileQuo0 is also the per-file input of sumFnc.
// Each subDest fileQuoN is the judge AND every file's fileQuoN.
const char* const FileQuoS[] = {"fileQuo0", "fileQuo1", "fileQuo2", "fileQuo3", "fileQuo4", "fileQuo5"};
constexpr size_t nFileQuo = 6;

size_t nFile(size_t aSub) { return aSub < nSubBig ? nFileBig : nFileSmall; }

std::string four(size_t aN)
{
    char buf[8];
    std::snprintf(buf, sizeof buf, "%04zu", aN);
    return buf;
}
std::string subPath(size_t aSub) { return "/dest/subDest-" + four(aSub); }
std::string filePath(size_t aSub, size_t aFile) { return subPath(aSub) + "/file-" + four(aFile); }
std::string enSub(const char* aLeaf, size_t aSub) { return "[" + subPath(aSub) + "/" + aLeaf + "]"; }
std::string enFile(const char* aLeaf, size_t aSub, size_t aFile)
{
    return "[" + filePath(aSub, aFile) + "/" + aLeaf + "]";
}
std::string enAttr(size_t aSub, size_t aFile, size_t aAttr)
{
    return "[" + filePath(aSub, aFile) + "/attr/" + four(aAttr) + "]";
}
std::string enAttrDone(size_t aSub, size_t aFile, size_t aAttr)
{
    return "[" + filePath(aSub, aFile) + "/attrDone/" + four(aAttr) + "]";
}
std::string enAttrReady(size_t aSub, size_t aFile, size_t aAttr)
{
    return "[" + filePath(aSub, aFile) + "/attrReady/" + four(aAttr) + "]";
}

// aOk == 0 is a business failure. aSpin is the rare slow task. backFN sees the result.
SafePtrOver<void> loadStrandTask_(int aOk, uint32_t aSpin)
{
    volatile uint32_t acc = 1;
    for (uint32_t i = 0; i < aSpin; ++i)
        acc += i + 1u;
    if (aOk == 0)
        return {};
    return make_over<uint32_t>(acc);
}

// ***********************************************************************************************
template<class aDom> struct LoadTest : UtInitObjAnywhere
{
    static constexpr std::chrono::seconds kCleanupWait{15};
    static constexpr std::chrono::seconds kStallTimeout{15};

    enum class Run_ : uint8_t { Success, UserAbort, RandomAbort, TaskFail };
    enum class Kind_ : uint8_t { Ready, Check, Full, Verify };
    enum class Step_ : uint8_t { Sig, Attr, Verify, Distr };
    enum class End_ : uint8_t { Succ, Abort, TaskFail };
    enum class Quo_ : uint8_t { All, Miss, Rand };
    struct SubQuo_ {
        std::array<Quo_, nFileQuo> mode_{};
        std::array<size_t, nFileQuo> miss_{};  // file in this sub that omits a Miss quo
    };

    struct Plan_ {
        Kind_ kind_ = Kind_::Full;
        Step_ failStep_ = Step_::Sig;
        bool useB_ = false;
        bool fail_ = false;
        uint8_t nAttr_ = 0;
        uint8_t failAttr_ = 0;
        uint8_t quo_ = 1;       // bit i: this file sets fileQuo i after sig
        size_t attrBase_ = 0;
        size_t nTask_ = 1;
    };
    struct Done_ {
        size_t file_ = 0;
        Step_ step_ = Step_::Sig;
        size_t attr_ = 0;
        bool ok_ = false;
    };
    using DoneQueue = std::vector<Done_>;

    // One file. Owns its Strand. The dom and the limiter belong to the fixture.
    // build() is the skeleton. grow_() links the rest after sig succeeds.
    class SFile
    {
    public:
        SFile(LoadTest& aUt, size_t aId, size_t aSub, size_t aFile, const Plan_& aPlan);
        SFile(const SFile&) = delete;
        SFile& operator=(const SFile&) = delete;

        [[nodiscard]] bool admitted() const noexcept { return admitted_; }
        [[nodiscard]] bool closed() const noexcept { return closed_; }
        [[nodiscard]] uint8_t quo() const noexcept { return plan_->quo_; }
        [[nodiscard]] size_t left() const noexcept { return plan_->nTask_ - stepped_; }
        [[nodiscard]] bool plannedFail() const noexcept { return plan_->fail_; }
        [[nodiscard]] bool sawFail() const noexcept { return sawFail_; }
        void noteFail() noexcept { sawFail_ = true; }
        [[nodiscard]] bool acceptFail(Step_ aStep, size_t aAttr) const noexcept
        {
            return plan_->fail_ && aStep == plan_->failStep_
                && (aStep != Step_::Attr || aAttr == plan_->failAttr_);
        }

        [[nodiscard]] bool build();
        [[nodiscard]] bool start();
        [[nodiscard]] bool apply(Step_ aStep, size_t aAttr);
        void close();

    private:
        [[nodiscard]] bool grow_();
        [[nodiscard]] bool putQuo_();
        [[nodiscard]] bool linkAttrs_(bool aJoinCloses);
        [[nodiscard]] bool linkVerify_();
        [[nodiscard]] bool linkDistr_(const char* aPrevLeaf);
        void post_(Step_ aStep, size_t aAttr);
        void finish_();

        LoadTest* ut_;
        const Plan_* plan_;  // points at fixture plan_; that vector does not grow after build
        size_t id_;
        size_t sub_;
        size_t file_;
        size_t stepped_ = 0;
        Strand strand_{};
        bool admitted_ = false;
        bool closed_ = false;
        bool grown_ = false;
        bool sawFail_ = false;
    };

    std::shared_ptr<aDom> dom_;
    bool keepDom_ = false;
    MsgCB barHdlr_;

    LoadTest()
    {
        back_ = ObjAnywhere::getObj<LimitThreadBack<ThPoolBack>>();
        done_->reserve(LimitThreadBack<ThPoolBack>::MAX_IN_FLIGHT);
    }

    // Shared with the process. Leave it idle for the next case.
    SPtr<LimitThreadBack<ThPoolBack>> back_;
    std::vector<Plan_> plan_;  // before file_: SFile holds a pointer into this
    std::vector<std::unique_ptr<SFile>> file_;
    std::vector<std::string> attrReady_;
    // Held until the message loop applies them, so abort can stop between tasks.
    // viaMsgSelf only leaves hdlDoneFut; it does not apply the result.
    // Callbacks keep a weak_ptr, so dropping this queue retires them with the fixture.
    std::shared_ptr<DoneQueue> done_ = std::make_shared<DoneQueue>();
    std::vector<size_t> sched_;  // attr index, or idPong_
    std::vector<size_t> lateHeld_;   // attr indexes delivered only after randomAbort
    std::vector<uint8_t> withheld_;  // parallel to attrReady_; 1 = held for after the abort
    std::mt19937 rng_{};
    Run_ runKind_ = Run_::Success;
    size_t idPong_ = 0;
    size_t nMsgPong_ = 0;
    size_t nTaskExpect_ = 0;
    size_t nBarExpect_ = 0;
    size_t nFailPlan_ = 0;
    size_t nFailSig_ = 0;
    std::array<size_t, 4> nKind_{};
    size_t schedAt_ = 0;
    size_t afterAt_ = 0;
    size_t next_ = 0;
    size_t nLive_ = 0;
    size_t nLiveMax_ = 0;
    size_t nClosed_ = 0;
    size_t nAdmitted_ = 0;
    size_t nPost_ = 0;
    size_t nRefuse_ = 0;
    size_t nAdvanced_ = 0;
    size_t nLate_ = 0;
    size_t nGrown_ = 0;
    size_t nSigA_ = 0;
    size_t nSigB_ = 0;
    size_t nPong_ = 0;
    size_t nLocal_ = 0;
    size_t nAbortSent_ = 0;
    size_t nFail_ = 0;
    size_t admittedAtLocal_ = 0;
    size_t abortAfter_ = 0;
    size_t abortDue_ = 0;
    bool sawBuffered_ = false;
    bool sawOuterBlock_ = false;
    bool abortLatched_ = false;
    bool outer_ = false;

    size_t nBar_ = 0;

    // -------------------------------------------------------------------------------------------
    bool okPrev(const std::string& aEN, Domino::SimuEvents aPrev)
    {
        return dom_->setPrev(aEN, aPrev) != Domino::D_EVENT_FAILED_RET;
    }
    bool okPri(const std::string& aEN, EMsgPriority aPri)
    {
        return dom_->setPriority(aEN, aPri) != Domino::D_EVENT_FAILED_RET;
    }
    bool okHdlr(const std::string& aEN, MsgCB aHdlr)
    {
        return dom_->setHdlr(aEN, std::move(aHdlr)) != Domino::D_EVENT_FAILED_RET;
    }
    bool onHdlr(const std::string& aEN) { return okHdlr(aEN, []{}); }
    bool okBar(const std::string& aTrigger)
    {
        return dom_->setLinkedHdlr("[/bar]" + aTrigger, barHdlr_, aTrigger) != Domino::D_EVENT_FAILED_RET;
    }

    [[nodiscard]] static const char* runName(Run_ aRun)
    {
        switch (aRun) {
        case Run_::Success: return "success";
        case Run_::UserAbort: return "userAbort";
        case Run_::RandomAbort: return "randomAbort";
        case Run_::TaskFail: return "taskFailure";
        }
        return "?";
    }
    [[nodiscard]] bool isAbort() const noexcept
    {
        return runKind_ == Run_::UserAbort || runKind_ == Run_::RandomAbort;
    }

    void initDestS()
    {
        ASSERT_TRUE(okPri(enAbortExe, EMsgPri_HIGH));
        ASSERT_TRUE(okPrev(enAbortExe, {{enAbortReq, true}, {enStep_0, true}}));
        ASSERT_TRUE(onHdlr(enAbortExe));

        ASSERT_TRUE(okPrev(enStep_1, {{enSigSwitch, true}, {enStep_0, true}}));
        ASSERT_TRUE(onHdlr(enStep_1));

        ASSERT_TRUE(okPrev(enAllSubDone, {{enStep_0, true}}));
        ASSERT_TRUE(okPrev(enStep_post, {{enAllSubDone, true}}));
        ASSERT_TRUE(onHdlr(enStep_post));

        ASSERT_TRUE(onHdlr(enLogExe));
        ASSERT_TRUE(okPrev(enLogDone, {{enLogExe, true}}));
        ASSERT_TRUE(okBar(enLogDone));

        ASSERT_TRUE(okPrev(enReportExe, {{enLogDone, true}, {enPreCheck, false}}));
        ASSERT_TRUE(onHdlr(enReportExe));
        ASSERT_TRUE(okPrev(enPrecheckReport, {{enLogDone, true}, {enPreCheck, true}}));
        ASSERT_TRUE(onHdlr(enPrecheckReport));

        // succ and the two fail events are separate ANDs. A broken file is not an abort.
        ASSERT_TRUE(okPrev(enSucc, {{enReportExe, true}, {enAbortReq, false}, {enBroken, false}}));
        ASSERT_TRUE(okPrev(enFail, {{enReportExe, true}, {enAbortReq, true}}));
        ASSERT_TRUE(okPrev(enTaskFail, {{enReportExe, true}, {enBroken, true}, {enAbortReq, false}}));

        ASSERT_TRUE(okPrev(enBarAllow, {{enStep_0, true}, {enBarExe, true}}));
        ASSERT_TRUE(okPri(enBarUpdate, EMsgPri_LOW));
        ASSERT_TRUE(okPrev(enBarUpdate, {{enBarAllow, true}, {enBarChanged, true}}));
        ASSERT_TRUE(onHdlr(enBarUpdate));
    }

    // Exe owns the handler. Done is deduced from Exe and carries the bar.
    bool linkExe(const std::string& aExe, const std::string& aDone, Domino::SimuEvents aPrev)
    {
        return okPrev(aExe, std::move(aPrev)) && onHdlr(aExe)
            && okPrev(aDone, {{aExe, true}}) && okBar(aDone);
    }

    void initSubS(size_t aSub)
    {
        const auto enOpen       = enSub(SubStep_0, aSub);
        const auto enCheckExe   = enSub(SubSigExe, aSub);
        const auto enCheckDone  = enSub(SubSigDone, aSub);
        const auto enJudgeExe   = enSub(SubSumFnc, aSub);
        const auto enPrepExe    = enSub(SubPrepExe, aSub);
        const auto enPrepDone   = enSub(SubPrepDone, aSub);
        const auto enAllFileExe = enSub(SubAllFileDone, aSub);
        const auto enSubDone    = enSub(SubStep1_done, aSub);
        const auto enPostExe    = enSub(SubPostExe, aSub);
        const auto enPostDone   = enSub(SubPostDone, aSub);
        const auto enCleanExe   = enSub(SubCleanExe, aSub);
        const auto enCleanDone  = enSub(SubCleanDone, aSub);
        const auto enSaveExe    = enSub(SubSaveExe, aSub);
        const auto enSaveDone   = enSub(SubSaveDone, aSub);
        const auto enSubEnd     = enSub(SubEnd, aSub);

        ASSERT_TRUE(okPrev(enSub(SubStep_fnc, aSub), {{enStep_0, true}}));
        ASSERT_TRUE(onHdlr(enSub(SubStep_fnc, aSub)));
        ASSERT_TRUE(linkExe(enCheckExe, enCheckDone, {{enOpen, true}, {enSub(SubSigReq, aSub), true}}));

        ASSERT_TRUE(okPrev(enJudgeExe, {{enOpen, true}}));
        ASSERT_TRUE(onHdlr(enJudgeExe));
        for (size_t i = 0; i < nFileQuo; ++i)
            ASSERT_TRUE(okPrev(enSub(FileQuoS[i], aSub), {{enJudgeExe, true}}));

        ASSERT_TRUE(linkExe(enPrepExe, enPrepDone, {{enSub(SubPrepReq, aSub), true}}));

        ASSERT_TRUE(okPrev(enAllFileExe, {{enOpen, true}}));
        ASSERT_TRUE(onHdlr(enAllFileExe));
        ASSERT_TRUE(okPrev(enSubDone, {{enAllFileExe, true}}));

        ASSERT_TRUE(linkExe(enPostExe, enPostDone, {{enSubDone, true}}));
        ASSERT_TRUE(linkExe(enCleanExe, enCleanDone, {{enPostDone, true}, {enAllSubDone, true}}));
        ASSERT_TRUE(linkExe(enSaveExe, enSaveDone, {{enStep_post, true}}));

        ASSERT_TRUE(okPrev(enSubEnd, {{enSubDone, true}, {enPostDone, true}, {enCleanDone, true}, {enSaveDone, true}}));

        ASSERT_TRUE(okPrev(enAllSubDone, {{enSubDone, true}}));
        ASSERT_TRUE(okPrev(enStep_post, {{enPostDone, true}}));
        ASSERT_TRUE(okPrev(enReportExe, {{enSubEnd, true}}));
        ASSERT_TRUE(okPrev(enPrecheckReport, {{enSubEnd, true}}));
        ASSERT_TRUE(okPrev(enBarAllow, {{enOpen, true}}));
        if (aSub == 0) {
            ASSERT_TRUE(okPrev(enLogExe, {{enSaveDone, true}}));
        }
    }

    void initTrueEV()
    {
        Domino::SimuEvents boot{{enSigSwitch, true}, {enBarExe, true}, {enStep_0, true}};
        for (size_t sub = 0; sub < nSub; ++sub) {
            boot.emplace(enSub(SubStep_0, sub), true);
            boot.emplace(enSub(SubSigReq, sub), true);
            boot.emplace(enSub(SubPrepReq, sub), true);
        }
        ASSERT_EQ(boot.size(), dom_->setState(boot));
    }

    // About half of seeds. MinPriDom has no rmEv, so it always drops.
    // Own rng: gtest's seed steps by 1 under --gtest_shuffle, so seed&1 would alternate, not stay kept.
    static bool keepDom()
    {
        if constexpr (!CanRmEV<aDom>::value) return false;
        else return std::mt19937(static_cast<uint32_t>(UnitTest::GetInstance()->random_seed()))() & 1u;
    }

    // Four cases share this dom. A run drops only the names it created last time.
    // Attr and quo names follow the plan, so a sibling can leave the same name true.
    void dropBusiness_(aDom& aDom_)
    {
        // evNames() is a snapshot, so removal does not invalidate this loop.
        for (const auto& en : aDom_.evNames()) {
            if (en.compare(0, 7, "[/dest/") == 0 || en.compare(0, 6, "[/bar/") == 0
                || en.compare(0, 6, "[/bar]") == 0) {
                EXPECT_TRUE(aDom_.rmEvOK(en));
            }
        }
    }

    std::shared_ptr<aDom> getDom()
    {
        if (!keepDom()) return std::make_shared<aDom>("load");
        keepDom_ = true;
        auto dom = ObjAnywhere::getObj<aDom>().get();
        soakReuseDom_forUt(*dom);
        if constexpr (CanRmEV<aDom>::value)
            dropBusiness_(*dom);  // this business starts false; other suites' events stay
        return dom;
    }

    Plan_ makePlan_(size_t aSub, size_t aFile, const SubQuo_& aSubQuo)
    {
        Plan_ plan;
        plan.useB_ = (rng_() & 1u) != 0;
        const auto roll = rng_() % 20u;
        if (roll == 0) {
            plan.kind_ = Kind_::Ready;
        } else if (roll < 3) {
            plan.kind_ = Kind_::Check;
            plan.nAttr_ = static_cast<uint8_t>(1u + (rng_() % 4u));
        } else if (roll < 5) {
            plan.kind_ = Kind_::Verify;
            plan.nAttr_ = static_cast<uint8_t>(nAttrInFile);
        } else {
            plan.kind_ = Kind_::Full;
            plan.nAttr_ = static_cast<uint8_t>(nAttrInFile);
        }

        plan.quo_ = 0;
        for (size_t quo = 0; quo < nFileQuo; ++quo) {
            bool on = false;
            switch (aSubQuo.mode_[quo]) {
            case Quo_::All: on = true; break;
            case Quo_::Miss: on = aFile != aSubQuo.miss_[quo]; break;
            case Quo_::Rand: on = (rng_() & 1u) != 0; break;
            }
            if (on)
                plan.quo_ |= static_cast<uint8_t>(1u << quo);
        }

        plan.attrBase_ = attrReady_.size();
        for (uint8_t attr = 0; attr < plan.nAttr_; ++attr)
            attrReady_.push_back(enAttrReady(aSub, aFile, attr));

        plan.nTask_ = 1u + plan.nAttr_;
        if (plan.kind_ == Kind_::Full || plan.kind_ == Kind_::Verify)
            ++plan.nTask_;
        if (plan.kind_ == Kind_::Verify)
            ++plan.nTask_;
        nTaskExpect_ += plan.nTask_;
        nBarExpect_ += plan.nAttr_;
        nBarExpect_ += plan.kind_ == Kind_::Verify ? 2u : 1u;
        ++nKind_[static_cast<size_t>(plan.kind_)];
        return plan;
    }

    // quo0 is true on every file: it opens sumFnc, and sumFnc is a prev of every sub quo.
    // The other five: two true on every file, two one file short, one per file.
    SubQuo_ planSub_(size_t aSub)
    {
        SubQuo_ sub;
        sub.mode_[0] = Quo_::All;
        std::array<Quo_, nFileQuo - 1> rest{
            Quo_::All, Quo_::All, Quo_::Miss, Quo_::Miss, Quo_::Rand};
        std::shuffle(rest.begin(), rest.end(), rng_);
        for (size_t quo = 1; quo < nFileQuo; ++quo)
            sub.mode_[quo] = rest[quo - 1];
        for (size_t quo = 0; quo < nFileQuo; ++quo)
            sub.miss_[quo] = rng_() % nFile(aSub);
        return sub;
    }

    // Hold one attr from each of nLateAttr files. Abort on a task that needs none of them,
    // then apply the attrs. The file may still be unlinked, open, or already closed.
    void holdLate_()
    {
        std::vector<size_t> cand;
        cand.reserve(plan_.size());
        for (size_t i = 0; i < plan_.size(); ++i)
            if (plan_[i].nAttr_ > 0)
                cand.push_back(i);
        std::shuffle(cand.begin(), cand.end(), rng_);
        const size_t n = std::min(nLateAttr, cand.size());
        lateHeld_.reserve(n);
        withheld_.assign(attrReady_.size(), 0);
        size_t blocked = 0;
        for (size_t i = 0; i < n; ++i) {
            auto& plan = plan_[cand[i]];
            const size_t attr = rng_() % plan.nAttr_;
            const size_t id = plan.attrBase_ + attr;
            lateHeld_.push_back(id);
            withheld_[id] = 1;
            blocked += plan.nTask_;
        }
        ASSERT_GT(nTaskExpect_, blocked + 1);
        abortAfter_ = 1 + (rng_() % (nTaskExpect_ - blocked - 1));
    }

    void plantFails_()
    {
        std::vector<size_t> id(nFileAll);
        std::iota(id.begin(), id.end(), 0u);
        std::shuffle(id.begin(), id.end(), rng_);
        nFailPlan_ = std::max<size_t>(1, nFileAll / 50);
        for (size_t i = 0; i < nFailPlan_; ++i) {
            auto& plan = plan_[id[i]];
            plan.fail_ = true;
            struct Choice { Step_ step; uint8_t attr; };
            Choice choice[nAttrInFile + 3];
            size_t n = 0;
            choice[n++] = {Step_::Sig, 0};
            for (uint8_t attr = 0; attr < plan.nAttr_; ++attr)
                choice[n++] = {Step_::Attr, attr};
            if (plan.kind_ == Kind_::Verify)
                choice[n++] = {Step_::Verify, 0};
            if (plan.kind_ == Kind_::Full || plan.kind_ == Kind_::Verify)
                choice[n++] = {Step_::Distr, 0};
            const auto pick = choice[rng_() % n];
            plan.failStep_ = pick.step;
            plan.failAttr_ = pick.attr;
            if (pick.step == Step_::Sig)
                ++nFailSig_;
        }
    }

    void buildPlan_()
    {
        plan_.reserve(nFileAll);
        attrReady_.reserve(nFileAll * nAttrInFile);
        nBarExpect_ = 5u * nSub + 1u;  // each subDest's five Done bars + [/dest/logDone]
        for (size_t sub = 0; sub < nSub; ++sub) {
            const auto subQuo = planSub_(sub);
            for (size_t file = 0; file < nFile(sub); ++file)
                plan_.push_back(makePlan_(sub, file, subQuo));
        }
        if (runKind_ == Run_::TaskFail)
            plantFails_();
        if (runKind_ == Run_::RandomAbort)
            holdLate_();
        idPong_ = attrReady_.size();
        nMsgPong_ = std::max<size_t>(1, attrReady_.size() / 10);
        ASSERT_GT(nTaskExpect_, 1u);
        ASSERT_EQ(nFileAll, plan_.size());
    }

    void drainAll_()
    {
        while (getMsgSelf()->nMsg())
            this->pongMsgSelf_();
    }

    void cleanup_() override
    {
        if (back_)
            back_->outerOverload(false);
        outer_ = false;
        if (back_ && dom_) {
            for (auto& file : file_)
                if (file && !file->closed())
                    file->close();
            drainAll_();
            const auto deadline = std::chrono::steady_clock::now() + kCleanupWait;
            while (back_->nFut() || back_->nBuf()) {
                if (std::chrono::steady_clock::now() >= deadline) {
                    ADD_FAILURE() << "limiter still busy after " << kCleanupWait.count()
                        << "s, nFut=" << back_->nFut() << " nBuf=" << back_->nBuf();
                    break;
                }
                if (back_->hdlDoneFut() == 0 && back_->nFut())
                    timedwait();
                drainAll_();
            }
        }
        done_.reset();
        drainAll_();
        if (dom_)
            soakReleaseDom_forUt(*dom_);  // handlers close over SFile; drop them before the files
        file_.clear();
        if (keepDom_)
            return;
        dom_.reset();
        this->pongMsgSelf_();
        EXPECT_EQ(0u, getMsgSelf()->nMsg());
    }

    void note_(const Done_& aDone)
    {
        auto& file = *file_[aDone.file_];
        if (abortLatched_ || file.closed()) {
            ++nLate_;
            return;
        }
        if (!aDone.ok_) {
            if (!file.acceptFail(aDone.step_, aDone.attr_)) {
                ADD_FAILURE() << "task failed, file=" << aDone.file_;
                return;
            }
            if (nFail_ == 0) {
                if (dom_->setState({{enBroken, true}}) != 1u) {
                    ADD_FAILURE() << "broken did not change";
                    return;
                }
            } else {
                dom_->setState({{enBroken, true}});  // already true: one dest-level flag
            }
            ++nFail_;
            file.noteFail();
            file.close();
            return;
        }
        if (!file.apply(aDone.step_, aDone.attr_)) {
            ADD_FAILURE() << "apply file=" << aDone.file_;
            return;
        }
        ++nAdvanced_;
        if (isAbort() && nAdvanced_ == abortAfter_)  // success and taskFail leave abortAfter_ at 0
            abortLatched_ = true;
    }

    void sendAbort_()
    {
        if (nAbortSent_ == 0) {
            ASSERT_EQ(1u, dom_->setState({{enAbortReq, true}}));
        } else {
            dom_->setState({{enAbortReq, true}});  // already true: the repeat itself is the point
        }
        ++nAbortSent_;
        if (nAbortSent_ < nAbortReq)
            abortDue_ = 1 + (rng_() % 4);  // handlers and in-flight tasks run between repeats
    }

    void takeDone_()
    {
        for (const auto& done : *done_) {
            note_(done);
            if (HasFailure())
                return;
        }
        done_->clear();
        if (abortLatched_ && nAbortSent_ == 0)
            sendAbort_();
    }

    void pumpAbort_()
    {
        if (!abortLatched_ || nAbortSent_ >= nAbortReq)
            return;
        if (abortDue_ > 0) {
            --abortDue_;
            return;
        }
        sendAbort_();
    }

    void admit_()
    {
        while (next_ < nFileAll && !abortLatched_ && !outer_) {
            if (!file_[next_]->start())
                break;
            ++next_;
        }
    }

    // One episode: admitted work continues, a new file is refused, then admission resumes.
    void armOuter_()
    {
        if (outer_ || sawOuterBlock_ || abortLatched_ || next_ >= nFileAll)
            return;
        if (nLive_ < LimitThreadBack<ThPoolBack>::MAX_IN_FLIGHT)
            return;
        back_->outerOverload(true);
        outer_ = true;
    }

    void clearOuter_()
    {
        // A free execution slot, so the refusal is the outer flag and not a full cap.
        if (!outer_ || nLive_ >= LimitThreadBack<ThPoolBack>::MAX_IN_FLIGHT
            || back_->nFut() >= LimitThreadBack<ThPoolBack>::MAX_IN_FLIGHT)
            return;
        if (!abortLatched_ && next_ < nFileAll) {
            if (file_[next_]->start()) {
                ADD_FAILURE() << "admitted during outer overload";
                ++next_;
            } else {
                sawOuterBlock_ = true;
            }
        }
        back_->outerOverload(false);
        outer_ = false;
    }

    // Under queue pressure, cancel admitted files. The first already has a result in done_,
    // so takeDone_() ignores it. This does not claim those files owned the queued tasks.
    void localAbort_()
    {
        if (runKind_ != Run_::UserAbort || nLocal_ == nLocalAbort)
            return;
        if (nLocal_ == 0) {
            for (const auto& done : *done_) {
                auto& file = *file_[done.file_];
                if (!file.admitted() || file.closed())
                    continue;
                file.close();
                ++nLocal_;
                break;
            }
            if (nLocal_ == 0)
                return;
        }
        for (size_t i = 0; i < next_ && nLocal_ < nLocalAbort; ++i) {
            auto& file = *file_[i];
            if (!file.admitted() || file.closed())
                continue;
            file.close();
            ++nLocal_;
        }
        if (nLocal_ == nLocalAbort)
            admittedAtLocal_ = nAdmitted_;
    }

    void chooseAbort_()
    {
        if (runKind_ != Run_::UserAbort)
            return;
        if (abortAfter_ != 0 || nLocal_ != nLocalAbort || nAdmitted_ <= admittedAtLocal_)
            return;
        ASSERT_GT(nLate_, 0u);  // the local cancel already ignored a waiting completion
        size_t remain = 0;
        for (size_t i = 0; i < next_; ++i)
            if (!file_[i]->closed())
                remain += file_[i]->left();
        if (remain == 0)
            return;  // live files are waiting on close; a later admit still has tasks
        abortAfter_ = nAdvanced_ + 1;
        if (remain > 1)
            abortAfter_ += rng_() % (remain - 1);
    }

    // Prime a random half of the attrs. Shuffle the other half with the pongs, so pongs do not
    // pile up in front of the schedule.
    void prime_()
    {
        std::vector<size_t> id;
        id.reserve(attrReady_.size());
        for (size_t i = 0; i < attrReady_.size(); ++i)
            if (i >= withheld_.size() || !withheld_[i])
                id.push_back(i);
        std::shuffle(id.begin(), id.end(), rng_);

        const size_t nPrime = id.size() / 2;
        Domino::SimuEvents waiting;
        for (size_t i = 0; i < nPrime; ++i)
            waiting.emplace(attrReady_[id[i]], true);
        if (!waiting.empty()) {
            ASSERT_EQ(waiting.size(), dom_->setState(waiting));
        }

        sched_.reserve((id.size() - nPrime) + nMsgPong_);
        for (size_t i = nPrime; i < id.size(); ++i)
            sched_.push_back(id[i]);
        sched_.insert(sched_.end(), nMsgPong_, idPong_);
        std::shuffle(sched_.begin(), sched_.end(), rng_);
    }

    void feed_()
    {
        if (runKind_ == Run_::UserAbort && abortLatched_)
            return;
        size_t n = 0;
        while (schedAt_ < sched_.size() && n < nAttrBurst) {
            const auto id = sched_[schedAt_++];
            if (id == idPong_) {
                this->pongMsgSelf_();
                ++nPong_;
            } else {
                ASSERT_EQ(1u, dom_->setState({{attrReady_[id], true}}));
            }
            ++n;
        }
        // Held attr inputs, applied after the abort. The file may still be unlinked, open, or closed.
        if (runKind_ != Run_::RandomAbort || !abortLatched_)
            return;
        while (afterAt_ < lateHeld_.size() && n < nAttrBurst) {
            ASSERT_EQ(1u, dom_->setState({{attrReady_[lateHeld_[afterAt_]], true}}));
            ++afterAt_;
            ++n;
        }
    }

    // nBuf() walks the queue and drops expired tasks. Sample once, before any local abort.
    void noteBuf_()
    {
        if (sawBuffered_)
            return;
        if (back_->nBuf() > 0)
            sawBuffered_ = true;
    }

    void run_(Run_ aRun)
    {
        SCOPED_TRACE(std::string("run=") + runName(aRun));
        runKind_ = aRun;
        ASSERT_TRUE(back_) << "REQ: LimitThreadBack is in ObjAnywhere";
        if (HasFailure())
            return;
        back_->outerOverload(false);
        ASSERT_EQ(0u, back_->nFut());
        ASSERT_EQ(0u, back_->nBuf());
        ASSERT_FALSE(back_->isOverload());
        if (HasFailure())
            return;

        rng_.seed(static_cast<uint32_t>(UnitTest::GetInstance()->random_seed()));

        dom_ = getDom();
        ASSERT_TRUE(dom_) << "REQ: dom is available";
        if (HasFailure())
            return;
        barHdlr_ = [this] {
            ++nBar_;
            if (nBar_ == 1)
                dom_->setState({{enBarChanged, true}});
        };
        buildPlan_();
        if (HasFailure())
            return;
        initDestS();
        if (HasFailure())
            return;
        file_.reserve(nFileAll);
        for (size_t sub = 0, id = 0; sub < nSub; ++sub) {
            initSubS(sub);
            if (HasFailure())
                return;
            for (size_t file = 0; file < nFile(sub); ++file, ++id) {
                file_.push_back(std::make_unique<SFile>(*this, id, sub, file, plan_[id]));
                ASSERT_TRUE(file_.back()->build()) << "build file " << id;
                if (HasFailure())
                    return;
            }
        }
        initTrueEV();
        if (HasFailure())
            return;
        prime_();
        if (HasFailure())
            return;

        // Each completion pings the semaphore. timedwait() drains only 100, so a count of
        // calls trips while those pings are still instant and the pool has not run.
        // Any one counter moving is progress. A sum can hide a drop against a rise.
        auto snap = [this] {
            return std::tuple{
                nClosed_, nAdvanced_, nPost_, nAdmitted_, done_->size(),
                back_->nFut(), back_->nBuf(), getMsgSelf()->nMsg(),
                schedAt_, afterAt_, nLocal_, nAbortSent_, nFail_, nGrown_,
                outer_ ? 1u : 0u, sawOuterBlock_ ? 1u : 0u};
        };
        auto idleSince = std::chrono::steady_clock::now();
        auto mark = snap();
        while (nClosed_ < nFileAll || back_->nFut() || getMsgSelf()->nMsg() || !done_->empty() || outer_
            || (runKind_ != Run_::UserAbort && schedAt_ < sched_.size())
            || (runKind_ == Run_::RandomAbort && afterAt_ < lateHeld_.size())
            || (isAbort() && abortLatched_ && nAbortSent_ < nAbortReq)) {
            const auto now = snap();
            if (now != mark) {
                mark = now;
                idleSince = std::chrono::steady_clock::now();
            } else if (std::chrono::steady_clock::now() - idleSince > kStallTimeout) {
                ADD_FAILURE() << "stall closed=" << nClosed_ << " advanced=" << nAdvanced_
                    << " post=" << nPost_ << " fut=" << back_->nFut()
                    << " buf=" << back_->nBuf()
                    << " msg=" << getMsgSelf()->nMsg() << " sched=" << schedAt_
                    << " after=" << afterAt_
                    << " local=" << nLocal_ << " outer=" << outer_
                    << " grown=" << nGrown_ << " fail=" << nFail_;
                return;
            }

            clearOuter_();
            if (HasFailure())
                return;
            admit_();
            chooseAbort_();
            if (HasFailure())
                return;
            armOuter_();
            feed_();
            if (HasFailure())
                return;

            drainAll_();
            noteBuf_();
            if (back_->hdlDoneFut() == 0 && back_->nFut())
                timedwait();
            drainAll_();  // completions land in done_ and are not applied yet
            if (runKind_ == Run_::UserAbort && sawBuffered_ && !abortLatched_)
                localAbort_();
            takeDone_();
            if (HasFailure())
                return;
            pumpAbort_();
            if (HasFailure())
                return;
        }
    }

    void checkIdle_()
    {
        EXPECT_EQ(nFileAll, nClosed_);
        EXPECT_EQ(0u, nLive_);
        EXPECT_EQ(LimitThreadBack<ThPoolBack>::MAX_IN_FLIGHT, nLiveMax_);
        EXPECT_EQ(0u, back_->nFut());
        EXPECT_EQ(0u, back_->nBuf());
        EXPECT_FALSE(back_->isOverload());
        EXPECT_EQ(0u, getMsgSelf()->nMsg());
        // A closed strand drops the tasks still queued on it, and those have no backFN.
        EXPECT_GE(nPost_, nAdvanced_ + nFail_ + nLate_);
        for (size_t kind = 0; kind < nKind_.size(); ++kind)
            EXPECT_GT(nKind_[kind], 0u) << "kind=" << kind;
    }

    // Outer refusal and a non-empty queue. randomAbort does not call this.
    void checkPressure_()
    {
        EXPECT_TRUE(sawBuffered_);
        EXPECT_TRUE(sawOuterBlock_);
    }

    [[nodiscard]] std::string seedTrace() const
    {
        return "seed=" + std::to_string(UnitTest::GetInstance()->random_seed())
            + (keepDom() ? " keepDom" : " dropDom");
    }

    // run_ failed: stop. Otherwise record the dest result and keep going for the case asserts.
    [[nodiscard]] bool began_(Run_ aRun, End_ aEnd)
    {
        run_(aRun);
        if (HasFailure())
            return false;
        checkEnd(aEnd);
        return true;
    }

    void checkEnd(End_ aEnd)
    {
        EXPECT_EQ(aEnd == End_::Succ, dom_->state(enSucc));
        EXPECT_EQ(aEnd == End_::Abort, dom_->state(enFail));
        EXPECT_EQ(aEnd == End_::TaskFail, dom_->state(enTaskFail));
        if (aEnd == End_::Succ)
            EXPECT_EQ(nBarExpect_, nBar_);
        else
            EXPECT_LT(nBar_, nBarExpect_);
    }

    void checkQuo_()
    {
        for (size_t sub = 0, id = 0; sub < nSub; ++sub) {
            uint8_t all = 0xff;
            bool sawTrue = false;
            bool sawFalse = false;
            for (size_t file = 0; file < nFile(sub); ++file, ++id) {
                all = static_cast<uint8_t>(all & file_[id]->quo());
                for (size_t quo = 0; quo < nFileQuo; ++quo) {
                    const bool on = (file_[id]->quo() & (1u << quo)) != 0;
                    EXPECT_EQ(on, dom_->state(enFile(FileQuoS[quo], sub, file)))
                        << "sub=" << sub << " file=" << file << " quo=" << quo;
                }
            }
            const bool gate = (all & 1u) != 0;
            EXPECT_EQ(gate, dom_->state(enSub(SubSumFnc, sub))) << "sub=" << sub;
            for (size_t quo = 0; quo < nFileQuo; ++quo) {
                // sub quo waits for sumFnc and for every file's own bit.
                const bool on = gate && (all & (1u << quo)) != 0;
                EXPECT_EQ(on, dom_->state(enSub(FileQuoS[quo], sub)))
                    << "sub=" << sub << " quo=" << quo;
                sawTrue = sawTrue || on;
                sawFalse = sawFalse || !on;
            }
            EXPECT_TRUE(sawTrue) << "sub=" << sub;
            EXPECT_TRUE(sawFalse) << "sub=" << sub;
        }
    }

    void checkTaskFiles_()
    {
        size_t nPlanned = 0;
        for (const auto& file : file_) {
            if (file->plannedFail()) {
                EXPECT_TRUE(file->sawFail());
                EXPECT_GT(file->left(), 0u);
                ++nPlanned;
            } else {
                EXPECT_EQ(0u, file->left());
            }
        }
        EXPECT_EQ(nFailPlan_, nPlanned);
        EXPECT_EQ(nFailPlan_, nFail_);
    }
};
using LoadDom = Types<MinPriDom, MaxNofreeDom, MaxDom>;
TYPED_TEST_SUITE(LoadTest, LoadDom);

// ***********************************************************************************************
template<class aDom>
LoadTest<aDom>::SFile::SFile(LoadTest& aUt, size_t aId, size_t aSub, size_t aFile, const Plan_& aPlan)
    : ut_(&aUt)
    , plan_(&aPlan)
    , id_(aId)
    , sub_(aSub)
    , file_(aFile)
{}

template<class aDom>
bool LoadTest<aDom>::SFile::build()
{
    if (!ut_->dom_ || !ut_->barHdlr_)
        return false;

    const auto done = enFile(FileDone, sub_, file_);
    const auto abort = enFile(FileAbort, sub_, file_);
    const auto sigA = enFile(FileSigA, sub_, file_);
    const auto sigB = enFile(FileSigB, sub_, file_);
    const auto prepDone = enSub(SubPrepDone, sub_);
    if (!ut_->okPrev(sigA, {{enFile("open", sub_, file_), true}, {enFile("pickA", sub_, file_), true}, {prepDone, true}})
        || !ut_->okPrev(sigB, {{enFile("open", sub_, file_), true}, {enFile("pickB", sub_, file_), true}, {prepDone, true}}))
        return false;

    if (!ut_->okPri(done, EMsgPri_MIN) || !ut_->okHdlr(done, [this]{ close(); }))
        return false;
    if (!ut_->okPri(abort, EMsgPri_HIGH)
        || !ut_->okPrev(abort, {{enAbortReq, true}, {done, false}})
        || !ut_->okHdlr(abort, [this]{ close(); }))
        return false;

    if (!ut_->okPrev(enSub(SubAllFileDone, sub_), {{done, true}})
        || !ut_->okPrev(enSub(SubSumFnc, sub_), {{enFile(FileQuoS[0], sub_, file_), true}}))
        return false;
    for (size_t quo = 0; quo < nFileQuo; ++quo)
        if (!ut_->okPrev(enSub(FileQuoS[quo], sub_), {{enFile(FileQuoS[quo], sub_, file_), true}}))
            return false;

    if (!ut_->okHdlr(sigA, [this]{
            if (plan_->useB_)
                ADD_FAILURE() << "sigB file ran sigA";
            post_(Step_::Sig, 0);
        })
        || !ut_->okHdlr(sigB, [this]{
            if (!plan_->useB_)
                ADD_FAILURE() << "sigA file ran sigB";
            post_(Step_::Sig, 0);
        }))
        return false;
    return true;
}

template<class aDom>
bool LoadTest<aDom>::SFile::start()
{
    if (!ut_->back_ || admitted_ || closed_)
        return false;
    strand_ = ut_->back_->tryStartStrand();
    if (strand_.invalid())
        return false;
    const auto pick = plan_->useB_ ? enFile("pickB", sub_, file_) : enFile("pickA", sub_, file_);
    if (ut_->dom_->setState({{enFile("open", sub_, file_), true}, {pick, true}}) != 2u) {
        strand_ = {};
        ADD_FAILURE() << "open file " << id_;
        return false;
    }
    admitted_ = true;
    ++ut_->nAdmitted_;
    ++ut_->nLive_;
    if (ut_->nLive_ > ut_->nLiveMax_)
        ut_->nLiveMax_ = ut_->nLive_;
    return true;
}

template<class aDom>
bool LoadTest<aDom>::SFile::apply(Step_ aStep, size_t aAttr)
{
    switch (aStep) {
    case Step_::Sig:
        if (ut_->dom_->setState({{enFile("sigDone", sub_, file_), true}}) != 1u)
            return false;
        if (!grow_())
            return false;
        ++stepped_;
        return true;
    case Step_::Attr:
        if (ut_->dom_->setState({{enAttrDone(sub_, file_, aAttr), true}}) != 1u)
            return false;
        ++stepped_;
        return true;
    case Step_::Verify:
        if (ut_->dom_->setState({{enFile("verifyDone", sub_, file_), true}}) != 1u)
            return false;
        ++stepped_;
        return true;
    case Step_::Distr:
        if (ut_->dom_->setState({
                {enFile("distrDone", sub_, file_), true},
                {enFile(FileDone, sub_, file_), true}}) != 2u)
            return false;
        ++stepped_;
        return true;
    }
    return false;
}

template<class aDom>
bool LoadTest<aDom>::SFile::grow_()
{
    if (grown_ || !putQuo_())
        return false;
    bool ok = false;
    switch (plan_->kind_) {
    case Kind_::Ready:
        if (!ut_->okBar(enFile("settled", sub_, file_)))
            return false;
        ok = ut_->dom_->setState({
            {enFile("settled", sub_, file_), true},
            {enFile(FileDone, sub_, file_), true}}) == 2u;
        break;
    case Kind_::Check:
        ok = linkAttrs_(true);
        break;
    case Kind_::Full:
        ok = linkAttrs_(false) && linkDistr_(FileJoin);
        break;
    case Kind_::Verify:
        ok = linkAttrs_(false) && linkVerify_() && linkDistr_("verifyDone");
        break;
    }
    if (!ok)
        return false;
    grown_ = true;
    ++ut_->nGrown_;
    return true;
}

template<class aDom>
bool LoadTest<aDom>::SFile::putQuo_()
{
    Domino::SimuEvents quo;
    for (size_t i = 0; i < nFileQuo; ++i)
        if (plan_->quo_ & (1u << i))
            quo.emplace(enFile(FileQuoS[i], sub_, file_), true);
    return ut_->dom_->setState(quo) == quo.size();
}

template<class aDom>
bool LoadTest<aDom>::SFile::linkAttrs_(bool aJoinCloses)
{
    const auto sigDone = enFile("sigDone", sub_, file_);
    Domino::SimuEvents joined;
    for (size_t attr = 0; attr < plan_->nAttr_; ++attr) {
        const auto ready = ut_->attrReady_[plan_->attrBase_ + attr];
        if (!ut_->okPrev(enAttr(sub_, file_, attr), {{sigDone, true}, {ready, true}}))
            return false;
        if (!ut_->okHdlr(enAttr(sub_, file_, attr), [this, attr]{ post_(Step_::Attr, attr); }))
            return false;
        const auto done = enAttrDone(sub_, file_, attr);
        joined.emplace(done, true);
        if (!ut_->okBar(done))
            return false;
    }
    const auto join = enFile(FileJoin, sub_, file_);
    if (!ut_->okPrev(join, std::move(joined)))
        return false;
    if (!aJoinCloses)
        return true;
    if (!ut_->okBar(join))
        return false;
    return ut_->okHdlr(join, [this]{ finish_(); });
}

template<class aDom>
bool LoadTest<aDom>::SFile::linkVerify_()
{
    const auto verify = enFile("verify", sub_, file_);
    if (!ut_->okPrev(verify, {{enFile(FileJoin, sub_, file_), true}}))
        return false;
    if (!ut_->okHdlr(verify, [this]{ post_(Step_::Verify, 0); }))
        return false;
    return ut_->okBar(enFile("verifyDone", sub_, file_));
}

template<class aDom>
bool LoadTest<aDom>::SFile::linkDistr_(const char* aPrevLeaf)
{
    const auto distr = enFile(FileDistr, sub_, file_);
    if (!ut_->okPrev(distr, {{enFile(aPrevLeaf, sub_, file_), true}}))
        return false;
    if (!ut_->okHdlr(distr, [this]{ post_(Step_::Distr, 0); }))
        return false;
    return ut_->okBar(enFile("distrDone", sub_, file_));
}

template<class aDom>
void LoadTest<aDom>::SFile::finish_()
{
    if (closed_)
        return;
    const auto done = enFile(FileDone, sub_, file_);
    if (ut_->dom_->state(done))
        return;
    EXPECT_EQ(1u, ut_->dom_->setState({{done, true}}));
}

template<class aDom>
void LoadTest<aDom>::SFile::close()
{
    if (closed_)
        return;
    closed_ = true;
    ++ut_->nClosed_;
    if (admitted_) {
        strand_ = {};
        --ut_->nLive_;
    }
    const auto done = enFile(FileDone, sub_, file_);
    if (ut_->dom_ && !ut_->dom_->state(done)) {
        EXPECT_EQ(1u, ut_->dom_->setState({{done, true}}));
    }
}

template<class aDom>
void LoadTest<aDom>::SFile::post_(Step_ aStep, size_t aAttr)
{
    if (aStep == Step_::Attr) {
        EXPECT_TRUE(ut_->dom_->state(enFile("sigDone", sub_, file_)));
        EXPECT_TRUE(ut_->dom_->state(ut_->attrReady_[plan_->attrBase_ + aAttr]));
    }
    const int ok = acceptFail(aStep, aAttr) ? 0 : 1;
    uint32_t spin = 0;
    if ((ut_->rng_() % kSlowEvery) == 0)
        spin = kSlowSpin;
    // viaMsgSelf: hdlDoneFut must not run this. It only queues the completion.
    // A closed file's strand is already ended, so the submit is refused.
    std::weak_ptr<DoneQueue> slot = ut_->done_;
    const auto id = id_;
    const bool took = strand_.newTaskOK(loadStrandTask_, viaMsgSelf(
            [slot, id, aStep, aAttr](SafePtr<void> aRet) {
                if (auto queue = slot.lock())
                    queue->push_back(Done_{id, aStep, aAttr, static_cast<bool>(aRet)});
            }),
        ok, spin);
    if (!took) {
        ++ut_->nRefuse_;
        if (!ut_->abortLatched_ && !closed_)
            ADD_FAILURE() << "file " << id_ << " lost its strand";
        return;
    }
    if (closed_)
        ADD_FAILURE() << "closed file " << id_ << " accepted a task";
    ++ut_->nPost_;
    if (aStep != Step_::Sig)
        return;
    if (plan_->useB_)
        ++ut_->nSigB_;
    else
        ++ut_->nSigA_;
}

// ***********************************************************************************************
TYPED_TEST(LoadTest, success)
{
    SCOPED_TRACE(this->seedTrace());
    if (!this->began_(LoadTest<TypeParam>::Run_::Success, LoadTest<TypeParam>::End_::Succ))
        return;

    EXPECT_EQ(this->nTaskExpect_, this->nPost_);
    EXPECT_EQ(this->nTaskExpect_, this->nAdvanced_);
    EXPECT_EQ(0u, this->nRefuse_);
    EXPECT_EQ(0u, this->nLate_);
    EXPECT_EQ(0u, this->nFail_);
    EXPECT_EQ(nFileAll, this->nGrown_);
    EXPECT_EQ(nFileAll, this->nSigA_ + this->nSigB_);
    EXPECT_GT(this->nSigA_, 0u);
    EXPECT_GT(this->nSigB_, 0u);
    EXPECT_EQ(nFileAll, this->nAdmitted_);
    EXPECT_EQ(this->nMsgPong_, this->nPong_);
    EXPECT_EQ(this->sched_.size(), this->schedAt_);
    this->checkQuo_();
    this->checkPressure_();
    this->checkIdle_();
}

// ***********************************************************************************************
TYPED_TEST(LoadTest, userAbort)
{
    SCOPED_TRACE(this->seedTrace());
    if (!this->began_(LoadTest<TypeParam>::Run_::UserAbort, LoadTest<TypeParam>::End_::Abort))
        return;

    EXPECT_EQ(this->abortAfter_, this->nAdvanced_);
    EXPECT_EQ(nLocalAbort, this->nLocal_);
    EXPECT_GT(this->nAdmitted_, this->admittedAtLocal_);
    EXPECT_EQ(nAbortReq, this->nAbortSent_);
    EXPECT_EQ(0u, this->nFail_);
    EXPECT_GT(this->nSigA_ + this->nSigB_, 0u);
    this->checkPressure_();
    this->checkIdle_();
}

// ***********************************************************************************************
TYPED_TEST(LoadTest, randomAbort)
{
    SCOPED_TRACE(this->seedTrace());
    if (!this->began_(LoadTest<TypeParam>::Run_::RandomAbort, LoadTest<TypeParam>::End_::Abort))
        return;

    EXPECT_EQ(this->abortAfter_, this->nAdvanced_);
    EXPECT_EQ(0u, this->nLocal_);
    EXPECT_EQ(nAbortReq, this->nAbortSent_);
    EXPECT_EQ(0u, this->nFail_);
    EXPECT_EQ(nLateAttr, this->lateHeld_.size());
    EXPECT_EQ(this->lateHeld_.size(), this->afterAt_);
    EXPECT_EQ(this->nMsgPong_, this->nPong_);
    EXPECT_EQ(this->sched_.size(), this->schedAt_);
    EXPECT_LT(this->nAdvanced_, this->nTaskExpect_);
    this->checkIdle_();
}

// ***********************************************************************************************
TYPED_TEST(LoadTest, taskFailure)
{
    SCOPED_TRACE(this->seedTrace());
    if (!this->began_(LoadTest<TypeParam>::Run_::TaskFail, LoadTest<TypeParam>::End_::TaskFail))
        return;

    this->checkTaskFiles_();
    EXPECT_EQ(nFileAll - this->nFailSig_, this->nGrown_);
    EXPECT_EQ(0u, this->nAbortSent_);
    EXPECT_EQ(0u, this->nLocal_);
    EXPECT_LT(this->nAdvanced_, this->nTaskExpect_);
    EXPECT_EQ(nFileAll, this->nAdmitted_);
    EXPECT_GT(this->nSigA_, 0u);
    EXPECT_GT(this->nSigB_, 0u);
    EXPECT_EQ(this->nMsgPong_, this->nPong_);
    EXPECT_EQ(this->sched_.size(), this->schedAt_);
    this->checkPressure_();
    this->checkIdle_();
}

}  // namespace
