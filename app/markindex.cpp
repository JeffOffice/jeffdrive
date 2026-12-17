#include "markindex.h"

#include <algorithm>

namespace jd {

void MarkIndex::setLeaveOut(const std::vector<std::string> &patterns)
{
    leaveOut_ = LeaveOutList(patterns);
}

bool MarkIndex::leftOut(const std::string &path) const
{
    if (leaveOut_.empty() || path.empty()) return false;
    ++leaveOutChecks_;
    return leaveOut_.matchesPath(path);
}

void MarkIndex::add(const std::string &path, Mark m)
{
    auto it = own_.find(path);
    if (it == own_.end()) own_.emplace(path, m);
    else if (m > it->second) it->second = m;
}

void MarkIndex::update(const MarkSnapshot &s)
{
    own_.clear();
    folders_.clear();
    scanned_ = s.firstScanDone;
    running_ = s.passRunning;
    settled_ = s.firstScanDone && !s.passRunning && !s.truncated;
    auto put = [&](const std::vector<std::string> &paths, Mark m) {
        for (const std::string &p : paths) {
            if (leftOut(p)) continue;
            add(p, m);
        }
    };
    put(s.waiting, Mark::Waiting);
    put(s.syncing, Mark::Syncing);
    put(s.attention, Mark::Attention);
    put(s.problem, Mark::Problem);
    // Each path counts once in every folder above it (and in the drive's own folder, "").
    for (const auto &kv : own_) {
        const std::string &p = kv.first;
        if (p.empty()) continue;
        const size_t m = size_t(kv.second);
        ++folders_[std::string()][m];
        ++counterUpdates_;
        for (size_t slash = p.find('/'); slash != std::string::npos; slash = p.find('/', slash + 1)) {
            ++folders_[p.substr(0, slash)][m];
            ++counterUpdates_;
        }
    }
}

Mark MarkIndex::markOf(const std::string &path) const
{
    if (leftOut(path)) return Mark::LeftOut;
    Mark worst = Mark::Unknown;
    auto o = own_.find(path);
    if (o != own_.end()) worst = o->second;
    auto f = folders_.find(path);
    if (f != folders_.end()) {
        for (size_t i = f->second.size(); i-- > 0;) {
            if (f->second[i] > 0) {
                worst = std::max(worst, Mark(i));
                break;
            }
        }
    }
    // The drive's folder says "syncing" while a pass runs or before the first scan, whatever is listed.
    if (path.empty() && (!scanned_ || running_)) worst = std::max(worst, Mark::Syncing);
    if (worst == Mark::Unknown && settled_) return Mark::InSync;
    return worst;
}

}  // namespace jd
