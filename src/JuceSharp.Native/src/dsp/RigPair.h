// One seat's tone, built once for the guitar and, when a chart sound needs it, a
// second time for the chart sound.
//
// An amp distorts what it hears, so two sounds in one amp change each other, and a
// volume in front of it changes the distortion. With a rig of its own, each sound has
// a volume behind its rig that changes nothing but the loudness.
//
// The second rig is a copy: every edit goes to both, so they have the same nodes with
// the same ids. It is built when the first chart sound is routed to the seat, so
// nobody else pays for it. It then stays, because it may still ring out.
#pragma once

#include "DspChain.h"
#include "DspModuleFactory.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <vector>

namespace dcrig
{

class RigPair
{
public:
    // ---- Audio thread ------------------------------------------------------
    DspChain& guitar() noexcept { return guitar_; }
    /// The chart sound's rig, or null before it is built and its captures are loaded.
    /// Without them, the chart sound would be heard without its amp for that long.
    DspChain* chartRt() noexcept
    {
        if (! ready_.load(std::memory_order_acquire)) return nullptr;
        if (! loadedRt_) loadedRt_ = ! chart_.loadingRt();
        return loadedRt_ ? &chart_ : nullptr;
    }

    // ---- Control threads ---------------------------------------------------
    const DspChain& guitar() const noexcept { return guitar_; }

    void prepare(double sampleRate, int maxBlock, int channels, int deviceBlock)
    {
        std::unique_lock<std::shared_mutex> all(editLock_);
        sampleRate_ = sampleRate; maxBlock_ = maxBlock; channels_ = channels; deviceBlock_ = deviceBlock;
        guitar_.prepare(sampleRate, maxBlock, channels, deviceBlock);
        if (ready_.load(std::memory_order_relaxed)) chart_.prepare(sampleRate, maxBlock, channels, deviceBlock);
    }

    /// Builds the chart sound's rig. If the tone is being changed right now, the end of that change does it.
    void wantChartRig()
    {
        wanted_.store(true, std::memory_order_release);
        buildIfWanted();
    }

    int addNode(std::unique_ptr<DspModule> module, bool bypassed)
    {
        if (module == nullptr) return -1;
        auto copy = wanted_.load(std::memory_order_acquire) ? createModule(module->typeId()) : nullptr;
        std::shared_lock<std::shared_mutex> edit(editLock_);
        std::lock_guard<std::mutex> order(orderLock_);
        const int id = guitar_.addNode(std::move(module), bypassed);
        if (ready_.load(std::memory_order_relaxed) && id >= 0)
        {
            if (copy == nullptr) copy = createModule(typeOf(id).c_str());
            chart_.setNextNodeId(id);
            chart_.addNode(std::move(copy), bypassed);
        }
        return id;
    }

    bool removeNode(int id)                 { return both([&](DspChain& c) { return c.removeNode(id); }); }
    bool moveNode(int id, int index)        { return both([&](DspChain& c) { return c.moveNode(id, index); }); }
    bool setNodeBranch(int id, int branch)  { return both([&](DspChain& c) { return c.setNodeBranch(id, branch); }); }
    bool setNodeLane(int id, int lane)      { return both([&](DspChain& c) { return c.setNodeLane(id, lane); }); }
    bool setLanes(int lanes)                { return both([&](DspChain& c) { return c.setLanes(lanes); }); }
    bool setNodeSidechain(int id, int from) { return both([&](DspChain& c) { return c.setNodeSidechain(id, from); }); }
    bool beginEdit()                        { return both([&](DspChain& c) { return c.beginEdit(); }); }
    bool commitEdit()                       { return both([&](DspChain& c) { return c.commitEdit(); }); }
    bool abortEdit()                        { return both([&](DspChain& c) { return c.abortEdit(); }); }
    void clear()                { both([&](DspChain& c) { c.clear(); return true; }); }
    void setMetering(bool on)   { both([&](DspChain& c) { c.setMetering(on); return true; }); }
    void setBranchPdc(bool on)  { both([&](DspChain& c) { c.setBranchPdc(on); return true; }); }
    void setSpillover(bool on)  { both([&](DspChain& c) { c.setSpillover(on); return true; }); }
    void reapFinishedSpills()   { both([&](DspChain& c) { c.reapFinishedSpills(); return true; }); }

    // Two threads can turn the same knob. Both rigs must end on the same value.
    bool setBypass(int id, bool on)
    { return ordered([&](DspChain& c) { return c.setBypass(id, on); }); }
    bool setParam(int id, const char* param, float v)
    { return ordered([&](DspChain& c) { return c.setParam(id, param, v); }); }
    bool setStringParam(int id, const char* param, const char* v)
    { return ordered([&](DspChain& c) { return c.setStringParam(id, param, v); }); }

    /// Something is loaded when both rigs have it. A tone switch waits for that.
    bool getParam(int id, const char* param, float& out) const
    {
        if (! guitar_.getParam(id, param, out)) return false;
        float chart = 0.0f;
        if (std::strcmp(param, "loading") == 0 && ready_.load(std::memory_order_acquire)
            && chart_.getParam(id, param, chart))
            out = std::max(out, chart);
        return true;
    }

