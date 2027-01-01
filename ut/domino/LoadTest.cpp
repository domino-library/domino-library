/**
 * Copyright 2026 Shi-Zhong Chen
 * Licensed under the BSD 3 Clause license
 * SPDX-License-Identifier: BSD-3-Clause
 */
// ***********************************************************************************************
// Why/value:
// * one business under load: one dest, many subDest, many files, many attrs
// * each file owns a Strand on the process-wide LimitThreadBack of that backend
//   . entryFN returns at once; backFN completes it
//   . viaMsgSelf runs the completion later, so it cannot reenter the limiter
// * a file is Ready, Check, Full, or Verify. sigA or sigB runs first
//   . the rest of that file's graph is linked only after sig succeeds
//   . attrs, and then distr / verify, follow from that result
// * one quo aggregate per subDest, as in concludeFnc(): all-in means the files are done
//   after sig; otherwise they take a strand again for the remaining work.
//   . sig releases its strand before that decision, so a 500-file subDest cannot fill the cap of 100
// * one shared file: the first subscriber starts the only task on its own strand; a busy
//   subscriber waits; one subscriber arrives after it is done and is told immediately
// * half of the attr inputs are already waiting; each turn feeds a small shuffled batch, with pongs
//   . attr 0 stays false until its link samples it, so one dep-first survives a slow pool
//   . success must see both orders: input already true when the attr link is made, and the link
//     made while the input is still false
// * an attr task starts only after its sig is done and its own input has arrived
// * a few tasks spin on the worker, so completions are not one length
// * one outer overload: an admitted file keeps running, a new file waits, then admission resumes
//   . success must see that refusal. A free worker can take the next task before harvest, so the queue may stay empty
// * failed is the success run plus one interference, chosen from the seed so repeated
//   runs cover each kind. It sets [/dest/abortReq], which fails the dest and closes every
//   unfinished file. The driver then stops feeding.
//   . buf: its own limiter, queue depth 1..100. A submit refused because that queue is full aborts
//   . abort: a seed-chosen task count aborts, then repeating the event changes nothing
//   . task: that task's entryFN returns failure, and the result aborts
// * MinPriDom always drops its dom; the other two keep it about half the time
// * one soak iteration runs one of the Dom × backend × success/failed cases, chosen by seed % nCase
//   . soak steps the seed by 1, so consecutive repeats cover the table
//   . ordinary UT and CI run the whole table
//   . adding a Dom or backend grows the table; soak still executes one case per iteration
//
// LimitThreadBackTest keeps the contracts this business cannot pin down:
// FIFO across strands, a full buffer, a refusal that leaves the caller's argument,
// move / exception / limiter lifetime. LoadTest runs both MT_ThPoolBack and MT_AsyncBack.
// ***********************************************************************************************
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <iterator>
#include <memory>
#include <random>
#include <string>
#include <tuple>
#include <type_traits>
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
constexpr size_t nFeedLo     = 16;    // one turn. Sig results are applied before the next batch
constexpr size_t nFeedHi     = 64;
constexpr uint32_t kSlowSpin = 20000; // rare worker-side spin, so completions are not one length
constexpr size_t kSlowEvery  = 32;

