#include "renamepair.h"

#include <algorithm>
#include <map>
#include <set>

namespace jd {

namespace {
struct Pos {
    uint64_t sequence = 0;
    uint32_t index = 0;
    bool operator<(const Pos &o) const { return sequence != o.sequence ? sequence < o.sequence : index < o.index; }
};
struct Gone {
    Pos pos;
    int64_t timeMs = 0;
    VersionId base;
    bool fresh = false;
};
struct Arrived {
    Pos pos;
    int64_t timeMs = 0;
    VersionId version;
    const Recipe *recipe = nullptr;
    bool fresh = false;
};

bool under(const std::string &path, const std::string &folder) {
    return path.size() > folder.size() && path[folder.size()] == '/' && path.compare(0, folder.size(), folder) == 0;
}
bool hasFileUnder(const State &s, const std::string &folder) {
    auto it = s.files.lower_bound(folder + "/");
    return it != s.files.end() && under(it->first, folder);
}
}  // namespace

std::vector<RenamePair> findRenamePairs(const std::vector<std::shared_ptr<const Batch>> &fresh,
                                        const std::vector<std::shared_ptr<const Batch>> &earlier, const State &state,
                                        const DriveState &drive, bool firstRead) {
    std::vector<RenamePair> out;
    if (firstRead || fresh.empty()) return out;
    std::map<DeviceId, std::vector<const Batch *>> byDevice;  // the window of each computer, by sequence below
    std::map<DeviceId, std::pair<uint64_t, int64_t>> first;    // its first fresh batch: sequence, time
    std::set<std::pair<DeviceId, uint64_t>> isFresh;
    for (const auto &b : fresh) {
        isFresh.insert({b->device, b->sequence});
        auto f = first.find(b->device);
        if (f == first.end() || b->sequence < f->second.first) first[b->device] = {b->sequence, b->timeMs};
    }
    for (const auto &b : fresh) byDevice[b->device].push_back(b.get());
    for (const auto &b : earlier) {
        auto f = first.find(b->device);
        if (f == first.end() || b->sequence >= f->second.first || isFresh.count({b->device, b->sequence})) continue;
        if (b->timeMs < f->second.second - kRenamePairWindowMs) continue;
        byDevice[b->device].push_back(b.get());
    }
    // What other computers deleted in this refresh: a file of O deleted by another computer is not "deleted by d".
    std::map<DeviceId, std::set<std::string>> deletedBy;
    for (const auto &b : fresh)
        for (const Change &c : b->changes)
            if (c.kind == Change::Delete && !c.base.none()) deletedBy[b->device].insert(c.path);

    for (auto &dv : byDevice) {
        const DeviceId &d = dv.first;
        std::vector<const Batch *> &batches = dv.second;
        std::sort(batches.begin(), batches.end(), [](const Batch *a, const Batch *b) { return a->sequence < b->sequence; });
        std::map<std::string, Gone> gone;
        std::map<std::string, Arrived> put;
        for (const Batch *b : batches) {
            const bool fr = isFresh.count({b->device, b->sequence}) != 0;
            for (size_t i = 0; i < b->changes.size(); ++i) {
                const Change &c = b->changes[i];
                const Pos pos{b->sequence, uint32_t(i)};
                if (c.kind == Change::Put) {
                    gone.erase(c.path);  // back again: not gone
                    put[c.path] = Arrived{pos, b->timeMs, VersionId{b->device, b->sequence, uint32_t(i)}, &c.recipe, fr};
                } else if (c.kind == Change::Delete && !c.base.none()) {
                    put.erase(c.path);
                    gone[c.path] = Gone{pos, b->timeMs, c.base, fr};
                }
            }
        }
        if (gone.empty() || put.empty()) continue;

        // The old folders: for each deleted file the topmost folder above it that holds no drive file any more.
        std::set<std::string> olds;
        for (const auto &g : gone) {
            const std::string &p = g.first;
            for (size_t at = p.find('/'); at != std::string::npos; at = p.find('/', at + 1)) {
                const std::string folder = p.substr(0, at);
                if (!hasFileUnder(state, folder)) { olds.insert(folder); break; }
            }
        }
        // (a folder inside another candidate is the same rename)
        for (const std::string &old : olds) {
            bool nested = false;
            for (const std::string &other : olds)
                if (other != old && under(old, other)) nested = true;
            if (nested) continue;
            // R: the relative paths that left it, with what they held.
            std::map<std::string, const Gone *> leaving;
            Pos firstDelete{~uint64_t(0), 0};
            int64_t firstTime = 0;
            bool anyFresh = false, otherDeleted = false;
            for (auto it = gone.lower_bound(old + "/"); it != gone.end() && under(it->first, old); ++it) {
                leaving[it->first.substr(old.size() + 1)] = &it->second;
                if (it->second.pos < firstDelete) { firstDelete = it->second.pos; firstTime = it->second.timeMs; }
                anyFresh = anyFresh || it->second.fresh;
            }
            for (const auto &o : deletedBy) {
                if (o.first == d) continue;
                for (auto it = o.second.lower_bound(old + "/"); it != o.second.end() && under(*it, old); ++it)
                    if (!gone.count(*it)) otherDeleted = true;
            }
            if (leaving.empty() || otherDeleted) continue;
            // What each of them was (the base's put), and whether anything non-empty is there.
            std::map<std::string, const Recipe *> was;
            std::vector<VersionRef> keep;  // holds the batches of the recipes
            bool known = true, nonEmpty = false;
            for (const auto &l : leaving) {
                if (l.second->timeMs > firstTime + kRenamePairWindowMs) { known = false; break; }
                VersionRef ref;
                if (!drive.findVersion(l.second->base, ref) || ref.kind != Change::Put) { known = false; break; }
                keep.push_back(std::move(ref));
            }
            if (!known) continue;
            {
                size_t k = 0;  // (`keep` is complete, so its elements no longer move)
                for (const auto &l : leaving) was[l.first] = &keep[k++].change().recipe;
            }
            for (const auto &w : was) nonEmpty = nonEmpty || w.second->size > 0;
            if (!nonEmpty) continue;
            const std::string &r0 = leaving.begin()->first;
            for (const auto &cand : put) {
                const std::string &p0 = cand.first;
                if (p0.size() <= r0.size() + 1 || p0.compare(p0.size() - r0.size(), r0.size(), r0) != 0 || p0[p0.size() - r0.size() - 1] != '/') continue;
                const std::string nu = p0.substr(0, p0.size() - r0.size() - 1);
                if (nu == old || under(nu, old) || under(old, nu)) continue;
                // N: exactly the puts of d with the same relative paths and bytes, in the window, after the first delete, and nothing else there.
                bool ok = true, freshHere = anyFresh;
                size_t n = 0;
                for (auto it = put.lower_bound(nu + "/"); it != put.end() && under(it->first, nu); ++it, ++n) {
                    auto w = was.find(it->first.substr(nu.size() + 1));
                    if (w == was.end() || !sameBytes(*w->second, *it->second.recipe) || !(firstDelete < it->second.pos) ||
                        it->second.timeMs > firstTime + kRenamePairWindowMs) { ok = false; break; }
                    auto f = state.files.find(it->first);
                    if (f == state.files.end() || f->second.version != it->second.version) { ok = false; break; }
                    freshHere = freshHere || it->second.fresh;
                }
                if (!ok || n != was.size() || !freshHere) continue;
                // No other drive file under N: its files in the state are exactly these puts.
                size_t inState = 0;
                for (auto it = state.files.lower_bound(nu + "/"); it != state.files.end() && under(it->first, nu); ++it) ++inState;
                if (inState != n) continue;
                out.push_back({d, old, nu});
                break;
            }
        }
    }
    return out;
}

}  // namespace jd