    const DspChain& chartForTest() const noexcept { return chart_; }

    /// The louder of the two rigs, because the user sees one pedal.
    bool getNodeMeter(int id, float& inPeak, float& inRms, float& outPeak, float& outRms) const
    {
        std::shared_lock<std::shared_mutex> edit(editLock_);
        if (! guitar_.getNodeMeter(id, inPeak, inRms, outPeak, outRms)) return false;
        float a = 0.0f, b = 0.0f, c = 0.0f, d = 0.0f;
        if (ready_.load(std::memory_order_relaxed) && chart_.getNodeMeter(id, a, b, c, d))
        {
            inPeak  = std::max(inPeak, a);  inRms  = std::max(inRms, b);
            outPeak = std::max(outPeak, c); outRms = std::max(outRms, d);
        }
        return true;
    }

    int readMeters(float* out, int capacity) const
    {
        std::shared_lock<std::shared_mutex> edit(editLock_);
        const int nodes = guitar_.readMeters(out, capacity);
        if (out == nullptr || capacity <= 0 || ! ready_.load(std::memory_order_relaxed)) return nodes;
        std::vector<float> other((size_t) capacity, 0.0f);
        const int size = std::min(nodes, chart_.readMeters(other.data(), capacity)) * kMeterFloatsPerNode;
        for (int i = 0; i < std::min(size, capacity); ++i) out[i] = std::max(out[i], other[(size_t) i]);
        return nodes;
    }

private:
    template <class Edit> bool both(Edit&& edit)
    {
        bool done;
        {
            std::shared_lock<std::shared_mutex> lock(editLock_);
            done = edit(guitar_);
            if (ready_.load(std::memory_order_relaxed)) edit(chart_);
        }
        buildIfWanted();
        return done;
    }

    template <class Edit> bool ordered(Edit&& edit)
    {
        std::shared_lock<std::shared_mutex> lock(editLock_);
        std::lock_guard<std::mutex> order(orderLock_);
        const bool done = edit(guitar_);
        if (done && ready_.load(std::memory_order_relaxed)) edit(chart_);
        return done;
    }

    std::string typeOf(int id) const
    {
        std::string type;
        guitar_.getNodeTypeId(id, type);
        return type;
    }

    void buildIfWanted()
    {
        if (ready_.load(std::memory_order_acquire) || ! wanted_.load(std::memory_order_acquire)) return;
        std::unique_lock<std::shared_mutex> all(editLock_);
        // The copy needs a finished chain.
        if (ready_.load(std::memory_order_relaxed) || guitar_.editing() || guitar_.lanesOpen()) return;

        if (sampleRate_ > 0.0) chart_.prepare(sampleRate_, maxBlock_, channels_, deviceBlock_);
        std::vector<int> ids((size_t) guitar_.nodeCount());
        guitar_.getNodeIds(ids.data(), (int) ids.size());
        chart_.beginEdit();
        for (int id : ids)
        {
            const std::string type = typeOf(id);
            chart_.setNextNodeId(id);
            chart_.addNode(createModule(type.c_str()), true);
            copyNode(id, type);
        }
        chart_.commitEdit();
        chart_.setMetering(guitar_.metering());
        chart_.setBranchPdc(guitar_.branchPdc());
        chart_.setSpillover(guitar_.spillover());
        ready_.store(true, std::memory_order_release);
    }

    void copyNode(int id, const std::string& type)
    {
        for (const auto& info : moduleCatalogue())
        {
            if (info.id != type) continue;
            std::string text;
            for (const auto& p : info.stringParams)
                if (guitar_.getStringParam(id, p.id.c_str(), text) && ! text.empty())
                    chart_.setStringParam(id, p.id.c_str(), text.c_str());
            float v = 0.0f, now = 0.0f;
            for (const auto& p : info.params)
                if (guitar_.getParam(id, p.id.c_str(), v)
                    && ! (chart_.getParam(id, p.id.c_str(), now) && now == v))
                    chart_.setParam(id, p.id.c_str(), v);
        }
        int n = 0;
        if (guitar_.getNodeBranch(id, n) && n != 0) chart_.setNodeBranch(id, n);
        if (guitar_.getNodeSidechain(id, n) && n != 0) chart_.setNodeSidechain(id, n);
        bool bypassed = false;
        if (guitar_.getBypass(id, bypassed)) chart_.setBypass(id, bypassed);
    }

    DspChain guitar_;
    DspChain chart_;
    std::atomic<bool> wanted_ { false };
    std::atomic<bool> ready_  { false };
    bool loadedRt_ = false;     // audio thread
    /// Edits hold it together, building the copy holds it alone. Never taken on the audio thread.
    mutable std::shared_mutex editLock_;
    std::mutex orderLock_;
    double sampleRate_ = 0.0;
    int maxBlock_ = 0, channels_ = 0, deviceBlock_ = 0;
};

} // namespace dcrig
