#pragma once
#include <string>
#include <utility>

namespace jd {

// Text that wipes itself when it goes away and is never copied. Used for the
// access key and its secret; nothing in this file prints either.
class SecretText {
public:
    SecretText() = default;
    explicit SecretText(std::string s) : s_(std::move(s)) {}
    SecretText(const SecretText &) = delete;
    SecretText &operator=(const SecretText &) = delete;
    SecretText(SecretText &&o) noexcept : s_(o.s_) { o.wipe(); }
    SecretText &operator=(SecretText &&o) noexcept {
        if (this != &o) { wipe(); s_ = o.s_; o.wipe(); }
        return *this;
    }
    ~SecretText() { wipe(); }
    const std::string &view() const { return s_; }
    bool empty() const { return s_.empty(); }
    void wipe();

private:
    std::string s_;
};

}  // namespace jd
