// Content-defined cutting of a byte stream into pieces (FastCDC style).
// The exact rule is published in docs/format.md; changing anything here
// changes every piece name, so treat it as a format change.
#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

namespace jd {

// The three sizes, in one place.
constexpr size_t kMinPiece = 256 * 1024;
constexpr size_t kAvgPiece = 1024 * 1024;
// Where the cut rule switches from its strict mask to its loose one.
constexpr size_t kNormalPiece = 768 * 1024;
constexpr size_t kMaxPiece = 4 * 1024 * 1024;

class Cutter {
public:
    // Called once per finished piece, in order. The pointer is valid only
    // during the call.
    using Sink = std::function<void(const uint8_t *data, size_t size)>;

    explicit Cutter(Sink sink);
    // Any split of the input into feed() calls gives the same pieces.
    void feed(const uint8_t *data, size_t size);
    // Emits the last piece (if any bytes are pending) and resets the cutter
    // so it can be used for the next file.
    void finish();

private:
    void emit();
    Sink sink_;
    std::vector<uint8_t> piece_;  // bytes of the piece being built (<= kMaxPiece)
    uint64_t hash_ = 0;
};

}  // namespace jd
