#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace dp {

struct SyncFailure {
    std::string text;
    bool cancelled = false;
};

class SyncLink {
   public:
    virtual ~SyncLink() = default;
    // A zero length read means no data during this poll. Disconnects throw.
    virtual size_t read(uint8_t* data, size_t size) = 0;
    virtual void write(const uint8_t* data, size_t size) = 0;
};

std::unique_ptr<SyncLink> open_accessory(const std::atomic<bool>& cancel,
                                         const std::function<void(std::string)>& info);
}  // namespace dp
