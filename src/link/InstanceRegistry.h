#pragma once
// =====================================================================================
//  InstanceRegistry (Phase 3, E2): PolyTune instances in the same process find each other.
//
//  Lifetime: the registry is a juce::SharedResourcePointer: created by the first instance,
//  destroyed with the last one (so nothing outlives the plugin binary). Every instance owns one
//  LinkNode (std::shared_ptr) for its whole life; join() puts it in the registry, leave() takes it
//  out. Others only ever hold shared_ptrs to nodes, never to processors.
//
//  Thread safety / lock order (no lock is held while another instance's code runs, except
//  LinkNode::callTarget(), see there):
//   * registry mutex  : the member list and the group states. Leaf lock.
//   * LinkNode::infoMutex: name, colour, group, snapshot pointer. Leaf lock.
//   * LinkNode::targetMutex: held while calling into the node's processor (BATCH APPLY). The
//     processor's destructor takes it to detach, so a call never runs on a dead processor. The
//     callee may lock its own sessionMutex; no code takes a targetMutex while holding a
//     sessionMutex or another targetMutex.
//
//  LINK groups: group 0 = not linked, 1..8 = A..H. A group's shared settings (key, scale, custom
//  notes, chord track, and optionally the speed parameters) live in a versioned GroupState here;
//  each instance's timer publishes its local changes and applies newer ones from the others.
// =====================================================================================
#include <juce_events/juce_events.h>
#include <juce_graphics/juce_graphics.h>
#include "../notes/MatchLead.h"

#include <algorithm>
#include <array>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace polytune::link {

constexpr int kNumGroups = 8;
inline juce::String groupName (int g) { return g <= 0 ? juce::String ("OFF") : juce::String::charToString ((juce::juce_wchar) ('A' + g - 1)); }

// The speed parameters LINK SPEED syncs (parameter ids).
inline const std::array<const char*, 4>& speedParamIds()
{
    static const std::array<const char*, 4> ids { "retune", "humanize", "flexTune", "noteRetune" };
    return ids;
}

// What other instances see of one instance's notes (immutable, shared).
struct PeerSnapshot
{
    uint64_t revision = 0;
    std::vector<polytune::notes::LeadNote> notes;
};

// A preset correction for BATCH APPLY (and the offline batch).
struct BatchPreset
{
    int key = 0;              // 0 = C .. 11 = B
    int scale = 1;            // index into PolyTuneProcessor::scaleNames()
    bool snap = true;         // snap every note's centre onto the scale (vibrato / drift kept)
    float centre = 1.0f;      // Correct Pitch Centre amount 0..1 (when snap is off)
    float drift = 0.0f;       // Correct Pitch Drift amount 0..1
};

// Implemented by the processor: what another instance may ask of it.
struct LinkTarget
{
    virtual ~LinkTarget() = default;
    virtual int applyBatchPreset (const BatchPreset&) = 0;   // returns the number of notes changed
    virtual void refreshSnapshot() = 0;                      // rebuild its PeerSnapshot now
};

class LinkNode
{
public:
    explicit LinkNode (uint64_t id) : id_ (id) {}
    uint64_t id() const noexcept { return id_; }

    // ---- info (any thread) ----
    void setHostName (const juce::String& n) { std::lock_guard<std::mutex> l (infoMutex); hostName_ = n; }
    void setUserName (const juce::String& n) { std::lock_guard<std::mutex> l (infoMutex); userName_ = n; }
    void setColour (juce::Colour c) { std::lock_guard<std::mutex> l (infoMutex); colour_ = c; }
    void setGroup (int g) { std::lock_guard<std::mutex> l (infoMutex); group_ = juce::jlimit (0, kNumGroups, g); }
    juce::String hostName() const { std::lock_guard<std::mutex> l (infoMutex); return hostName_; }
    juce::String userName() const { std::lock_guard<std::mutex> l (infoMutex); return userName_; }
    juce::Colour colour() const { std::lock_guard<std::mutex> l (infoMutex); return colour_; }
    int group() const { std::lock_guard<std::mutex> l (infoMutex); return group_; }
    // The name shown everywhere: the DAW's track name, else the user's, else "PolyTune <n>".
    juce::String displayName() const
    {
        std::lock_guard<std::mutex> l (infoMutex);
        if (hostName_.isNotEmpty()) return hostName_;
        if (userName_.isNotEmpty()) return userName_;
        return "PolyTune " + juce::String ((juce::int64) id_);
    }
    void setSnapshot (std::shared_ptr<const PeerSnapshot> s) { std::lock_guard<std::mutex> l (infoMutex); snapshot_ = std::move (s); }
    std::shared_ptr<const PeerSnapshot> snapshot() const { std::lock_guard<std::mutex> l (infoMutex); return snapshot_; }

