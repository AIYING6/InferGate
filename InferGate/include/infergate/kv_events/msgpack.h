#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "nebula/base/result.h"
#include "nebula/base/status.h"

namespace infergate::kv_events {

/**
 * 文件作用：
 *   A minimal, dependency-free MessagePack decoder. It exists so the KV-event
 *   adapter can read what vLLM's msgspec encoder emits without pulling a
 *   msgpack library into the build.
 *
 *   It is deliberately *not* a general-purpose MessagePack implementation:
 *   - decode only (nothing here encodes);
 *   - only the types msgspec produces for vLLM's KVEventBatch: positive and
 *     negative ints (all widths), nil, bool, float32/64, str, bin, array and
 *     map with str keys. ext / timestamp / map with non-str keys are rejected
 *     rather than guessed at;
 *   - no object pooling, no streaming/incremental parse. vLLM publishes one
 *     batch per ZMQ frame, so one-shot decode of a whole buffer is enough.
 *
 *   Every reader bounds-checks against the end of the buffer; a truncated or
 *   hostile frame returns kInvalidArgument, never reads past the end. Nesting
 *   is capped at 16 levels (vLLM frames use four) so a fixarray-only buffer
 *   cannot drive readValue into a stack overflow.
 */

class Value;

// MessagePack distinguishes str (text) from bin (raw bytes) by type tag, and
// vLLM uses both: block hashes are bin, the struct tag is str. They decode to
// different alternatives so a hash is never mistaken for text.
struct Binary {
    std::string data;
};

struct Array {
    std::vector<Value> items;
};
struct Map {
    std::map<std::string, Value, std::less<>> entries;
};

// A decoded MessagePack value. msgspec's tagged structs come out as maps whose
// "type" key names the struct, so a generic Value tree is all the adapter
// needs -- there is no schema layer here.
//
// The variant is held by unique_ptr rather than directly. A directly-held
// recursive variant trips GCC 13's -Wmaybe-uninitialized on every copy-assign
// through std::vector<Value>::push_back, and this tree builds -Werror. The
// indirection also keeps sizeof(Value) at one pointer, which is what a
// recursive type wants anyway. The API is unaffected: Value is copyable and
// the accessors take const Value&.
class Value {
  public:
    using Inner = std::variant<std::monostate,  // nil
                               bool,            // bool
                               std::int64_t,    // every int width, sign-extended
                               double,          // float32 / float64
                               std::string,     // str (utf-8)
                               Binary,          // bin (raw bytes)
                               Array,           // array
                               Map              // map (str keys)
                               >;

    Value() : inner_(std::make_unique<Inner>(std::monostate{})) {}
    Value(const Value& other) : inner_(std::make_unique<Inner>(*other.inner_)) {}
    Value(Value&& other) noexcept = default;
    Value& operator=(const Value& other) {
        if (this != &other) inner_ = std::make_unique<Inner>(*other.inner_);
        return *this;
    }
    Value& operator=(Value&& other) noexcept = default;

    template <typename T>
    explicit Value(T&& value)  // NOLINT
        : inner_(std::make_unique<Inner>(std::forward<T>(value))) {}

    [[nodiscard]] const Inner& inner() const noexcept { return *inner_; }

  private:
    std::unique_ptr<Inner> inner_;
};

[[nodiscard]] nebula::base::Result<Value> decodeMsgpack(std::string_view buffer);

// Convenience accessors. Each returns kInvalidArgument (not UB) when the
// value has the wrong shape, so callers can chain them without checks.
[[nodiscard]] nebula::base::Result<std::int64_t> asInt(const Value& value);
[[nodiscard]] nebula::base::Result<double> asDouble(const Value& value);
[[nodiscard]] nebula::base::Result<std::string_view> asString(const Value& value);
[[nodiscard]] nebula::base::Result<std::string_view> asBinary(const Value& value);
[[nodiscard]] nebula::base::Result<const Array*> asArray(const Value& value);
[[nodiscard]] nebula::base::Result<const Map*> asMap(const Value& value);

}  // namespace infergate::kv_events
