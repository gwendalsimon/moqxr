#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "openmoq/publisher/fetch_retention.h"
#include "openmoq/publisher/object_properties.h"

namespace openmoq::publisher::transport {

// A media Object kept to answer FETCH, as it went out on its subgroup stream.
struct RetainedObject {
    std::uint64_t group_id = 0;
    std::uint64_t subgroup_id = 0;
    std::uint64_t object_id = 0;
    std::uint8_t publisher_priority = 128;
    std::vector<ObjectProperty> properties;
    std::vector<std::uint8_t> payload;
};

struct RetainedLocation {
    std::uint64_t group_id = 0;
    std::uint64_t object_id = 0;

    auto operator<=>(const RetainedLocation&) const = default;
};

// The recent media Objects of a publisher session, per track, within the
// window that FetchRetention sets. Whole Groups enter and leave it: a Group
// is served only if the window holds every Object of it that was sent so
// far, so a FETCH never sees a Group with a hole.
//
// - Groups: the Group being published plus the last `groups` complete ones.
// - Duration: the Group being published plus every Group that completed (the
//   track's next Group started) less than `duration` ago.
// - Bytes: the payloads of all tracks stay within `max_bytes`. A new Object
//   that would exceed it evicts Groups across tracks, oldest first by the
//   time their first Object was kept. An Object larger than `max_bytes` on
//   its own is not kept, and neither is the rest of its Group.
//
// Not thread-safe: the session's publishing loop owns it.
class FetchRetentionWindow {
public:
    using Clock = std::chrono::steady_clock;

    explicit FetchRetentionWindow(FetchRetention config = {});

    bool enabled() const { return config_.enabled(); }

    // Records an Object written to its subgroup stream, after expire(now). A
    // track's Groups come in increasing Group ID order; an Object of an older
    // Group than the track's current one, or a second Object with the same ID,
    // is not kept.
    void retain(const std::string& track,
                const RetainedObject& object,
                Clock::time_point now);
    // Evicts the Groups that the duration no longer covers. Call it as time
    // passes even when no Object arrives.
    void expire(Clock::time_point now);
    // Forgets a track, for example once it has ended.
    void drop_track(const std::string& track);

    // The first Object of the oldest kept Group, and the last Object kept.
    std::optional<RetainedLocation> oldest(const std::string& track) const;
    std::optional<RetainedLocation> largest(const std::string& track) const;
    // The kept Objects from `start` up to, but not including, `end`, in
    // ascending order. An `end` Object ID of 0 includes the whole end Group
    // (draft 18 section 10.12).
    std::vector<RetainedLocation> locations(const std::string& track,
                                            RetainedLocation start,
                                            RetainedLocation end) const;
    // The kept Object at `at`, or nullptr. Valid until the next retain(),
    // expire(), or drop_track().
    const RetainedObject* find(const std::string& track, RetainedLocation at) const;

    std::size_t bytes() const { return bytes_; }

private:
    struct Group {
        std::map<std::uint64_t, RetainedObject> objects;
        std::size_t bytes = 0;
        Clock::time_point started{};
        std::optional<Clock::time_point> completed;
    };
    struct Track {
        std::map<std::uint64_t, Group> groups;
        // A Group that lost an Object to the byte bound: the rest of it is
        // not kept either.
        std::optional<std::uint64_t> incomplete_group;
        std::uint64_t current_group = 0;
        bool has_current = false;
    };

    void evict_group(Track& track, std::map<std::uint64_t, Group>::iterator group);
    // Evicts the oldest Group across tracks; false when nothing is left.
    bool evict_oldest();

    FetchRetention config_;
    std::map<std::string, Track> tracks_;
    std::size_t bytes_ = 0;
};

}  // namespace openmoq::publisher::transport
