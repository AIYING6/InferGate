#include "infergate/kv_events/msgpack.h"

#include <cstring>

namespace infergate::kv_events {

namespace {

using nebula::base::Result;
using nebula::base::Status;
using nebula::base::StatusCode;

// vLLM's KVEventBatch nests four levels deep (batch -> events -> event ->
// block_hashes -> int). Anything past this is not a vLLM frame, and an
// unbounded recursion lets a fixarray-only buffer of N bytes build N stack
// frames in readValue and crash the adapter with a stack overflow. Reject
// by depth rather than by buffer size so the limit survives larger frames.
constexpr std::size_t kMaxNestingDepth = 16U;

// Strong typedef: readArray/readMap take (count, depth) and both are size_t,
// so a swapped call would compile and silently misbehave. Wrapping depth in
// its own type makes the swap a compile error.
struct Depth {
    std::size_t value{0U};
};

class Reader {
  public:
    Reader(std::string_view buffer) : buffer_(buffer) {}

    [[nodiscard]] bool empty() const noexcept { return offset_ >= buffer_.size(); }

    Result<std::uint8_t> readByte() {
        if (offset_ >= buffer_.size()) {
            return Status(StatusCode::kInvalidArgument, "msgpack: unexpected end of buffer");
        }
        return static_cast<std::uint8_t>(buffer_[offset_++]);
    }

    Result<std::uint64_t> readBigEndian(std::size_t width) {
        if (width > 8U || buffer_.size() - offset_ < width) {
            return Status(StatusCode::kInvalidArgument, "msgpack: truncated integer");
        }
        std::uint64_t value = 0U;
        for (std::size_t i = 0U; i < width; ++i) {
            value = (value << 8U) | static_cast<std::uint8_t>(buffer_[offset_ + i]);
        }
        offset_ += width;
        return value;
    }

    Result<std::string_view> readRaw(std::size_t width) {
        if (buffer_.size() - offset_ < width) {
            return Status(StatusCode::kInvalidArgument, "msgpack: truncated string");
        }
        const std::string_view view(buffer_.data() + offset_, width);
        offset_ += width;
        return view;
    }

    [[nodiscard]] Result<Value> readValue(Depth depth = {}) {
        if (depth.value > kMaxNestingDepth) {
            return Status(StatusCode::kInvalidArgument, "msgpack: nesting too deep");
        }
        const auto first = readByte();
        if (!first.ok()) return first.status();
        const std::uint8_t tag = static_cast<std::uint8_t>(first.value());

        // positive fixint | negative fixint
        if (tag <= 0x7fU) return makeInt(static_cast<std::int64_t>(tag));
        if (tag >= 0xe0U) return makeInt(static_cast<std::int64_t>(static_cast<std::int8_t>(tag)));

        // fixstr
        if ((tag & 0xe0U) == 0xa0U) return readString(static_cast<std::size_t>(tag & 0x1fU), false);
        // fixarray
        if ((tag & 0xf0U) == 0x90U) return readArray(static_cast<std::size_t>(tag & 0x0fU), Depth{depth.value + 1U});
        // fixmap
        if ((tag & 0xf0U) == 0x80U) return readMap(static_cast<std::size_t>(tag & 0x0fU), Depth{depth.value + 1U});

        switch (tag) {
            case 0xc0: return Value{std::monostate{}};
            case 0xc2: return Value{false};
            case 0xc3: return Value{true};
            case 0xc4:  // bin 8
            case 0xc5:  // bin 16
            case 0xc6: {  // bin 32
                const std::size_t width = tag == 0xc4 ? 1U : (tag == 0xc5 ? 2U : 4U);
                auto length = readBigEndian(width);
                if (!length.ok()) return length.status();
                return readString(static_cast<std::size_t>(length.value()), true);
            }
            case 0xca: {  // float32
                auto bits = readBigEndian(4U);
                if (!bits.ok()) return bits.status();
                const std::uint32_t host = static_cast<std::uint32_t>(bits.value());
                float out = 0.0F;
                std::memcpy(&out, &host, sizeof(out));
                return Value{static_cast<double>(out)};
            }
            case 0xcb: {  // float64
                auto bits = readBigEndian(8U);
                if (!bits.ok()) return bits.status();
                const std::uint64_t host = bits.value();
                double out = 0.0;
                std::memcpy(&out, &host, sizeof(out));
                return Value{out};
            }
            case 0xcc:  // uint 8
            case 0xcd:  // uint 16
            case 0xce:  // uint 32
            case 0xcf: {  // uint 64
                const std::size_t width = 1U << (tag - 0xccU);
                auto value = readBigEndian(width);
                if (!value.ok()) return value.status();
                // A 64-bit block hash can exceed INT64_MAX. The bit pattern is
                // what matters for a hash, so reinterpret rather than clamp.
                return makeInt(static_cast<std::int64_t>(value.value()));
            }
            case 0xd0:  // int 8
            case 0xd1:  // int 16
            case 0xd2:  // int 32
            case 0xd3: {  // int 64
                const std::size_t width = 1U << (tag - 0xd0U);
                auto raw = readBigEndian(width);
                if (!raw.ok()) return raw.status();
                std::int64_t value = 0;
                // readBigEndian leaves the wire value in the low `width` bytes
                // of a uint64. Sign-extend arithmetically rather than through
                // intN_t: `int8_t` aliases `signed char` on this ABI, and the
                // cast-to-int64 of a signed char is exactly the pattern
                // bugprone-signed-char-misuse flags, even when intended.
                switch (width) {
                    case 1U:
                        value = static_cast<std::int64_t>(
                            static_cast<std::uint8_t>(raw.value()));
                        if ((value & 0x80U) != 0U) value -= 0x100;
                        break;
                    case 2U:
                        value = static_cast<std::int64_t>(
                            static_cast<std::uint16_t>(raw.value()));
                        if ((value & 0x8000U) != 0U) value -= 0x10000;
                        break;
                    case 4U:
                        value = static_cast<std::int64_t>(
                            static_cast<std::uint32_t>(raw.value()));
                        if ((value & 0x80000000U) != 0U) value -= 0x100000000LL;
                        break;
                    default: value = static_cast<std::int64_t>(raw.value()); break;
                }
                return makeInt(value);
            }
            case 0xd9:  // str 8
            case 0xda:  // str 16
            case 0xdb: {  // str 32
                const std::size_t width = tag == 0xd9 ? 1U : (tag == 0xda ? 2U : 4U);
                auto length = readBigEndian(width);
                if (!length.ok()) return length.status();
                return readString(static_cast<std::size_t>(length.value()), false);
            }
            case 0xdc:  // array 16
            case 0xdd: {  // array 32
                const std::size_t width = tag == 0xdc ? 2U : 4U;
                auto length = readBigEndian(width);
                if (!length.ok()) return length.status();
                return readArray(static_cast<std::size_t>(length.value()), Depth{depth.value + 1U});
            }
            case 0xde:  // map 16
            case 0xdf: {  // map 32
                const std::size_t width = tag == 0xde ? 2U : 4U;
                auto length = readBigEndian(width);
                if (!length.ok()) return length.status();
                return readMap(static_cast<std::size_t>(length.value()), Depth{depth.value + 1U});
            }
            default:
                return Status(StatusCode::kInvalidArgument,
                              "msgpack: unsupported type tag 0x" + std::to_string(tag));
        }
    }

