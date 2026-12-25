// dcdsp_twin.h: computes left and right once while they are the same.
//
// A mono guitar, and everything behind a neural capture, puts the same bits
// into both channels. A core whose two channel states started equal then gives
// the same bits twice, so the second channel can be a copy.
//
// Real-time safe: a compare per block, and one state copy when the channels
// part. The copy must not allocate: vectors in the state keep the sizes that
// prepare() gave them.
#pragma once

#include <cstring>
#include <vector>

namespace dcdsp {

class TwinChannels {
public:
    /// Call whenever every channel state is put back to the same start.
    void reset() { same_ = true; }

    /// Call with the block's input, before touching a state. True: process
    /// channel 0 only, then call copyOutput. False: process every channel; if
    /// they were the same until now, channel 1 has got its state back.
    template <typename State>
    bool share(std::vector<State>& states, float* const* x, int nch, int frames) {
        if (!same_ || states.size() < 2) return false;
        if (nch == 2 && equalInput(x, frames)) return true;
        states[1] = states[0];
        same_ = false;
        return false;
    }

    static bool equalInput(float* const* x, int frames) {
        return x[0] && x[1] && x[0] != x[1]
            && std::memcmp(x[0], x[1], static_cast<std::size_t>(frames) * sizeof(float)) == 0;
    }

    static void copyOutput(float* const* x, int frames) {
        std::memcpy(x[1], x[0], static_cast<std::size_t>(frames) * sizeof(float));
    }

    bool same() const { return same_; }

private:
    bool same_ = true;
};

} // namespace dcdsp
