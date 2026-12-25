#pragma once

// Lets a control thread move several sources as one step without the audio
// callback ever waiting: while they move, the callback leaves exactly these
// sources out, and the next block after the move plays all of them from the new
// position.
//
// The callback decides once per block, from one atomic number, so either all of
// them are left out or none is. A source that is left out isn't read either, so
// its position stands still.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>

namespace dotcharter
{

class SeekGate
{
public:
    /// What a source carries: the number of the last move it was part of.
    using Ticket = std::atomic<uint32_t>;

    // ---- the audio callback; loads and stores only ----

    /// Around the pull of the sources.
    class Block
    {
    public:
        explicit Block(SeekGate& gate) noexcept : gate_(gate)
        {
            // Odd: a block runs. It may be odd already, when a driver ended the
            // thread in the middle of its last block.
            const auto last = gate_.block_.load(std::memory_order_relaxed);
            gate_.block_.store(last + 1 + last % 2);
            gate_.left_ = gate_.moving_.load();
        }
        ~Block()
        {
            gate_.left_ = 0;
            gate_.block_.store(gate_.block_.load(std::memory_order_relaxed) + 1);
        }
        Block(const Block&) = delete;
        Block& operator=(const Block&) = delete;

    private:
        SeekGate& gate_;
    };

    /// Whether this block leaves out the source with this ticket.
    bool leavesOut(const Ticket& ticket) const noexcept
    {
        return left_ != 0 && ticket.load(std::memory_order_relaxed) == left_;
    }

    // ---- a control thread; one move at a time ----

    /// The number for the next move. Give it to its sources, then close().
    uint32_t nextTicket() noexcept
    {
        // A block that began before the last open() still goes by the old number. New
        // numbers in the middle of it would bring back some of its sources only.
        waitFor(openedIn_);
        if (++last_ == 0) ++last_;
        return last_;
    }

    /// From the next block on the callback leaves these sources out. Returns when
    /// no block that still plays them is running.
    void close(uint32_t ticket) noexcept
    {
        moving_.store(ticket);
        waitFor(block_.load());
    }

    /// From the next block on the callback plays them again.
    void open() noexcept
    {
        moving_.store(0);
        openedIn_ = block_.load();
    }

private:
    /// Until the block with this number is over, if it is one that runs. A callback
    /// that hangs in a driver must not take this thread with it, so the wait has an
    /// end; the sources then move one by one, as with single seeks.
    void waitFor(uint32_t block) const noexcept
    {
        if (block % 2 == 0) return;
        const auto giveUp = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
        while (block_.load() == block && std::chrono::steady_clock::now() < giveUp) std::this_thread::yield();
    }

    std::atomic<uint32_t> moving_{ 0 }, block_{ 0 };
    uint32_t left_ = 0;   ///< audio callback only
    uint32_t last_ = 0, openedIn_ = 0;   ///< control thread only
};

} // namespace dotcharter
