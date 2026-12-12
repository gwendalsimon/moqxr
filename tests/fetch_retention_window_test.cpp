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
using openmoq::publisher::transport::MediaFetchRange;
using openmoq::publisher::transport::MediaFetchRefusal;
using openmoq::publisher::transport::resolve_media_fetch;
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

    // A Group that cannot be served takes the older Groups of its track with
    // it, so that the kept Groups stay contiguous; the next Group is kept.
    {
        FetchRetentionWindow window(FetchRetention{.groups = 8});
        for (std::uint64_t group = 0; group < 3; ++group) {
            for (std::uint64_t id = 0; id < 2; ++id) window.retain("video", object(group, id, 10), t0);
        }
        window.retain("audio", object(2, 0, 10), t0);
        window.abandon_group("video", 2, t0);
        window.retain("video", object(2, 1, 10), t0);
        ok &= expect(!window.largest("video") && same(window.largest("audio"), 2, 0),
                     "abandon: Groups 0 to 2 of the track go, other tracks stay");
        window.retain("video", object(3, 0, 10), t0);
        ok &= expect(same(window.oldest("video"), 3, 0), "abandon: the next Group is kept");
        window.retain("video", object(5, 1, 10), t0);
        window.retain("video", object(5, 2, 10), t0);
        ok &= expect(!window.largest("video"),
                     "a Group joined after its Object 0 is not kept, nor are the Groups before it");
    }

    // FETCH ranges resolved against the window.
    {
        FetchRetentionWindow window(FetchRetention{.groups = 2});
        for (std::uint64_t group = 0; group < 5; ++group) {
            for (std::uint64_t id = 0; id < 3; ++id) window.retain("video", object(group, id, 10), t0);
        }
        const auto range = [&](RetainedLocation start, RetainedLocation end, bool descending = false) {
            return resolve_media_fetch(window, "video", start, end, descending);
        };
        const auto refused = [&](RetainedLocation start, RetainedLocation end, const std::string& reason) {
            const auto result = range(start, end);
            const auto* refusal = std::get_if<MediaFetchRefusal>(&result);
            return refusal != nullptr && refusal->code == 0x11 && refusal->reason == reason;
        };
        const auto in_window = range({2, 1}, {3, 0});
        const auto* served = std::get_if<MediaFetchRange>(&in_window);
        ok &= expect(served != nullptr && served->objects.size() == 5 && served->objects.front() == RetainedLocation{2, 1} &&
                         served->end == RetainedLocation{3, 0},
                     "in window: {2,1} to the whole Group 3 is five Objects, with the requested End {3,0}");
        const auto gap = range({3, 5}, {3, 9});
        const auto* none = std::get_if<MediaFetchRange>(&gap);
        ok &= expect(none != nullptr && none->objects.empty() && none->end == RetainedLocation{3, 9},
                     "a range in the window without an Object is answered, with no Object and its own End");
        ok &= expect(refused({1, 2}, {3, 0}, "fetch start is outside the retention window"),
                     "partly evicted: a start before the oldest kept Object is INVALID_RANGE");
        const auto beyond = range({4, 1}, {9, 0});
        const auto* clamped = std::get_if<MediaFetchRange>(&beyond);
        ok &= expect(clamped != nullptr && clamped->objects.size() == 2 && clamped->end == RetainedLocation{4, 3},
                     "beyond Largest: the End is clamped to the largest kept Object plus 1");
        ok &= expect(refused({4, 3}, {9, 0}, "fetch start is past the largest object"),
                     "a start past the largest kept Object is INVALID_RANGE");
        ok &= expect(refused({3, 2}, {3, 1}, "fetch range is empty or inverted"), "an inverted range is INVALID_RANGE");
        const auto descending = range({2, 0}, {4, 0}, true);
        const auto* backwards = std::get_if<MediaFetchRange>(&descending);
        ok &= expect(backwards != nullptr && backwards->objects.size() == 9 &&
                         backwards->objects.front() == RetainedLocation{4, 0} &&
                         backwards->objects[1] == RetainedLocation{4, 1} &&
                         backwards->objects.back() == RetainedLocation{2, 2} && backwards->end == RetainedLocation{4, 3},
                     "descending: Groups go newest first, Objects ascending within each");
        FetchRetentionWindow empty(FetchRetention{.groups = 2});
        const auto nothing = resolve_media_fetch(empty, "video", {0, 0}, {1, 0}, false);
        ok &= expect(std::holds_alternative<MediaFetchRefusal>(nothing), "nothing kept: INVALID_RANGE");
    }

    return ok ? 0 : 1;
}