// dest
const std::string enAbortReq       = "[/dest/abortReq]";
const std::string enShared         = "[/dest/sharedDone]";
const std::string enAbortExe       = "[/dest/abortExe]";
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
const char SubFacts[]      = "facts";  // every file's sig is in; not a quo bit
const char SubComplete[]   = "complete"; // quo0 all true: files finish, no second strand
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
template<class aDom, class aBack> struct LoadTest
{
    static constexpr std::chrono::seconds kCleanupWait{15};
    static constexpr std::chrono::seconds kStallTimeout{15};
    static constexpr size_t lateShare_ = 2;  // this subDest links prep only after the shared file is done

    enum class Hit_ : uint8_t { None, Buf, Abort, Task };
    enum class Kind_ : uint8_t { Ready, Check, Full, Verify };
    enum class Step_ : uint8_t { Sig, Attr, Verify, Distr };
    enum class Quo_ : uint8_t { All, Miss, Rand };
    struct SubQuo_ {
        std::array<Quo_, nFileQuo> mode_{};
        std::array<size_t, nFileQuo> miss_{};
        bool complete_ = false;  // quo0 aggregate: files are done after sig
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

        [[nodiscard]] bool admitted() const noexcept
        {
            return phase_ == Phase_::Sig || phase_ == Phase_::Working;
        }
        [[nodiscard]] bool closed() const noexcept { return phase_ == Phase_::Closed; }
        [[nodiscard]] uint8_t quo() const noexcept { return plan_->quo_; }
        [[nodiscard]] bool acceptFail(Step_ aStep, size_t aAttr) const noexcept
        {
            return plan_->fail_ && aStep == plan_->failStep_
                && (aStep != Step_::Attr || aAttr == plan_->failAttr_);
        }

        [[nodiscard]] bool build();
        enum class Phase_ : uint8_t { Idle, Sig, Waiting, Working, Closed };
        enum class Admit_ : uint8_t { Started, NoSlot, Skip };
        Admit_ start();
        [[nodiscard]] bool apply(Step_ aStep, size_t aAttr);
        void close();

    private:
        void releaseStrand_();
        Admit_ openPhase_();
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
        Strand strand_{};
        Phase_ phase_ = Phase_::Idle;
    };

    std::shared_ptr<aDom> dom_;
    bool keepDom_ = false;
    MsgCB barHdlr_;

    LoadTest()
    {
        auto ms = getMsgSelf();
        pongMsgSelf_ = [ms] { ms->handleAllMsg(); };
        back_ = ObjAnywhere::getObj<LimitThreadBack<aBack>>();
        done_->reserve(back_->nMaxFly());
    }
    ~LoadTest()
    {
        if (isSoak() && Test::HasFailure()) soakReplayAndAbort();  // graph still intact
        cleanup_();
    }

    MsgCB pongMsgSelf_;

    // Shared with the process. Leave it idle for the next case.
    SPtr<LimitThreadBack<aBack>> back_;
    SPtr<LimitThreadBack<aBack>> sharedBack_;  // process limiter, while failed/buf uses its own
    Strand sharedStrand_{};
    std::vector<Plan_> plan_;  // before file_: SFile holds a pointer into this
    std::vector<std::unique_ptr<SFile>> file_;
    std::vector<std::string> attrReady_;
    // Held until the message loop applies them, so abort can stop between tasks.
    // viaMsgSelf only leaves hdlDoneFut; it does not apply the result.
    // Callbacks keep a weak_ptr, so dropping this queue retires them with the fixture.
    std::shared_ptr<DoneQueue> done_ = std::make_shared<DoneQueue>();
    std::vector<size_t> sched_;  // attr index, or idPong_
    std::mt19937 rng_{};
    Hit_ hit_ = Hit_::None;
    size_t idPong_ = 0;
    size_t nMsgPong_ = 0;
    size_t nTaskPlan_ = 0;       // tasks if every file runs to the end
    size_t nBarExpect_ = 0;
    std::array<size_t, 4> nKind_{};
    std::array<uint8_t, nSub> complete_{};  // 1: quo0 all true, no second strand
    size_t schedAt_ = 0;
    size_t nLive_ = 0;     // held strands: admitted files plus the shared file
    size_t nLiveMax_ = 0;
    size_t nClosed_ = 0;
    size_t nAdmitted_ = 0;
    size_t nPost_ = 0;
    size_t nTaskRejected_ = 0;  // newTaskOK returned false: the strand task was not taken
    size_t nTaskApplied_ = 0;    // task results written into the dom
    size_t nLate_ = 0;
    size_t nGrown_ = 0;
    size_t nReleased_ = 0;    // sig done, strand returned, before the subDest decides
    size_t nPhase2_ = 0;
    size_t nPhase2Plan_ = 0;
    size_t nSigA_ = 0;
    size_t nSigB_ = 0;
    size_t nPong_ = 0;
    size_t nSharedPost_ = 0;  // the shared file is downloaded once
    size_t nSharedGot_ = 0;   // subDest preps that waited for the shared file
    size_t nWorkSub_ = 0;     // subDests whose quo0 says there is more work
    size_t nInputFirst_ = 0;  // attr link made while its input was already true
    size_t nDepFirst_ = 0;    // attr link made first; the input arrived later
    size_t abortAfter_ = 0;  // failed/abort: abort once this many task results are written
    size_t nAbortExtra_ = 0; // further setState(abortReq) after the abort-count hit
    size_t nAbortSame_ = 0;  // repeats that left the event unchanged
    size_t nAbortLeft_ = 0;
    size_t abortGap_ = 0;
    bool sawOuterBlock_ = false;
    bool sawBufReject_ = false;  // a live strand was refused because its queue was full
    bool sawTaskFail_ = false;   // the preset entryFN failure came back
    bool abortLatched_ = false;
    bool outer_ = false;
    size_t bufLimit_ = 0;  // failed/buf: queue depth of this run's own limiter, 1..100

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

    void chooseHit_(uint32_t aSeed)
    {
        // Own rng: the case pick is seed % nCase, so seed%3 would pin each failed combo to one hit.
        std::mt19937 rng(aSeed);
        hit_ = static_cast<Hit_>(1u + rng() % 3u);
        if (hit_ == Hit_::Buf)
            bufLimit_ = 1 + static_cast<size_t>(rng() % 100u);
    }
    [[nodiscard]] const char* runName() const
    {
        return hit_ == Hit_::None ? "success" : "failed";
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

        // succ waits for the report and no abort. A task that fails aborts, so there is no
        // separate task-failure result.
        ASSERT_TRUE(okPrev(enSucc, {{enReportExe, true}, {enAbortReq, false}}));
        ASSERT_TRUE(okPrev(enFail, {{enReportExe, true}, {enAbortReq, true}}));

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

    // Prep waits for the request and the shared file. A subDest that finishes after sig
    // never sets the request, so this edge simply does not fire.
    bool linkPrep_(size_t aSub)
    {
        const auto exe = enSub(SubPrepExe, aSub);
        const auto done = enSub(SubPrepDone, aSub);
        return okPrev(exe, {{enSub(SubPrepReq, aSub), true}, {enShared, true}})
            && okHdlr(exe, [this]{ ++nSharedGot_; })
            && okPrev(done, {{exe, true}})
            && okBar(done);
    }

    void initSubS(size_t aSub)
    {
        const auto enOpen       = enSub(SubStep_0, aSub);
        const auto enCheckExe   = enSub(SubSigExe, aSub);
        const auto enCheckDone  = enSub(SubSigDone, aSub);
        const auto enJudgeExe   = enSub(SubSumFnc, aSub);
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

        // Facts, not quo0. The handler reads the quo aggregate and chooses the path.
        ASSERT_TRUE(okPrev(enJudgeExe, {{enSub(SubFacts, aSub), true}}));
        ASSERT_TRUE(okHdlr(enJudgeExe, [this, aSub]{ decide_(aSub); }));
        if (aSub != lateShare_) {
            ASSERT_TRUE(linkPrep_(aSub));
        }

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

    // The cases share this dom. A run drops only the names it created last time.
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
        if (aSubQuo.complete_) {
            plan.kind_ = Kind_::Ready;
            plan.nAttr_ = 0;
        } else if ((aFile % 3u) == 0) {
            plan.kind_ = Kind_::Check;
            plan.nAttr_ = static_cast<uint8_t>(1u + (rng_() % 4u));
        } else if ((aFile % 3u) == 1) {
            plan.kind_ = Kind_::Full;
            plan.nAttr_ = static_cast<uint8_t>(nAttrInFile);
        } else {
            plan.kind_ = Kind_::Verify;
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
        nTaskPlan_ += plan.nTask_;
        nBarExpect_ += plan.nAttr_;
        nBarExpect_ += plan.kind_ == Kind_::Verify ? 2u : 1u;
        ++nKind_[static_cast<size_t>(plan.kind_)];
        if (plan.kind_ != Kind_::Ready)
            ++nPhase2Plan_;
        return plan;
    }

    // quo0 is the concludeFnc() bit. The other five only exercise the AND.
    SubQuo_ planSub_(size_t aSub)
    {
        SubQuo_ sub;
        sub.complete_ = complete_[aSub] != 0;
        sub.mode_[0] = sub.complete_ ? Quo_::All : Quo_::Miss;
        std::array<Quo_, nFileQuo - 1> rest{
            Quo_::All, Quo_::All, Quo_::Miss, Quo_::Miss, Quo_::Rand};
        std::shuffle(rest.begin(), rest.end(), rng_);
        for (size_t quo = 1; quo < nFileQuo; ++quo)
            sub.mode_[quo] = rest[quo - 1];
        for (size_t quo = 0; quo < nFileQuo; ++quo)
            sub.miss_[quo] = rng_() % nFile(aSub);
        return sub;
    }

    // All-in: nothing further. Otherwise files may take a strand again.
    void decide_(size_t aSub)
    {
        const bool done = dom_->state(enSub(FileQuoS[0], aSub));
        EXPECT_EQ(complete_[aSub] != 0, done) << "sub=" << aSub;
        const auto next = done ? SubComplete : SubPrepReq;
        EXPECT_EQ(1u, dom_->setState({{enSub(next, aSub), true}}));
    }

    // Abort once this many task results are written. The same requestAbort_() as a full buffer.
    void armRandomAbort_()
    {
        abortAfter_ = 1 + (rng_() % (nTaskPlan_ - 1));
    }

    // One task returns failure from entryFN. That result aborts, same as the other interferences.
    void armTaskFail_()
    {
        auto& plan = plan_[rng_() % plan_.size()];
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
    }

    void buildPlan_()
    {
        plan_.reserve(nFileAll);
        attrReady_.reserve(nFileAll * nAttrInFile);
        nBarExpect_ = 4u * nSub + 1u;  // check, post, clean, save, plus [/dest/logDone]
        complete_[0] = 0;  // big subDest keeps going, so inputs and sigs interleave
        complete_[1] = 1;  // big subDest is done after sig
        complete_[lateShare_] = 0;
        for (size_t sub = lateShare_ + 1; sub < nSub; ++sub)
            complete_[sub] = (rng_() & 1u) ? 1u : 0u;
        nWorkSub_ = static_cast<size_t>(std::count(complete_.begin(), complete_.end(), 0));
        nBarExpect_ += nWorkSub_;  // prep runs only when quo0 says there is more work
        for (size_t sub = 0; sub < nSub; ++sub) {
            const auto subQuo = planSub_(sub);
            for (size_t file = 0; file < nFile(sub); ++file)
                plan_.push_back(makePlan_(sub, file, subQuo));
        }
        if (hit_ == Hit_::Abort)
            armRandomAbort_();
        else if (hit_ == Hit_::Task)
            armTaskFail_();
        idPong_ = attrReady_.size();
        nMsgPong_ = std::max<size_t>(1, attrReady_.size() / 10);
        ASSERT_GT(nTaskPlan_, 1u);
        ASSERT_EQ(nFileAll, plan_.size());
    }

    void drainAll_()
    {
        while (getMsgSelf()->nMsg())
            this->pongMsgSelf_();
    }

    void cleanup_()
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
        dropShared_();
        done_.reset();
        drainAll_();
        if (dom_)
            soakReleaseDom_forUt(*dom_);  // handlers close over SFile; drop them before the files
        file_.clear();
        if (keepDom_) {
            releaseOwnBack_();
            return;
        }
        dom_.reset();
        this->pongMsgSelf_();
        EXPECT_EQ(0u, getMsgSelf()->nMsg());
        releaseOwnBack_();
    }

    // The buf interference owns a limiter. Drop it after its strands are idle, and point
    // back_ at the process limiter again.
    void releaseOwnBack_()
    {
        if (!sharedBack_)
            return;
        back_ = std::move(sharedBack_);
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
            sawTaskFail_ = true;
            requestAbort_();
            return;
        }
        if (!file.apply(aDone.step_, aDone.attr_)) {
            ADD_FAILURE() << "apply file=" << aDone.file_;
            return;
        }
        ++nTaskApplied_;
        if (abortAfter_ != 0 && nTaskApplied_ == abortAfter_)
            requestAbort_();
    }

    // The abort-count interference sets the event, then repeats it a random 1..4 times.
    void requestAbort_()
    {
        if (abortLatched_)
            return;
        abortLatched_ = true;
        if (!dom_->state(enAbortReq)) {
            EXPECT_EQ(1u, dom_->setState({{enAbortReq, true}}));
        }
        if (hit_ != Hit_::Abort)
            return;
        nAbortExtra_ = 1 + static_cast<size_t>(rng_() % 4u);
        nAbortLeft_ = nAbortExtra_;
        abortGap_ = 1 + static_cast<size_t>(rng_() % 4u);
    }

    void repeatAbort_()
    {
        if (nAbortLeft_ == 0)
            return;
        if (abortGap_ > 0) {
            --abortGap_;
            return;
        }
        const size_t changed = dom_->setState({{enAbortReq, true}}); // already true
        EXPECT_EQ(0u, changed);
        if (changed == 0)
            ++nAbortSame_;
        --nAbortLeft_;
        if (nAbortLeft_ > 0)
            abortGap_ = 1 + static_cast<size_t>(rng_() % 4u);
    }

    void takeDone_()
    {
        for (const auto& done : *done_) {
            note_(done);
            if (Test::HasFailure())
                return;
        }
        done_->clear();
    }

    void admit_()
    {
        for (auto& file : file_) {
            if (abortLatched_ || outer_)
                return;
            if (file->start() == SFile::Admit_::NoSlot)
                return;
        }
    }

    // One episode: admitted work continues, a new file is refused, then admission resumes.
    void armOuter_()
    {
        if (outer_ || sawOuterBlock_ || abortLatched_)
            return;
        if (nLive_ < back_->nMaxFly())
            return;
        back_->outerOverload(true);
        outer_ = true;
    }

    void clearOuter_()
    {
        // A free execution slot, so the refusal is the outer flag and not a full cap.
        if (!outer_ || nLive_ >= back_->nMaxFly()
            || back_->nFut() >= back_->nMaxFly())
            return;
        if (!abortLatched_) {
            for (auto& file : file_) {
                const auto got = file->start();
                if (got == SFile::Admit_::Skip)
                    continue;
                if (got == SFile::Admit_::Started)
                    ADD_FAILURE() << "admitted during outer overload";
                else
                    sawOuterBlock_ = true;
                break;
            }
        }
        back_->outerOverload(false);
        outer_ = false;
    }

    // Prime a random half. Shuffle the other half with the pongs, so pongs do not
    // pile up in front of the schedule. Attr 0 is sub 0 file 0 (Check, at least one
    // attr). It stays off this schedule until linkAttrs_ has sampled it.
    void prime_()
    {
        std::vector<size_t> id;
        id.reserve(attrReady_.size());
        for (size_t i = 1; i < attrReady_.size(); ++i)
            id.push_back(i);
        std::shuffle(id.begin(), id.end(), rng_);

        const size_t nPrime = attrReady_.size() / 2;
        Domino::SimuEvents waiting;
        for (size_t i = 0; i < nPrime; ++i)
            waiting.emplace(attrReady_[id[i]], true);
        if (!waiting.empty()) {
            ASSERT_EQ(waiting.size(), dom_->setState(waiting));
        }

        sched_.reserve((id.size() - nPrime) + nMsgPong_ + 1);
        for (size_t i = nPrime; i < id.size(); ++i)
            sched_.push_back(id[i]);
        sched_.insert(sched_.end(), nMsgPong_, idPong_);
        std::shuffle(sched_.begin(), sched_.end(), rng_);
    }

    void feed_()
    {
        if (abortLatched_)
            return;
        const size_t nTurn = nFeedLo + static_cast<size_t>(rng_() % (nFeedHi - nFeedLo + 1));
        size_t n = 0;
        while (schedAt_ < sched_.size() && n < nTurn) {
            const auto id = sched_[schedAt_++];
            if (id == idPong_) {
                this->pongMsgSelf_();
                ++nPong_;
            } else {
                ASSERT_EQ(1u, dom_->setState({{attrReady_[id], true}}));
            }
            ++n;
            if (abortLatched_)
                return;
        }
    }

    void holdLive_()
    {
        ++nLive_;
        if (nLive_ > nLiveMax_)
            nLiveMax_ = nLive_;
    }

    void dropShared_()
    {
        if (sharedStrand_.invalid())
            return;
        sharedStrand_ = {};
        --nLive_;
    }

    void shareReq_()
    {
        if (nSharedPost_ != 0)
            return;
        sharedStrand_ = back_->tryStartStrand();
        ASSERT_FALSE(sharedStrand_.invalid());
        holdLive_();
        ASSERT_TRUE(sharedStrand_.newTaskOK(loadStrandTask_, viaMsgSelf([this](SafePtr<void> aRet) {
            // The task is posted with a success argument. An empty result is a real failure,
            // and waiting for the stall timeout would hide it.
            ASSERT_TRUE(dom_);
            ASSERT_TRUE(aRet);
            // enShared is already true. Linking now is a subscriber that arrives after it.
            ASSERT_EQ(1u, dom_->setState({{enShared, true}}));
            ASSERT_TRUE(linkPrep_(lateShare_));
            dropShared_();
        }), 1, 0));
        ++nSharedPost_;
    }

    void run_()
    {
        SCOPED_TRACE(std::string("run=") + runName());
        ASSERT_TRUE(back_) << "REQ: LimitThreadBack is in ObjAnywhere";
        if (Test::HasFailure())
            return;
        back_->outerOverload(false);
        ASSERT_EQ(0u, back_->nFut());
        ASSERT_EQ(0u, back_->nBuf());
        ASSERT_FALSE(back_->isOverload());
        if (Test::HasFailure())
            return;

        rng_.seed(static_cast<uint32_t>(UnitTest::GetInstance()->random_seed()));
        if (hit_ == Hit_::Buf) {
            ASSERT_NE(0u, bufLimit_) << "failed/buf chooses its queue depth before run_";
            sharedBack_ = back_;
            back_ = make_ptr<LimitThreadBack<aBack>>(sharedBack_->nMaxFly(), bufLimit_);
            ASSERT_TRUE(back_);
        }

        dom_ = getDom();
        ASSERT_TRUE(dom_) << "REQ: dom is available";
        if (Test::HasFailure())
            return;
        barHdlr_ = [this] {
            ++nBar_;
            if (nBar_ == 1)
                dom_->setState({{enBarChanged, true}});
        };
        buildPlan_();
        if (Test::HasFailure())
            return;
        SCOPED_TRACE("abortAfter=" + std::to_string(abortAfter_));
        initDestS();
        if (Test::HasFailure())
            return;
        file_.reserve(nFileAll);
        for (size_t sub = 0, id = 0; sub < nSub; ++sub) {
            initSubS(sub);
            if (Test::HasFailure())
                return;
            for (size_t file = 0; file < nFile(sub); ++file, ++id) {
                file_.push_back(std::make_unique<SFile>(*this, id, sub, file, plan_[id]));
                ASSERT_TRUE(file_.back()->build()) << "build file " << id;
                if (Test::HasFailure())
                    return;
            }
        }
        initTrueEV();
        if (Test::HasFailure())
            return;
        prime_();
        if (Test::HasFailure())
            return;
        shareReq_();
        shareReq_();  // already started: must not post again
        if (Test::HasFailure())
            return;

        // Each completion pings the semaphore. timedwait() drains only 100, so a count of
        // calls trips while those pings are still instant and the pool has not run.
        // Any one counter moving is progress. A sum can hide a drop against a rise.
        auto snap = [this] {
            return std::tuple{
                nClosed_, nTaskApplied_, nPost_, nAdmitted_, done_->size(),
                back_->nFut(), back_->nBuf(), getMsgSelf()->nMsg(),
                schedAt_, nGrown_, nAbortLeft_,
                outer_ ? 1u : 0u, sawOuterBlock_ ? 1u : 0u};
        };
        auto idleSince = std::chrono::steady_clock::now();
        auto mark = snap();
        while (nClosed_ < nFileAll || back_->nFut() || getMsgSelf()->nMsg() || !done_->empty() || outer_
            || (schedAt_ < sched_.size() && !abortLatched_)
            || nAbortLeft_ > 0) {
            const auto now = snap();
            if (now != mark) {
                mark = now;
                idleSince = std::chrono::steady_clock::now();
            } else if (std::chrono::steady_clock::now() - idleSince > kStallTimeout) {
                ADD_FAILURE() << "stall closed=" << nClosed_ << " taskApplied=" << nTaskApplied_
                    << " post=" << nPost_ << " fut=" << back_->nFut()
                    << " buf=" << back_->nBuf()
                    << " msg=" << getMsgSelf()->nMsg() << " sched=" << schedAt_
                    << " outer=" << outer_
                    << " grown=" << nGrown_;
                return;
            }

            clearOuter_();
            if (Test::HasFailure())
                return;
            admit_();
            armOuter_();
            feed_();
            if (Test::HasFailure())
                return;

            drainAll_();
            if (back_->hdlDoneFut() == 0 && back_->nFut())
                timedwait();
            drainAll_();  // completions land in done_ and are not applied yet
            takeDone_();
            if (Test::HasFailure())
                return;
            repeatAbort_();
        }
    }

    void checkIdle_()
    {
        EXPECT_EQ(nFileAll, nClosed_);
        EXPECT_EQ(0u, nLive_);
        EXPECT_EQ(back_->nMaxFly(), nLiveMax_);
        EXPECT_EQ(0u, back_->nFut());
        EXPECT_EQ(0u, back_->nBuf());
        EXPECT_FALSE(back_->isOverload());
        EXPECT_EQ(0u, getMsgSelf()->nMsg());
        // A closed strand drops the tasks still queued on it, and those have no backFN.
        EXPECT_GE(nPost_, nTaskApplied_ + nLate_);
        for (size_t kind = 0; kind < nKind_.size(); ++kind)
            EXPECT_GT(nKind_[kind], 0u) << "kind=" << kind;
    }

    // success must see the outer refusal. The queue is optional: a free worker drains it before harvest.
    void checkPressure_()
    {
        EXPECT_TRUE(sawOuterBlock_);
    }

    [[nodiscard]] std::string seedTrace() const
    {
        std::string trace = "seed=" + std::to_string(UnitTest::GetInstance()->random_seed())
            + " " + runName()
            + (std::is_same_v<aBack, MT_AsyncBack> ? " MT_AsyncBack" : " MT_ThPoolBack")
            + (keepDom() ? " keepDom" : " dropDom");
        if (hit_ == Hit_::Buf)
            trace += " hit=buf buf=" + std::to_string(bufLimit_);
        else if (hit_ == Hit_::Abort)
            trace += " hit=abort";
        else if (hit_ == Hit_::Task)
            trace += " hit=task";
        return trace;
    }

    // run_ failed: stop. Otherwise record the dest result and keep going for the case asserts.
    [[nodiscard]] bool began_()
    {
        run_();
        if (Test::HasFailure())
            return false;
        checkEnd();
        return true;
    }

    void checkEnd()
    {
        const bool succ = hit_ == Hit_::None;
        EXPECT_EQ(succ, dom_->state(enSucc));
        EXPECT_EQ(!succ, dom_->state(enFail));
        if (succ)
            EXPECT_EQ(nBarExpect_, nBar_);
        else
            EXPECT_LT(nBar_, nBarExpect_);
    }

    void checkHit_()
    {
        if (hit_ == Hit_::Buf) {
            EXPECT_TRUE(sawBufReject_);
        } else if (hit_ == Hit_::Abort) {
            EXPECT_EQ(nTaskApplied_, abortAfter_);
            EXPECT_GT(nAbortExtra_, 0u);
            EXPECT_EQ(nAbortSame_, nAbortExtra_);
            EXPECT_EQ(0u, nAbortLeft_);
        } else if (hit_ == Hit_::Task) {
            EXPECT_TRUE(sawTaskFail_);
        }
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
            EXPECT_TRUE(dom_->state(enSub(SubSumFnc, sub))) << "sub=" << sub;
            EXPECT_EQ(complete_[sub] != 0, dom_->state(enSub(SubComplete, sub))) << "sub=" << sub;
            EXPECT_EQ(complete_[sub] == 0, dom_->state(enSub(SubPrepReq, sub))) << "sub=" << sub;
            EXPECT_EQ(complete_[sub] == 0, dom_->state(enSub(SubPrepDone, sub))) << "sub=" << sub;
            for (size_t quo = 0; quo < nFileQuo; ++quo) {
                const bool on = (all & (1u << quo)) != 0;
                EXPECT_EQ(on, dom_->state(enSub(FileQuoS[quo], sub)))
                    << "sub=" << sub << " quo=" << quo;
                sawTrue = sawTrue || on;
                sawFalse = sawFalse || !on;
            }
            EXPECT_TRUE(sawTrue) << "sub=" << sub;
            EXPECT_TRUE(sawFalse) << "sub=" << sub;
        }
    }

};

