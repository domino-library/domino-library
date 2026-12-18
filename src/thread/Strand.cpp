/**
 * Copyright 2026 Shi-Zhong Chen
 * Licensed under the PolyForm Small Business License 1.0.0
 * SPDX-License-Identifier: PolyForm-Small-Business-1.0.0
 * https://polyformproject.org/licenses/small-business/1.0.0
 * Required Notice: Copyright 2026 Shi-Zhong Chen
 */
#include "Strand.hpp"

namespace rlib
{
// ***********************************************************************************************
void Strand::endStrand_() noexcept
{
    tasks_.clear();
    if (!invalid())
        hostLink_->host_->rmStrand_();  // --nStrand_
    hostLink_ = nullptr;
}

// ***********************************************************************************************
void Strand::rmTakenTasks_() noexcept
{
    // rm task taken from buf to flight
    while (!tasks_.empty() && !tasks_.front()->entryFN_)
        tasks_.pop_front();
}

// ***********************************************************************************************
Strand& Strand::operator=(Strand&& aSrc) noexcept
{
    if (this != &aSrc) {
        endStrand_();
        hostLink_ = std::move(aSrc.hostLink_);
        tasks_ = std::move(aSrc.tasks_);
    }
    return *this;
}

}  // namespace
