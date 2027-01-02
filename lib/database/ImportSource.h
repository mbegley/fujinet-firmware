#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace Import
{
// A scan borrows each block only for the callback. Reject the entire scan
// on any error, including a digest mismatch discovered after the last block.
class Source
{
public:
    using Consume = std::function<void(std::string_view)>;
    virtual ~Source() = default;
    virtual size_t length() const = 0;
    virtual std::string sha256() const = 0;
    virtual std::string prefixBytes() const = 0;
    virtual std::string scan(const std::atomic<bool> &cancel, const Consume &consume) const = 0;
};

using SourcePin = std::shared_ptr<const Source>;
}