// ***********************************************************************************************
template<class aDom, class aBack>
LoadTest<aDom, aBack>::SFile::SFile(LoadTest& aUt, size_t aId, size_t aSub, size_t aFile, const Plan_& aPlan)
    : ut_(&aUt)
    , plan_(&aPlan)
    , id_(aId)
    , sub_(aSub)
    , file_(aFile)
{}

template<class aDom, class aBack>
bool LoadTest<aDom, aBack>::SFile::build()
{
    if (!ut_->dom_ || !ut_->barHdlr_)
        return false;

    const auto done = enFile(FileDone, sub_, file_);
    const auto abort = enFile(FileAbort, sub_, file_);
    const auto sigA = enFile(FileSigA, sub_, file_);
    const auto sigB = enFile(FileSigB, sub_, file_);
    if (!ut_->okPrev(sigA, {{enFile("open", sub_, file_), true}, {enFile("pickA", sub_, file_), true}})
        || !ut_->okPrev(sigB, {{enFile("open", sub_, file_), true}, {enFile("pickB", sub_, file_), true}}))
        return false;

    if (!ut_->okPri(done, EMsgPri_MIN) || !ut_->okHdlr(done, [this]{ close(); }))
        return false;
    if (!ut_->okPri(abort, EMsgPri_HIGH)
        || !ut_->okPrev(abort, {{enAbortReq, true}, {done, false}})
        || !ut_->okHdlr(abort, [this]{ close(); }))
        return false;

    if (!ut_->okPrev(enSub(SubAllFileDone, sub_), {{done, true}})
        || !ut_->okPrev(enSub(SubFacts, sub_), {{enFile("concluded", sub_, file_), true}}))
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
    if (plan_->kind_ == Kind_::Ready) {
        const auto take = enFile("takeGo", sub_, file_);
        if (!ut_->okBar(enFile("settled", sub_, file_))
            || !ut_->okPrev(take, {{enFile("concluded", sub_, file_), true}, {enSub(SubComplete, sub_), true}})
            || !ut_->okHdlr(take, [this]{
                if (phase_ == Phase_::Closed)
                    return;
                ++ut_->nGrown_;
                ut_->dom_->setState({
                    {enFile("settled", sub_, file_), true},
                    {enFile(FileDone, sub_, file_), true}});
            }))
            return false;
    }
    return true;
}

