#include "openmoq/publisher/transport/fetch_retention_window.h"

#include <utility>

namespace openmoq::publisher::transport {

FetchRetentionWindow::FetchRetentionWindow(FetchRetention config) : config_(config) {}

void FetchRetentionWindow::retain(const std::string& track_name,
                                  const RetainedObject& object,
                                  Clock::time_point now) {
    if (!enabled()) return;
    expire(now);
    Track& track = tracks_[track_name];
    if (track.has_current && object.group_id < track.current_group) return;
    if (track.incomplete_group == object.group_id) return;

    if (!track.has_current || object.group_id > track.current_group) {
        // The track moves to a new Group: the one before it is complete.
        if (track.has_current) {
            const auto previous = track.groups.find(track.current_group);
            if (previous != track.groups.end()) previous->second.completed = now;
        }
        track.current_group = object.group_id;
        track.has_current = true;
        track.incomplete_group.reset();
        if (config_.groups != 0) {
            // Keep `groups` complete Groups besides the new one.
            while (track.groups.size() > config_.groups) {
                evict_group(track, track.groups.begin());
            }
        }
    }

    if (find(track_name, RetainedLocation{object.group_id, object.object_id}) != nullptr) return;
    const std::size_t size = object.payload.size();
    if (size > config_.max_bytes) {
        const auto group = track.groups.find(object.group_id);
        if (group != track.groups.end()) evict_group(track, group);
        track.incomplete_group = object.group_id;
        return;
    }
    while (bytes_ + size > config_.max_bytes) {
        if (!evict_oldest()) break;
    }
    // The bound may have evicted the Object's own Group, which then has a hole.
    if (track.incomplete_group == object.group_id) return;
    auto group = track.groups.find(object.group_id);
    if (group == track.groups.end()) {
        Group started;
        started.started = now;
        group = track.groups.emplace(object.group_id, std::move(started)).first;
    }
    group->second.objects.emplace(object.object_id, object);
    group->second.bytes += size;
    bytes_ += size;
}

void FetchRetentionWindow::expire(Clock::time_point now) {
    if (config_.duration.count() == 0) return;
    for (auto& [name, track] : tracks_) {
        while (!track.groups.empty()) {
            const auto oldest = track.groups.begin();
            if (!oldest->second.completed || now - *oldest->second.completed < config_.duration) break;
            evict_group(track, oldest);
        }
    }
}

void FetchRetentionWindow::drop_track(const std::string& track_name) {
    const auto track = tracks_.find(track_name);
    if (track == tracks_.end()) return;
    for (const auto& [id, group] : track->second.groups) bytes_ -= group.bytes;
    tracks_.erase(track);
}

void FetchRetentionWindow::evict_group(Track& track, std::map<std::uint64_t, Group>::iterator group) {
    bytes_ -= group->second.bytes;
    // An evicted Group that is still being published loses its next Objects
    // too, so that it is never served with a hole.
    if (track.has_current && group->first == track.current_group) track.incomplete_group = group->first;
    track.groups.erase(group);
}

bool FetchRetentionWindow::evict_oldest() {
    Track* oldest_track = nullptr;
    std::map<std::uint64_t, Group>::iterator oldest_group;
    for (auto& [name, track] : tracks_) {
        if (track.groups.empty()) continue;
        const auto candidate = track.groups.begin();
        if (oldest_track == nullptr || candidate->second.started < oldest_group->second.started) {
            oldest_track = &track;
            oldest_group = candidate;
        }
    }
    if (oldest_track == nullptr) return false;
    evict_group(*oldest_track, oldest_group);
    return true;
}

std::optional<RetainedLocation> FetchRetentionWindow::oldest(const std::string& track_name) const {
    const auto track = tracks_.find(track_name);
    if (track == tracks_.end()) return std::nullopt;
    for (const auto& [group_id, group] : track->second.groups) {
        if (!group.objects.empty()) return RetainedLocation{group_id, group.objects.begin()->first};
    }
    return std::nullopt;
}

std::optional<RetainedLocation> FetchRetentionWindow::largest(const std::string& track_name) const {
    const auto track = tracks_.find(track_name);
    if (track == tracks_.end()) return std::nullopt;
    for (auto group = track->second.groups.rbegin(); group != track->second.groups.rend(); ++group) {
        if (!group->second.objects.empty()) {
            return RetainedLocation{group->first, group->second.objects.rbegin()->first};
        }
    }
    return std::nullopt;
}

std::vector<RetainedLocation> FetchRetentionWindow::locations(const std::string& track_name,
                                                              RetainedLocation start,
                                                              RetainedLocation end) const {
    std::vector<RetainedLocation> selected;
    const auto track = tracks_.find(track_name);
    if (track == tracks_.end()) return selected;
    for (const auto& [group_id, group] : track->second.groups) {
        if (group_id < start.group_id) continue;
        if (group_id > end.group_id) break;
        for (const auto& [object_id, object] : group.objects) {
            const RetainedLocation at{group_id, object_id};
            if (at < start) continue;
            if (end.object_id != 0 && !(at < end)) break;
            selected.push_back(at);
        }
    }
    return selected;
}

const RetainedObject* FetchRetentionWindow::find(const std::string& track_name, RetainedLocation at) const {
    const auto track = tracks_.find(track_name);
    if (track == tracks_.end()) return nullptr;
    const auto group = track->second.groups.find(at.group_id);
    if (group == track->second.groups.end()) return nullptr;
    const auto object = group->second.objects.find(at.object_id);
    return object == group->second.objects.end() ? nullptr : &object->second;
}

}  // namespace openmoq::publisher::transport
