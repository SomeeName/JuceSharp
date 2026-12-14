#pragma once

// Run a callable on ANOTHER thread through a C-style "call this function with
// this pointer and wait for it" primitive, and give its result to the caller.
// In the product the primitive is juce::MessageManager::callFunctionOnMessageThread
// (JuceHost::callSync in dotcharter_audio.cpp); the RT gate hands it a plain
// worker thread.
//
// THE CALLABLE'S EXCEPTION BELONGS TO THE CALLER. The bodies run this way are
// hosted-plugin calls (prepareToPlay, getStateInformation, a VST3 load), and a
// third-party plugin can throw out of any of them. The trampoline catches
// everything, carries it back as an exception_ptr and rethrows it on the calling
// thread once `post` returns, where the export's guard() turns it into a status.
// Nothing unwinds out of the trampoline into the other thread's dispatch loop.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <type_traits>
#include <utility>

namespace dcsync {

/// The primitive's function shape: juce::MessageManager::MessageCallbackFunction.
using Trampoline = void* (*)(void*);

/// Runs `f` through `post(trampoline, user)`, which must call
/// `trampoline(user)` exactly once on its thread before returning. Returns what
/// `f` returned (a default-constructed result when `post` never ran it, which is
/// what the message thread's "could not post" case has always produced) and
/// rethrows on the calling thread whatever `f` threw.
template <class F, class Post>
auto callThroughTrampoline(F&& f, Post&& post) -> std::invoke_result_t<F>
{
    using R  = std::invoke_result_t<F>;
    using Fn = std::remove_reference_t<F>;
    struct Call
    {
        Fn*                                                fn = nullptr;
        std::conditional_t<std::is_void_v<R>, char, R>     result {};
        std::exception_ptr                                 failure;
    };

    Call call;
    call.fn = std::addressof(f);
    Trampoline trampoline = [](void* user) -> void*
    {
        auto* c = static_cast<Call*>(user);
        try
        {
            if constexpr (std::is_void_v<R>) (*c->fn)();
            else                             c->result = (*c->fn)();
        }
        catch (...)
        {
            c->failure = std::current_exception();
        }
        return nullptr;
    };
    post(trampoline, static_cast<void*>(&call));

    if (call.failure) std::rethrow_exception(call.failure);
    if constexpr (! std::is_void_v<R>) return std::move(call.result);
}

// ---------------------------------------------------------------------------
// A call the caller may stop waiting for (DotCharter #1340).
//
// callThroughTrampoline waits as long as the other thread takes. That is right
// for a plugin call, and wrong for a call into an audio DRIVER that can block
// for ever: an ASIO driver whose hardware was just unplugged can hang inside
// its own init, and every later message-thread call then queues behind it.
//
// callBounded posts `f` WITHOUT blocking (`post` must queue the job and return
// at once, like juce::MessageManager::callAsync) and waits at most `deadline`.
//
// - Everything the job touches lives in a shared block the job owns a copy of,
//   so a caller that gave up and returned leaves nothing dangling. `f` is moved
//   into that block: capture BY VALUE.
// - A job that has not started when the caller gives up is marked abandoned
//   and does nothing when it finally runs.
// - `busy` stays set from the post until the job has finished or been skipped.
//   A second call that finds it set is refused at once (Outcome::Busy) instead
//   of queueing behind the stuck one. Keep one `busy` flag per kind of call.
// ---------------------------------------------------------------------------
enum class BoundedOutcome
{
    Ran,       // the job ran to the end; `value` holds what it returned
    TimedOut,  // the deadline passed; the job is stuck, or will be skipped
    Busy,      // an earlier call of this kind has not finished; nothing posted
    NotPosted  // `post` threw; nothing will run
};

template <class R>
struct BoundedResult
{
    BoundedOutcome   outcome = BoundedOutcome::NotPosted;
    std::optional<R> value;
    /// How long the job had been running when the caller gave up; -1 when it
    /// had not started yet (it will be skipped). Only set for TimedOut.
    long long        startedMsAgo = -1;
};

template <class F, class Post>
auto callBounded(F f, Post&& post, std::chrono::milliseconds deadline, std::atomic<bool>& busy)
    -> BoundedResult<std::invoke_result_t<F&>>
{
    using R     = std::invoke_result_t<F&>;
    using Clock = std::chrono::steady_clock;
    static_assert(! std::is_void_v<R>, "callBounded needs a job that returns its result");

    BoundedResult<R> out;
    bool expected = false;
    if (! busy.compare_exchange_strong(expected, true))
    {
        out.outcome = BoundedOutcome::Busy;
        return out;
    }

    struct Shared
    {
        explicit Shared(F&& fn) : job(std::move(fn)) {}
        F                       job;
        std::mutex              m;
        std::condition_variable cv;
        bool                    started   = false;
        bool                    done      = false;
        bool                    abandoned = false;
        Clock::time_point       startedAt {};
        std::optional<R>        result;
        std::exception_ptr      failure;
    };
    auto shared = std::make_shared<Shared>(std::move(f));
    std::atomic<bool>* busyFlag = &busy; // the flag must outlive every job: make it static

    std::function<void()> job = [shared, busyFlag]
    {
        {
            std::lock_guard<std::mutex> lk(shared->m);
            if (shared->abandoned)
            {
                shared->done = true;
                busyFlag->store(false);
                return;
            }
            shared->started   = true;
            shared->startedAt = Clock::now();
        }
        std::optional<R>   r;
        std::exception_ptr failure;
        try { r.emplace(shared->job()); }
        catch (...) { failure = std::current_exception(); }
        {
            std::lock_guard<std::mutex> lk(shared->m);
            shared->result  = std::move(r);
            shared->failure = failure;
            shared->done    = true;
        }
        shared->cv.notify_all();
        busyFlag->store(false);
    };

    try { post(std::move(job)); }
    catch (...)
    {
        busy.store(false);
        return out; // NotPosted
    }

    std::unique_lock<std::mutex> lk(shared->m);
    if (! shared->cv.wait_for(lk, deadline, [&] { return shared->done; }))
    {
        out.outcome = BoundedOutcome::TimedOut;
        if (shared->started)
            out.startedMsAgo = (long long) std::chrono::duration_cast<std::chrono::milliseconds>(
                                   Clock::now() - shared->startedAt).count();
        else
            shared->abandoned = true;
        return out;
    }
    if (shared->failure) std::rethrow_exception(shared->failure);
    out.outcome = BoundedOutcome::Ran;
    out.value   = std::move(shared->result);
    return out;
}

} // namespace dcsync