template<class aDom, class aBack>
typename LoadTest<aDom, aBack>::SFile::Admit_ LoadTest<aDom, aBack>::SFile::start()
{
    if (!ut_->back_ || phase_ == Phase_::Closed)
        return Admit_::Skip;
    if (phase_ == Phase_::Idle)
        return openPhase_();
    // SubPrepDone is the shared file plus the request. The request alone does not open phase 2.
    if (phase_ == Phase_::Waiting && ut_->dom_->state(enSub(SubPrepDone, sub_)))
        return openPhase_();
    return Admit_::Skip;
}

template<class aDom, class aBack>
typename LoadTest<aDom, aBack>::SFile::Admit_ LoadTest<aDom, aBack>::SFile::openPhase_()
{
    strand_ = ut_->back_->tryStartStrand();
    if (strand_.invalid())
        return Admit_::NoSlot;
    const bool phase2 = phase_ == Phase_::Waiting;
    ++ut_->nAdmitted_;
    ut_->holdLive_();
    if (!phase2) {
        const auto pick = plan_->useB_ ? enFile("pickB", sub_, file_) : enFile("pickA", sub_, file_);
        if (ut_->dom_->setState({{enFile("open", sub_, file_), true}, {pick, true}}) != 2u) {
            strand_ = {};
            --ut_->nLive_;
            --ut_->nAdmitted_;
            ADD_FAILURE() << "open file " << id_;
            return Admit_::Skip;
        }
        phase_ = Phase_::Sig;
        return Admit_::Started;
    }
    phase_ = Phase_::Working;
    ++ut_->nPhase2_;
    if (!grow_())
        ADD_FAILURE() << "phase2 file " << id_;
    return Admit_::Started;
}

