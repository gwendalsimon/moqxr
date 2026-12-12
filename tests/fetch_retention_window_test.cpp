#include "openmoq/publisher/transport/fetch_retention_window.h"

#include <chrono>
#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

namespace {

using openmoq::publisher::FetchRetention;
using openmoq::publisher::ObjectProperty;
using openmoq::publisher::transport::FetchRetentionWindow;
using openmoq::publisher::transport::RetainedLocation;
using openmoq::publisher::transport::RetainedObject;
using Clock = FetchRetentionWindow::Clock;
using std::chrono::milliseconds;

bool expect(bool condition, const std::string& message) {
    if (!condition) std::cerr << "FAIL: " << message << "\n";
    return condition;
}

RetainedObject object(std::uint64_t group, std::uint64_t id, std::size_t bytes) {
    RetainedObject retained;
    retained.group_id = group;
    retained.object_id = id;
    retained.payload.assign(bytes, static_cast<std::uint8_t>(id));
    return retained;
}

bool same(const std::optional<RetainedLocation>& at, std::uint64_t group, std::uint64_t id) {
    return at.has_value() && at->group_id == group && at->object_id == id;
}

}  // namespace

int main() {
    bool ok = true;
    const Clock::time_point t0{};

    // Window 0, the default: nothing is kept.
    {
        FetchRetentionWindow window;
        window.retain("video", object(0, 0, 100), t0);
        ok &= expect(!window.enabled() && window.bytes() == 0 && !window.largest("video"),
                     "a disabled window keeps nothing");
    }

    // Groups: the current Group plus the last N complete ones.
    {
        FetchRetentionWindow window(FetchRetention{.groups = 2});
        for (std::uint64_t group = 0; group < 5; ++group) {
            for (std::uint64_t id = 0; id < 3; ++id) window.retain("video", object(group, id, 10), t0);
        }
        ok &= expect(same(window.oldest("video"), 2, 0), "2 Groups: Group 2 is the oldest kept");
        ok &= expect(same(window.largest("video"), 4, 2), "2 Groups: the last Object sent is the largest");
        ok &= expect(window.bytes() == 90, "2 Groups: three Groups of 30 bytes are kept");
        ok &= expect(window.find("video", {1, 2}) == nullptr, "2 Groups: Group 1 is evicted");
    }

    // Duration: a Group stays for `duration` after the track's next Group starts.
    {
        FetchRetentionWindow window(FetchRetention{.duration = milliseconds(2000)});
        window.retain("video", object(0, 0, 10), t0);
        window.retain("video", object(1, 0, 10), t0 + milliseconds(2000));
        window.expire(t0 + milliseconds(3900));
        ok &= expect(same(window.oldest("video"), 0, 0), "2 s: Group 0 is kept 1.9 s after it completed");
        window.expire(t0 + milliseconds(4100));
        ok &= expect(same(window.oldest("video"), 1, 0), "2 s: Group 0 leaves 2.1 s after it completed");
        window.expire(t0 + milliseconds(60000));
        ok &= expect(same(window.oldest("video"), 1, 0), "2 s: the current Group is never expired");
    }

    // Byte bound across tracks: the oldest Groups go first, and the total
    // never exceeds max_bytes.
    {
        FetchRetentionWindow window(FetchRetention{.groups = 100, .max_bytes = 1000});
        bool bounded = true;
        for (std::uint64_t group = 0; group < 20; ++group) {
            const auto now = t0 + milliseconds(100 * group);
            for (std::uint64_t id = 0; id < 2; ++id) {
                window.retain("video", object(group, id, 100), now);
                window.retain("audio", object(group, id, 20), now);
                bounded &= window.bytes() <= 1000;
            }
        }
        ok &= expect(bounded, "bytes: the total never exceeds max_bytes");
        ok &= expect(same(window.largest("video"), 19, 1) && same(window.largest("audio"), 19, 1),
                     "bytes: the newest Groups of both tracks are kept");
        ok &= expect(window.find("video", {0, 0}) == nullptr && window.find("audio", {0, 0}) == nullptr,
                     "bytes: the oldest Groups of both tracks are evicted");
        ok &= expect(window.locations("video", {0, 0}, {20, 0}).size() % 2 == 0,
                     "bytes: every kept video Group is whole");
    }

    // The bound evicts the Group being published: the rest of it is not kept,
    // and the next Group is kept again.
    {
        FetchRetentionWindow window(FetchRetention{.groups = 4, .max_bytes = 250});
        window.retain("video", object(0, 0, 100), t0);
        window.retain("video", object(0, 1, 100), t0);
        window.retain("video", object(0, 2, 100), t0);
        window.retain("video", object(0, 3, 10), t0);
        ok &= expect(!window.largest("video") && window.bytes() == 0,
                     "bytes: a Group that lost an Object is not kept at all");
        window.retain("video", object(1, 0, 100), t0);
        ok &= expect(same(window.largest("video"), 1, 0), "bytes: the next Group is kept");
    }

    // An Object larger than max_bytes alone: neither it nor the rest of its
    // Group is kept.
    {
        FetchRetentionWindow window(FetchRetention{.groups = 4, .max_bytes = 50});
        window.retain("video", object(0, 0, 10), t0);
        window.retain("video", object(0, 1, 60), t0);
        window.retain("video", object(0, 2, 10), t0);
        ok &= expect(!window.largest("video") && window.bytes() == 0,
                     "bytes: an oversized Object drops its whole Group");
    }

    // Ranges: End is exclusive, and an End Object of 0 covers the whole Group.
    {
        FetchRetentionWindow window(FetchRetention{.groups = 4});
        for (std::uint64_t group = 0; group < 3; ++group) {
            for (std::uint64_t id = 0; id < 3; ++id) window.retain("video", object(group, id, 10), t0);
        }
        ok &= expect(window.locations("video", {0, 1}, {1, 2}).size() == 4,
                     "range {0,1}..{1,2} holds 0/1, 0/2, 1/0, 1/1");
        ok &= expect(window.locations("video", {1, 0}, {1, 0}).size() == 3,
                     "range {1,0}..{1,0} holds the whole Group 1");
        ok &= expect(window.locations("video", {2, 3}, {3, 0}).empty(), "a range past the largest holds nothing");
        ok &= expect(window.locations("audio", {0, 0}, {3, 0}).empty(), "an unknown track holds nothing");
    }

    // Order, duplicates, and what an Object keeps.
    {
        FetchRetentionWindow window(FetchRetention{.groups = 4});
        RetainedObject first = object(5, 0, 10);
        first.subgroup_id = 7;
        first.publisher_priority = 3;
        first.properties = {ObjectProperty{.id = 2, .value = std::uint64_t{9}}};
        window.retain("video", first, t0);
        window.retain("video", object(5, 0, 99), t0);
        window.retain("video", object(4, 0, 10), t0);
        ok &= expect(window.bytes() == 10, "a duplicate Object and an older Group are not kept");
        const RetainedObject* kept = window.find("video", {5, 0});
        ok &= expect(kept != nullptr && kept->subgroup_id == 7 && kept->publisher_priority == 3 &&
                         kept->properties.size() == 1 && kept->payload.size() == 10,
                     "an Object keeps its subgroup, priority, properties, and payload");
        window.drop_track("video");
        ok &= expect(window.bytes() == 0 && !window.largest("video"), "drop_track frees the track's bytes");
    }

    return ok ? 0 : 1;
}
