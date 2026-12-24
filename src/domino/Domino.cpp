/**
 * Copyright 2018 Nokia. All rights reserved.
 * Copyright 2026 Shi-Zhong Chen
 * Licensed under the BSD 3 Clause license
 * SPDX-License-Identifier: BSD-3-Clause
 */
#include <algorithm>
#include <cctype>
#include <string>

#include "Domino.hpp"

using namespace std;

namespace rlib
{
static const Domino::EVs defaultEvPeers;  // internal use only

// ***********************************************************************************************
void Domino::clearTmp_() noexcept
{
    tmpEvBits_.assign(tmpEvBits_.size(), false);
    tmpEVs_.clear();  // perf: keep capacity
}

// ***********************************************************************************************
// ut=hazardMerge_deduceTime：rare but diamonds-chain may boom-slow
void Domino::deduceStateFrom_(Event aValidEv) noexcept
{
    // Must be empty on entry. A leftover id is treated as a tile whose state just changed.
    tmpStack_.push_back(aValidEv);
    while (!tmpStack_.empty())
    {
        const auto curEV = tmpStack_.back();
        tmpStack_.pop_back();
        HID("(Domino) en=" << evName_(curEV));

        // No prev: keep the current state. An empty list is not "all satisfied".
        if (findPeerEVs(curEV, prev_[true]).empty() && findPeerEVs(curEV, prev_[false]).empty())
            continue;

        // recalc state from predecessors
        if (auto newState = deduceStateSelf_(curEV, true) && deduceStateSelf_(curEV, false);
            pureSetStateOK_(curEV, newState))  // has prev ->state changed
        {
            // propagate to successors
            for (bool branch : {true, false}) {  // search next_[true] & next_[false]
                for (auto&& nextEV : findPeerEVs(curEV, next_[branch])) {
                    tmpStack_.push_back(nextEV);  // dup-deduce is safer (like real domino)
                }
            }
        }
    }
}

// ***********************************************************************************************
bool Domino::deduceStateSelf_(Event aValidEv, bool aPrevType) const noexcept
{
    for (auto&& prevEV : findPeerEVs(aValidEv, prev_[aPrevType]))
        if (states_[prevEV] != aPrevType)
            return false;  // deny by 1 prev
    return true;  // no deny, include no prev
}

// ***********************************************************************************************
void Domino::effect_() noexcept
{
    auto& falseToTrueEVs = tmpEVs_;  // first change this call was from false
    for (auto ev : falseToTrueEVs)   // order no matter: treat all simultaneous
        if (states_[ev])  // net F->T; a later flip does not push again
            effect_(ev);
    clearTmp_();
}

// ***********************************************************************************************
Domino::EvNames Domino::evNames() const noexcept
{
    EvNames names;
    names.reserve(en_ev_.size());
    for (auto&& [name, ev] : en_ev_)
        if (!isRemoved(ev)) names.push_back(name);
    return names;
}

// ***********************************************************************************************
const Domino::EVs& Domino::findPeerEVs(Event aEv, const EvLinks& aLinks) noexcept
{
    return aEv < aLinks.size() ? aLinks[aEv] : defaultEvPeers;
}

// ***********************************************************************************************
Domino::Event Domino::getEventBy(const EvName& aEvName) const noexcept
{
    auto&& en_ev = en_ev_.find(aEvName);
    return en_ev == en_ev_.end()
        ? D_EVENT_FAILED_RET
        : en_ev->second;
}

// ***********************************************************************************************
Domino::Event Domino::newEvent(const EvName& aEvName) noexcept
{
    // - empty: front()/back() is UB. isspace(int) is UB unless the arg is EOF or fits in
    // - unsigned char — a signed char above 127 promotes to a negative int.
    if (!aEvName.empty() &&
        (isspace(static_cast<unsigned char>(aEvName.front())) || isspace(static_cast<unsigned char>(aEvName.back())))
    )
        WRN("(Domino) EvName has leading/trailing whitespace: '" << aEvName << "'");

    // exist?
    auto&& newEv = getEventBy(aEvName);
    if (newEv != D_EVENT_FAILED_RET)
        return newEv;

    // new from rm-ed
    newEv = recycleEv_();
    if (newEv == D_EVENT_FAILED_RET)
        newEv = states_.size();

    HID("(Domino) init new EvName=" << aEvName << ", event=" << newEv);
    en_ev_[aEvName] = newEv;
    if (newEv >= states_.size()) {
        states_.push_back(false);  // create new slot
        ev_en_.emplace_back();  // allocate space
        for (auto& link : prev_) link.emplace_back();
        for (auto& link : next_) link.emplace_back();
    }
    ev_en_[newEv] = aEvName;
#ifdef IN_ALL_UT
    if (newEvHook_forUt)
        newEvHook_forUt(*this, aEvName);
#endif

    return newEv;
}

// ***********************************************************************************************
void Domino::pureRmPeers_(Event aValidEv, const EVs& aPeers, EvLinks& aNeighborLinks) noexcept
{
    for (auto&& peerEv : aPeers)
    {
        if (peerEv >= aNeighborLinks.size())  // not found
            continue;
        auto&& peers = aNeighborLinks[peerEv];
        if (peers.size() <= 1)
            peers.clear();  // erase entire
        else {
            auto&& pos = find(peers.begin(), peers.end(), aValidEv);
            if (pos != peers.end()) {  // swap-erase
                *pos = peers.back();
                peers.pop_back();
            }
        }
    }
}

// ***********************************************************************************************
void Domino::pureRmLink_(Event aValidEv, EvLinks& aMyLinks, EvLinks& aNeighborLinks) noexcept
{
    pureRmPeers_(aValidEv, findPeerEVs(aValidEv, aMyLinks), aNeighborLinks);
    if (aValidEv < aMyLinks.size())
        EVs().swap(aMyLinks[aValidEv]);  // free capacity: a recycled slot must not keep its old fan-in
}

// ***********************************************************************************************
void Domino::pureSetPrev_(Event aValidEv, const SimuEvents& aSimuPrevEvents) noexcept
{
    HID("(Domino) before: nPrev[true]=" << prev_[true].size() << ", nNext[true]=" << next_[true].size()
        << ", nPrev[false]=" << prev_[false].size() << ", nNext[false]=" << next_[false].size());
    for (auto&& [prevEn, state] : aSimuPrevEvents)
    {
        auto&& prevEv = newEvent(prevEn);
        auto&& prevPeers = prev_[state][aValidEv];
        if (find(prevPeers.begin(), prevPeers.end(), prevEv) == prevPeers.end()) {
            prevPeers.push_back(prevEv);
            TRC("(Domino) %s %s %s", prevEn.c_str(),
                state ? "-T->" : "-F->", evName_(aValidEv).c_str());
        }
        auto&& nextPeers = next_[state][prevEv];
        if (find(nextPeers.begin(), nextPeers.end(), aValidEv) == nextPeers.end())
            nextPeers.push_back(aValidEv);
    }
    HID("(Domino) after: nPrev[true]=" << prev_[true].size() << ", nNext[true]=" << next_[true].size()
        << ", nPrev[false]=" << prev_[false].size() << ", nNext[false]=" << next_[false].size());
}

// ***********************************************************************************************
bool Domino::pureSetStateOK_(Event aValidEv, const bool aNewState) noexcept
{
    if (states_[aValidEv] != aNewState)  // change
    {
        auto& changedEVs = tmpEvBits_;
        auto& falseToTrueEVs = tmpEVs_;

        // for CB later
        if (aValidEv >= changedEVs.size())
            changedEVs.resize(states_.size());
        if (!changedEVs[aValidEv]) {
            changedEVs[aValidEv] = true;
            if (!states_[aValidEv])   // only record F->T
                falseToTrueEVs.push_back(aValidEv);
        }

        // set state
        states_[aValidEv] = aNewState;
        TRC("(Domino) %s=%c", evName_(aValidEv).c_str(), aNewState ? 'T' : 'F');
        return true;
    }
    return false;
}

// ***********************************************************************************************
void Domino::rmEv_(Event aValidEv) noexcept
{
    // take next lists (no copy); successors are deduced after links are gone
    EVs trueNextEVs;
    EVs falseNextEVs;
    if (aValidEv < next_[true].size())
        trueNextEVs.swap(next_[true][aValidEv]);
    if (aValidEv < next_[false].size())
        falseNextEVs.swap(next_[false][aValidEv]);
    HID("(Domino) en=" << evName_(aValidEv) << ", nNextT=" << trueNextEVs.size() << ", nNextF=" << falseNextEVs.size());

    // rm link
    pureRmLink_(aValidEv, prev_[true],  next_[true]);
    pureRmLink_(aValidEv, prev_[false], next_[false]);
    pureRmPeers_(aValidEv, trueNextEVs,  prev_[true]);
    pureRmPeers_(aValidEv, falseNextEVs, prev_[false]);

    // - The name must still be in ev_en_: erase() uses it as the key.
    // - Clearing first erases the empty-name tile (an empty name is valid) and leaves this name on the removed slot.
    pureSetStateOK_(aValidEv, false);  // its trace also prints that name
    en_ev_.erase(evName_(aValidEv));
    EvName().swap(ev_en_[aValidEv]);  // free capacity: a recycled slot must not keep its old name buffer
    HID("[Domino] ev=" << aValidEv);

    // deduce impacted; safer to dup-deduce same ev
    for (auto&& nextEV : trueNextEVs)
        deduceStateFrom_(nextEV);
    for (auto&& nextEV : falseNextEVs)
        deduceStateFrom_(nextEV);

    // call hdlr
    effect_();
}

// ***********************************************************************************************
Domino::Event Domino::setPrev(const EvName& aEvName, const SimuEvents& aSimuPrevEvents) noexcept
{
    // - A rejected call must not leave the names it looked up.
    // - The reach below is the graph before this call. prev→target cycles iff that reach contains prev.
    //   . in the reach → reject; an existing tile outside it → accept; a name not in the graph yet → accept (no edge)
    //   . a new target has no outgoing edge, so only the self-loop check can reject it
    //   . every new edge in this call points at the target, so the pre-call reach covers the whole batch
    // - A direct T/F conflict (one prev demanded both true and false) is rejected below.
    //   An indirect T/F contradiction is not a cycle; whyFalse() names the tile that stays false.
    const auto fromEv = getEventBy(aEvName);
    const bool targetIsNew = (fromEv == D_EVENT_FAILED_RET);

    auto& nextableEVs = tmpEvBits_;
    if (!targetIsNew)
    {
        // bitmap is reused; wholly cleared before deduce, so first-change marks start false
        nextableEVs.resize(states_.size());
        auto mark = [&nextableEVs](Event ev) { nextableEVs[ev] = true; };
        mark(fromEv);
        tmpStack_.push_back(fromEv);
        while (!tmpStack_.empty())
        {
            const auto curEv = tmpStack_.back();
            tmpStack_.pop_back();
            for (bool branch : {true, false}) {
                for (auto&& nextEV : findPeerEVs(curEv, next_[branch])) {
                    if (!nextableEVs[nextEV]) {
                        mark(nextEV);  // mark-on-push(than mark-on-pop), avoid dup push & infinite loop
                        tmpStack_.push_back(nextEV);
                    }
                }
            }
        }
    }
    // validate cycle & direct T/F conflict
    for (auto&& [prevEn, state] : aSimuPrevEvents)
    {
        if (prevEn == aEvName)  // self-loop, including a name that does not exist yet
        {
            ERR("(Domino) !!!Failed since invalid EN=" << aEvName << ", or loop to=" << prevEn);
            clearTmp_();
            return D_EVENT_FAILED_RET;
        }
        const auto prevEv = getEventBy(prevEn);
        if (prevEv == D_EVENT_FAILED_RET || targetIsNew)
            continue;
        if (nextableEVs[prevEv])  // prev is downstream of the tile being linked
        {
            ERR("(Domino) !!!Failed since invalid EN=" << aEvName << ", or loop to=" << prevEn);
            clearTmp_();
            return D_EVENT_FAILED_RET;
        }
        auto&& conflictPeers = findPeerEVs(fromEv, prev_[!state]);
        if (find(conflictPeers.begin(), conflictPeers.end(), prevEv) != conflictPeers.end())
        {
            ERR("(Domino) !!!Failed since T/F conflict on prev=" << prevEn << " for " << aEvName);
            clearTmp_();
            return D_EVENT_FAILED_RET;
        }
    }
    clearTmp_();

    // set prev
    const auto linked = newEvent(aEvName);
    pureSetPrev_(linked, aSimuPrevEvents);

    // deduce all impacted
    deduceStateFrom_(linked);

    // call hdlr
    effect_();
    return linked;
}

// ***********************************************************************************************
size_t Domino::setState(const SimuEvents& aSimuEvents) noexcept
{
    // validate
    for (auto&& [en, state] : aSimuEvents)
    {
        const auto ev = getEventBy(en);  // not create new ev if validation fail
        if (ev == D_EVENT_FAILED_RET)
            continue;  // new ev, need to create in next step
        if ((ev < prev_[true].size() && !prev_[true][ev].empty()) || (ev < prev_[false].size() && !prev_[false][ev].empty()))
        {
            ERR("(Domino) refuse since en=" << en << " has prev (avoid break its prev logic)");
            return 0;
        }
    }

    // set ALL state(s) before deduce
    EVs simuEVs;
    simuEVs.reserve(aSimuEvents.size());
    for (auto&& [en, state] : aSimuEvents)
    {
        if (const auto ev = newEvent(en); pureSetStateOK_(ev, state)) {  // real changed
            simuEVs.push_back(ev);  // no dup: map keys unique + pureSetStateOK_
        }
    }

    // deduce next(s)
    for (auto&& curEV : simuEVs) {
        for (bool branch : {true, false}) {
            for (auto&& nextEV : findPeerEVs(curEV, next_[branch])) {
                deduceStateFrom_(nextEV);  // dup-deduce is safer (like real domino)
            }
        }
    }

    // safer to call hdlr(s) after deduce
    effect_();
    return simuEVs.size();  // real changed
}

// ***********************************************************************************************
Domino::EvName Domino::whyFalse(Event aEv) const noexcept
{
    // validate to safe public interface
    if (isRemoved(aEv))
    {
        WRN("(Domino) invalid event=" << aEv);
        return EvName(DOM_RESERVED_EVNAME) + " whyFalse() found nothing";
    }
    if (state(aEv) == true)
    {
        WRN("(Domino) en=" << ev_en_[aEv] << ", state=true");
        return EvName(DOM_RESERVED_EVNAME) + " whyFalse() found nothing";
    }
    HID("(Domino) en=" << ev_en_[aEv]);

    // Requires a DAG: a cycle does not end. A longer T/F contradiction still yields one root.
    WhyStep step{aEv, false, EvName()};
    while (step.resultEN_.empty()) {
        step.whyFlag_ ? whyTrue_ (step) : whyFalse_(step);
    }
    return step.resultEN_;
}
void Domino::whyFalse_(WhyStep& aStep) const noexcept
{
    EVs::const_iterator it;
    // search true prev
    for (auto curEV = aStep.curEV_;; curEV = *it) {
        auto&& prevEVs = findPeerEVs(curEV, prev_[true]);
        it = find_if(prevEVs.begin(), prevEVs.end(),
            [this](auto&& aPrevEV) noexcept { return states_[aPrevEV] == false; });
        if (it == prevEVs.end()) {  // nothing in true-prev
            if (curEV == aStep.curEV_) {
                break;  // try false-prev
            }

            aStep.resultEN_ = evName_(curEV) + "==false";  // found
            HID("(Domino) found false en=" << evName_(curEV) << " from true prevEVs=" << prevEVs.size());
            return;
        }
    }

    // search false prev
    auto&& prevEVs = findPeerEVs(aStep.curEV_, prev_[false]);
    it = find_if(prevEVs.begin(), prevEVs.end(),
        [this](auto&& aPrevEV) noexcept { return states_[aPrevEV] == true; });
    if (it == prevEVs.end()) {  // nothing in false-prev
        HID("(Domino) found true en=" << evName_(aStep.curEV_) << " from false prevEVs=" << prevEVs.size());
        aStep.resultEN_ = evName_(aStep.curEV_) + "==false";
        return;
    }
    // found true-ev in false-prev, next whyTrue_()
    aStep.curEV_ = *it;
    aStep.whyFlag_ = true;
}
void Domino::whyTrue_(WhyStep& aStep) const noexcept
{
    for (;;) {
        auto&&  truePrevEVs = findPeerEVs(aStep.curEV_, prev_[true]);
        auto&& falsePrevEVs = findPeerEVs(aStep.curEV_, prev_[false]);

        HID("(Domino en=" << evName_(aStep.curEV_) << ", nTruePrev=" << truePrevEVs.size()
            << ", nFalsePrev=" << falsePrevEVs.size());
        if (truePrevEVs.size() == 1 && falsePrevEVs.empty()) {
            aStep.curEV_ = *(truePrevEVs.begin());
            continue;
        }
        if (truePrevEVs.empty() && falsePrevEVs.size() == 1) {
            aStep.curEV_ = *(falsePrevEVs.begin());
            aStep.whyFlag_ = false;
            return;  // next whyFalse_()
        }
        // found true-ev with 0-prev/multi-prev, stop here for single root cause
        HID("(Domino) found true en=" << evName_(aStep.curEV_));
        aStep.resultEN_ = evName_(aStep.curEV_) + "==true";
        return;
    }
}

}  // namespace