template<class aDom, class aBack>
void LoadTest<aDom, aBack>::SFile::releaseStrand_()
{
    if (phase_ != Phase_::Sig)
        return;
    strand_ = {};
    --ut_->nLive_;
    ++ut_->nReleased_;
    phase_ = Phase_::Waiting;
}

template<class aDom, class aBack>
bool LoadTest<aDom, aBack>::SFile::apply(Step_ aStep, size_t aAttr)
{
    switch (aStep) {
    case Step_::Sig:
        if (ut_->dom_->setState({{enFile("sigDone", sub_, file_), true}}) != 1u)
            return false;
        if (!putQuo_())
            return false;
        releaseStrand_();  // facts are in; the slot is free before the subDest decides
        if (ut_->dom_->setState({{enFile("concluded", sub_, file_), true}}) != 1u)
            return false;
        return true;
    case Step_::Attr:
        return ut_->dom_->setState({{enAttrDone(sub_, file_, aAttr), true}}) == 1u;
    case Step_::Verify:
        return ut_->dom_->setState({{enFile("verifyDone", sub_, file_), true}}) == 1u;
    case Step_::Distr:
        return ut_->dom_->setState({
                {enFile("distrDone", sub_, file_), true},
                {enFile(FileDone, sub_, file_), true}}) == 2u;
    }
    return false;
}