    // ---- calls into the owning processor ----
    void attach (LinkTarget* t) { std::lock_guard<std::mutex> l (targetMutex); target_ = t; }
    void detach() { std::lock_guard<std::mutex> l (targetMutex); target_ = nullptr; }
    // Runs fn(target) with the target alive (false if the processor is gone).
    template <typename Fn> bool callTarget (Fn&& fn)
    {
        std::lock_guard<std::mutex> l (targetMutex);
        if (target_ == nullptr) return false;
        fn (*target_);
        return true;
    }

private:
    const uint64_t id_;
    mutable std::mutex infoMutex;
    juce::String hostName_, userName_;
    juce::Colour colour_;
    int group_ = 0;
    std::shared_ptr<const PeerSnapshot> snapshot_;
    std::mutex targetMutex;
    LinkTarget* target_ = nullptr;
};

// The settings a LINK group shares.
struct GroupState
{
    uint64_t version = 0;        // 0 = nobody published yet
    uint64_t source = 0;         // node id of the publisher
    int key = 0, scale = 1;
    std::array<bool, 12> custom {};
    bool hasSpeed = false;
    std::array<float, 4> speed {};
    std::string chords;          // ChordTrack::serialize()
};

class InstanceRegistry
{
public:
    InstanceRegistry() = default;

    std::shared_ptr<LinkNode> join()
    {
        std::lock_guard<std::mutex> l (mutex_);
        auto n = std::make_shared<LinkNode> (++lastId_);
        nodes_.push_back (n);
        return n;
    }
    void leave (const std::shared_ptr<LinkNode>& n)
    {
        std::lock_guard<std::mutex> l (mutex_);
        nodes_.erase (std::remove (nodes_.begin(), nodes_.end(), n), nodes_.end());
    }
    std::vector<std::shared_ptr<LinkNode>> members() const
    {
        std::lock_guard<std::mutex> l (mutex_);
        return nodes_;
    }
    // Members of group g (g > 0), optionally without `except`.
    std::vector<std::shared_ptr<LinkNode>> group (int g, const LinkNode* except = nullptr) const
    {
        std::vector<std::shared_ptr<LinkNode>> out;
        if (g <= 0) return out;
        for (auto& n : members()) if (n.get() != except && n->group() == g) out.push_back (n);
        return out;
    }
    std::shared_ptr<LinkNode> find (uint64_t id) const
    {
        for (auto& n : members()) if (n->id() == id) return n;
        return {};
    }

    GroupState groupState (int g) const
    {
        std::lock_guard<std::mutex> l (mutex_);
        auto it = groups_.find (g);
        return it != groups_.end() ? it->second : GroupState {};
    }
    // Publishes s for group g (version = previous + 1, source = s.source). Returns the version.
    uint64_t publish (int g, GroupState s)
    {
        std::lock_guard<std::mutex> l (mutex_);
        auto& cur = groups_[g];
        s.version = cur.version + 1;
        if (! s.hasSpeed && cur.hasSpeed) { s.hasSpeed = true; s.speed = cur.speed; }   // keep the group's speed values
        cur = std::move (s);
        return cur.version;
    }

private:
    mutable std::mutex mutex_;
    std::vector<std::shared_ptr<LinkNode>> nodes_;
    std::map<int, GroupState> groups_;
    uint64_t lastId_ = 0;
};

} // namespace polytune::link