  private:
    static Value makeInt(std::int64_t value) { return Value{value}; }

    Result<Value> readString(std::size_t width, bool binary) {
        auto view = readRaw(width);
        if (!view.ok()) return view.status();
        if (binary) return Value{Binary{std::string(view.value())}};
        return Value{std::string(view.value())};
    }

    Result<Value> readArray(std::size_t count, Depth depth) {
        // Guard against a hostile count before allocating. Each element needs
        // at least one byte, so a count larger than the remaining buffer is
        // by construction truncated.
        if (count > buffer_.size() - offset_) {
            return Status(StatusCode::kInvalidArgument, "msgpack: array length exceeds buffer");
        }
        Array array;
        array.items.reserve(count);
        for (std::size_t i = 0U; i < count; ++i) {
            auto item = readValue(depth);
            if (!item.ok()) return item.status();
            array.items.push_back(std::move(item.value()));
        }
        return Value{std::move(array)};
    }

    Result<Value> readMap(std::size_t count, Depth depth) {
        // Each entry needs at least two bytes (key tag + value tag).
        if (count > (buffer_.size() - offset_) / 2U) {
            return Status(StatusCode::kInvalidArgument, "msgpack: map length exceeds buffer");
        }
        Map map;
        for (std::size_t i = 0U; i < count; ++i) {
            auto key = readValue(depth);
            if (!key.ok()) return key.status();
            auto* text = std::get_if<std::string>(&key.value().inner());
            if (text == nullptr) {
                return Status(StatusCode::kInvalidArgument,
                              "msgpack: map keys must be strings (msgspec emits string keys)");
            }
            auto value = readValue(depth);
            if (!value.ok()) return value.status();
            Value decoded = std::move(value).value();
            map.entries.emplace(std::string(*text), std::move(decoded));
        }
        return Value{std::move(map)};
    }

    std::string_view buffer_;
    std::size_t offset_{0U};
};

}  // namespace

Result<Value> decodeMsgpack(std::string_view buffer) {
    Reader reader(buffer);
    if (reader.empty()) {
        return Status(StatusCode::kInvalidArgument, "msgpack: empty buffer");
    }
    auto root = reader.readValue();
    if (!root.ok()) return root.status();
    if (!reader.empty()) {
        return Status(StatusCode::kInvalidArgument,
                      "msgpack: trailing bytes after top-level value");
    }
    return root;
}

Result<std::int64_t> asInt(const Value& value) {
    if (const auto* integer = std::get_if<std::int64_t>(&value.inner())) return *integer;
    return Status(StatusCode::kInvalidArgument, "msgpack: expected int");
}

Result<double> asDouble(const Value& value) {
    if (const auto* real = std::get_if<double>(&value.inner())) return *real;
    if (const auto* integer = std::get_if<std::int64_t>(&value.inner())) {
        return static_cast<double>(*integer);  // msgspec may emit an integral ts as int
    }
    return Status(StatusCode::kInvalidArgument, "msgpack: expected number");
}

Result<std::string_view> asString(const Value& value) {
    if (const auto* text = std::get_if<std::string>(&value.inner())) return std::string_view(*text);
    return Status(StatusCode::kInvalidArgument, "msgpack: expected str");
}

Result<std::string_view> asBinary(const Value& value) {
    if (const auto* binary = std::get_if<Binary>(&value.inner())) return std::string_view(binary->data);
    return Status(StatusCode::kInvalidArgument, "msgpack: expected bin");
}

Result<const Array*> asArray(const Value& value) {
    if (const auto* array = std::get_if<Array>(&value.inner())) return array;
    return Status(StatusCode::kInvalidArgument, "msgpack: expected array");
}

Result<const Map*> asMap(const Value& value) {
    if (const auto* map = std::get_if<Map>(&value.inner())) return map;
    return Status(StatusCode::kInvalidArgument, "msgpack: expected map");
}

}  // namespace infergate::kv_events
