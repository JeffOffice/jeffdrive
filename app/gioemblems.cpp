// Linux: marks as GIO's `metadata::emblems` (what Nautilus, Nemo, and Caja draw on an icon; Dolphin does not). The library is opened at run
// time (dlopen), so the program needs no GLib headers or link, and a computer without libgio simply gets no marks. The calls are the same as
// `gio set -t stringv <path> metadata::emblems <name>`, and `gio set -d` to take them off.
#include "emblembackend.h"

#include <dlfcn.h>

#include <algorithm>
#include <mutex>

namespace jd {

namespace {

// The few GLib/GIO functions used, declared here (their ABI is fixed: GLib 2.x since 2.22).
struct GioApi {
    void *(*newForPath)(const char *) = nullptr;
    void *(*queryInfo)(void *file, const char *attributes, int flags, void *cancellable, void **error) = nullptr;
    char **(*getStringv)(void *info, const char *attribute) = nullptr;
    int (*setAttribute)(void *file, const char *attribute, int type, void *value, int flags, void *cancellable, void **error) = nullptr;
    void *(*newCancellable)() = nullptr;
    void (*cancel)(void *) = nullptr;
    void (*unref)(void *) = nullptr;
    void (*errorFree)(void *) = nullptr;
};

constexpr int kNoFollow = 1;      // G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS: a link is the thing itself, never what it points to
constexpr int kTypeInvalid = 0;   // G_FILE_ATTRIBUTE_TYPE_INVALID: with no value, unsets the attribute
constexpr int kTypeStringv = 9;   // G_FILE_ATTRIBUTE_TYPE_STRINGV
const char *const kAttribute = "metadata::emblems";

bool load(GioApi &api)
{
    void *lib = dlopen("libgio-2.0.so.0", RTLD_LAZY | RTLD_LOCAL);
    if (!lib) return false;   // (kept open for the life of the program)
    auto sym = [&](const char *name) { return dlsym(lib, name); };
    api.newForPath = reinterpret_cast<decltype(api.newForPath)>(sym("g_file_new_for_path"));
    api.queryInfo = reinterpret_cast<decltype(api.queryInfo)>(sym("g_file_query_info"));
    api.getStringv = reinterpret_cast<decltype(api.getStringv)>(sym("g_file_info_get_attribute_stringv"));
    api.setAttribute = reinterpret_cast<decltype(api.setAttribute)>(sym("g_file_set_attribute"));
    api.newCancellable = reinterpret_cast<decltype(api.newCancellable)>(sym("g_cancellable_new"));
    api.cancel = reinterpret_cast<decltype(api.cancel)>(sym("g_cancellable_cancel"));   // (both optional: without them a call cannot be cancelled)
    api.unref = reinterpret_cast<decltype(api.unref)>(sym("g_object_unref"));
    api.errorFree = reinterpret_cast<decltype(api.errorFree)>(sym("g_error_free"));
    return api.newForPath && api.queryInfo && api.getStringv && api.setAttribute && api.unref && api.errorFree;
}

class GioBackend : public EmblemBackend {
public:
    GioBackend(const GioApi &api, std::vector<std::string> ours) : api_(api), ours_(std::move(ours)) {}

    Result apply(const std::string &path, const std::string &emblem) override
    {
        void *file = api_.newForPath(path.c_str());
        if (!file) return Result::Failed;
        void *cancellable = api_.newCancellable && api_.cancel ? api_.newCancellable() : nullptr;
        {
            std::lock_guard<std::mutex> lock(m_);
            current_ = cancellable;
        }
        Result result = Result::Failed;
        void *error = nullptr;
        std::vector<std::string> current;
        if (void *info = api_.queryInfo(file, kAttribute, kNoFollow, cancellable, &error)) {
            char **values = api_.getStringv(info, kAttribute);
            for (; values && *values; ++values) current.push_back(*values);
            api_.unref(info);
            // Ours are replaced (an old name of ours goes), the person's own emblems stay where they were.
            std::vector<std::string> next;
            bool have = false;
            for (const std::string &c : current) {
                if (!emblem.empty() && c == emblem && !have) {
                    next.push_back(c);
                    have = true;
                } else if (std::find(ours_.begin(), ours_.end(), c) == ours_.end()) {
                    next.push_back(c);
                }
            }
            if (!emblem.empty() && !have) next.push_back(emblem);
            if (next == current) {
                result = Result::Unchanged;
            } else {
                int ok;
                if (next.empty()) {
                    ok = api_.setAttribute(file, kAttribute, kTypeInvalid, nullptr, kNoFollow, cancellable, &error);
                } else {
                    std::vector<char *> list;
                    for (std::string &n : next) list.push_back(&n[0]);
                    list.push_back(nullptr);
                    ok = api_.setAttribute(file, kAttribute, kTypeStringv, list.data(), kNoFollow, cancellable, &error);
                }
                result = ok ? Result::Wrote : Result::Failed;
            }
        }
        if (error) api_.errorFree(error);
        {
            std::lock_guard<std::mutex> lock(m_);
            current_ = nullptr;
        }
        if (cancellable) api_.unref(cancellable);
        api_.unref(file);
        return result;
    }
    void cancel() override
    {
        std::lock_guard<std::mutex> lock(m_);
        if (current_) api_.cancel(current_);
    }

private:
    GioApi api_;
    std::vector<std::string> ours_;
    std::mutex m_;
    void *current_ = nullptr;   // the call running now (its GCancellable), for cancel()
};

}  // namespace

std::unique_ptr<EmblemBackend> makeSystemEmblemBackend(const std::vector<std::string> &ours)
{
    GioApi api;
    if (!load(api)) return nullptr;
    return std::make_unique<GioBackend>(api, ours);
}

}  // namespace jd
