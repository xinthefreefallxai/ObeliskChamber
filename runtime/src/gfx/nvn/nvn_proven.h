// SPDX-License-Identifier: GPL-3.0-or-later
// How far the graphics card really is. After a failed submission the render thread signals the timeline itself, so that nobody waits for ever:
// the value then says nothing about earlier work that may still run. For what must not go before the graphics card is done with it.
#pragma once
#include <algorithm>
#include <cstdint>

namespace nxrt::nvn::be {

class ProvenDone {
public:
    void failed(uint64_t serial) { failed_ = std::max(failed_, serial); }   // before the timeline is signalled for it
    // value: the timeline's. A later submission that finishes proves all that was submitted before it.
    uint64_t done(uint64_t value) {
        if (value > failed_) proven_ = std::max(proven_, value);
        return proven_;
    }

private:
    uint64_t failed_ = 0, proven_ = 0;
};

}  // namespace nxrt::nvn::be