template<class aDom, class aBack>
bool LoadTest<aDom, aBack>::SFile::grow_()
{
    bool ok = false;
    switch (plan_->kind_) {
    case Kind_::Check:
        ok = linkAttrs_(true);
        break;
    case Kind_::Full:
        ok = linkAttrs_(false) && linkDistr_(FileJoin);
        break;
    case Kind_::Verify:
        ok = linkAttrs_(false) && linkVerify_() && linkDistr_("verifyDone");
        break;
    case Kind_::Ready:
        return false;
    }
    if (!ok)
        return false;
    ++ut_->nGrown_;
    return true;
}

template<class aDom, class aBack>
bool LoadTest<aDom, aBack>::SFile::putQuo_()
{
    Domino::SimuEvents quo;
    for (size_t i = 0; i < nFileQuo; ++i)
        if (plan_->quo_ & (1u << i))
            quo.emplace(enFile(FileQuoS[i], sub_, file_), true);
    return ut_->dom_->setState(quo) == quo.size();
}

template<class aDom, class aBack>
bool LoadTest<aDom, aBack>::SFile::linkAttrs_(bool aJoinCloses)
{
    const auto sigDone = enFile("sigDone", sub_, file_);
    Domino::SimuEvents joined;
    for (size_t attr = 0; attr < plan_->nAttr_; ++attr) {
        const auto ready = ut_->attrReady_[plan_->attrBase_ + attr];
        const bool inputFirst = ut_->dom_->state(ready);
        const auto attrEN = enAttr(sub_, file_, attr);
        if (!ut_->okPrev(attrEN, {{sigDone, true}, {ready, true}}))
            return false;
        // sigDone is already true, so this attr is true exactly when its input is.
        EXPECT_EQ(inputFirst, ut_->dom_->state(attrEN));
        if (!ut_->okHdlr(attrEN, [this, attr, inputFirst] {
                if (inputFirst)
                    ++ut_->nInputFirst_;
                else
                    ++ut_->nDepFirst_;
                post_(Step_::Attr, attr);
            }))
            return false;
        // Held out of prime_(). False at the sample above; feed it only after that.
        if (plan_->attrBase_ + attr == 0)
            ut_->sched_.push_back(0);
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

template<class aDom, class aBack>
bool LoadTest<aDom, aBack>::SFile::linkVerify_()
{
    const auto verify = enFile("verify", sub_, file_);
    if (!ut_->okPrev(verify, {{enFile(FileJoin, sub_, file_), true}}))
        return false;
    if (!ut_->okHdlr(verify, [this]{ post_(Step_::Verify, 0); }))
        return false;
    return ut_->okBar(enFile("verifyDone", sub_, file_));
}

template<class aDom, class aBack>
bool LoadTest<aDom, aBack>::SFile::linkDistr_(const char* aPrevLeaf)
{
    const auto distr = enFile(FileDistr, sub_, file_);
    if (!ut_->okPrev(distr, {{enFile(aPrevLeaf, sub_, file_), true}}))
        return false;
    if (!ut_->okHdlr(distr, [this]{ post_(Step_::Distr, 0); }))
        return false;
    return ut_->okBar(enFile("distrDone", sub_, file_));
}

template<class aDom, class aBack>
void LoadTest<aDom, aBack>::SFile::finish_()
{
    if (phase_ == Phase_::Closed)
        return;
    const auto done = enFile(FileDone, sub_, file_);
    if (ut_->dom_->state(done))
        return;
    EXPECT_EQ(1u, ut_->dom_->setState({{done, true}}));
}

template<class aDom, class aBack>
void LoadTest<aDom, aBack>::SFile::close()
{
    if (closed())
        return;
    const bool hold = admitted();
    phase_ = Phase_::Closed;
    ++ut_->nClosed_;
    if (hold) {
        strand_ = {};
        --ut_->nLive_;
    }
    const auto done = enFile(FileDone, sub_, file_);
    if (ut_->dom_ && !ut_->dom_->state(done)) {
        EXPECT_EQ(1u, ut_->dom_->setState({{done, true}}));
    }
}

template<class aDom, class aBack>
void LoadTest<aDom, aBack>::SFile::post_(Step_ aStep, size_t aAttr)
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
    const bool live = !strand_.invalid();
    const bool took = strand_.newTaskOK(loadStrandTask_, viaMsgSelf(
            [slot, id, aStep, aAttr](SafePtr<void> aRet) {
                if (auto queue = slot.lock())
                    queue->push_back(Done_{id, aStep, aAttr, static_cast<bool>(aRet)});
            }),
        ok, spin);
    if (!took) {
        ++ut_->nTaskRejected_;
        // Capacity full ends the live strand. Unharvested overflow can fill that budget while nBuf() is still low.
        if (ut_->hit_ == LoadTest<aDom, aBack>::Hit_::Buf && live && phase_ != Phase_::Closed && !ut_->abortLatched_
            && strand_.invalid()) {
            ut_->sawBufReject_ = true;
            ut_->requestAbort_();
        } else if (!ut_->abortLatched_ && phase_ != Phase_::Closed)
            ADD_FAILURE() << "file " << id_ << " lost its strand";
        return;
    }
    if (phase_ == Phase_::Closed)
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
template<class aDom, class aBack>
void runLoad_(bool aFailed)
{
    LoadTest<aDom, aBack> ut;

    if (aFailed)
        ut.chooseHit_(static_cast<uint32_t>(UnitTest::GetInstance()->random_seed()));
    SCOPED_TRACE(ut.seedTrace());
    if (!ut.began_())
        return;

    if (aFailed) {
        ut.checkHit_();
        EXPECT_LT(ut.nTaskApplied_, ut.nTaskPlan_);
        EXPECT_EQ(1u, ut.nSharedPost_);
        ut.checkIdle_();
        return;
    }

    EXPECT_EQ(ut.nTaskPlan_, ut.nPost_);
    EXPECT_EQ(ut.nTaskPlan_, ut.nTaskApplied_);
    EXPECT_EQ(0u, ut.nTaskRejected_);
    EXPECT_EQ(0u, ut.nLate_);
    EXPECT_EQ(nFileAll, ut.nGrown_);
    EXPECT_EQ(nFileAll, ut.nReleased_);
    EXPECT_EQ(ut.nPhase2Plan_, ut.nPhase2_);
    EXPECT_EQ(nFileAll + ut.nPhase2Plan_, ut.nAdmitted_);
    EXPECT_GT(ut.nSigA_, 0u);
    EXPECT_GT(ut.nSigB_, 0u);
    EXPECT_GT(ut.nInputFirst_, 0u);
    EXPECT_GT(ut.nDepFirst_, 0u);
    EXPECT_EQ(ut.attrReady_.size(), ut.nInputFirst_ + ut.nDepFirst_);
    EXPECT_EQ(ut.nMsgPong_, ut.nPong_);
    EXPECT_EQ(ut.sched_.size(), ut.schedAt_);
    EXPECT_EQ(nFileAll, ut.nSigA_ + ut.nSigB_);
    EXPECT_EQ(1u, ut.nSharedPost_);
    EXPECT_EQ(ut.nWorkSub_, ut.nSharedGot_);
    ut.checkQuo_();
    ut.checkPressure_();
    ut.checkIdle_();
}

using LoadRun_ = void (*)(bool);
constexpr LoadRun_ kLoadRun[] = {
    &runLoad_<MinPriDom, MT_ThPoolBack>,
    &runLoad_<MinPriDom, MT_AsyncBack>,
    &runLoad_<MaxNofreeDom, MT_ThPoolBack>,
    &runLoad_<MaxNofreeDom, MT_AsyncBack>,
    &runLoad_<MaxDom, MT_ThPoolBack>,
    &runLoad_<MaxDom, MT_AsyncBack>,
};

// ***********************************************************************************************
// Soak: one case per iteration. Ordinary UT/CI: the whole table.
// Dom×backend combos, each as success or as failed.
// Failed is the success run plus one interference chosen from the seed.
// Each sets [/dest/abortReq]. Stopping is unfinished work. Cleanup is every file
// closed and the limiter idle.
struct LoadTestRun : UtInitObjAnywhere {};
TEST_F(LoadTestRun, run)
{
    constexpr size_t nCase = std::size(kLoadRun) * 2u;
    const auto seed = static_cast<uint32_t>(UnitTest::GetInstance()->random_seed());
    const size_t first = isSoak() ? seed % nCase : 0;
    const size_t last  = isSoak() ? first + 1 : nCase;
    for (size_t pick = first; pick < last && !HasFailure(); ++pick) {
        SCOPED_TRACE("pick=" + std::to_string(pick));
        kLoadRun[pick % std::size(kLoadRun)](pick >= std::size(kLoadRun));
    }
}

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
struct LoadTestUser : UtInitObjAnywhere {};
using LoadBacks = Types<MT_ThPoolBack, MT_AsyncBack>;
TYPED_TEST_SUITE(LoadTestUser, LoadBacks);

// A handler already posted for owner A submits on A's strand, even if B is admitted before it runs.
TYPED_TEST(LoadTestUser, GOLD_queuedHdlr_keepsTheUserWhoPostedIt)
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
TYPED_TEST(LoadTestUser, GOLD_dropOwner_queuedHdlrDoesNotRun)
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
