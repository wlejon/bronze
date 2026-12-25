#include "wasm/reader.h"

#include <cstdarg>
#include <cstdio>
#include <utility>

#include "wasm/type_registry.h"

namespace bronze::wasm {

namespace {

bool isAbstractHeapByte(uint8_t b) {
    return b >= typeBits(ValType::ExnRef) && b <= typeBits(ValType::NoExnRef);
}

}  // namespace

std::string formatMessage(const char* format, ...) {
    va_list args;
    va_start(args, format);
    va_list again;
    va_copy(again, args);
    const int length = std::vsnprintf(nullptr, 0, format, args);
    va_end(args);
    std::string out;
    if (length > 0) {
        out.resize(static_cast<size_t>(length));
        std::vsnprintf(out.data(), out.size() + 1, format, again);
    }
    va_end(again);
    return out;
}

bool Reader::fail(uint32_t offset, std::string message) {
    if (!failed_) {
        failed_ = true;
        error_->message = std::move(message);
        error_->offset = offset;
    }
    pos_ = end_;
    return false;
}

void Reader::failTruncated(uint32_t need, const char* what) {
    fail(pos_, formatMessage("expected %u byte%s for %s, found %u", need, need == 1 ? "" : "s",
                             what, remaining()));
}

template <int Bits, bool Signed>
uint64_t Reader::leb(const char* what) {
    constexpr int kMaxBytes = (Bits + 6) / 7;
    constexpr int kLastBits = Bits - 7 * (kMaxBytes - 1);
    // A signed number's sign bit counts among them.
    constexpr uint32_t kExtra = (0x7Fu << (kLastBits - static_cast<int>(Signed))) & 0x7Fu;
    const uint32_t start = pos_;
    uint64_t result = 0;
    for (int i = 0; i < kMaxBytes; ++i) {
        if (pos_ >= end_) {
            fail(pos_, formatMessage("expected more bytes while decoding leb128 %s", what));
            return 0;
        }
        const uint32_t b = data_[pos_++];
        const int shift = 7 * i;
        result |= static_cast<uint64_t>(b & 0x7Fu) << shift;
        if (i == kMaxBytes - 1) {
            if ((b & 0x80u) != 0) {
                fail(start, formatMessage("length overflow while decoding leb128 %s", what));
                return 0;
            }
            // The bits past the type's width: zero, or copies of the sign.
            const uint32_t found = b & kExtra;
            bool bad = found != 0;
            if constexpr (Signed) bad = bad && found != kExtra;
            if (bad) {
                fail(start, formatMessage("extra bits in leb128 %s", what));
                return 0;
            }
        }
        if ((b & 0x80u) == 0) {
            if constexpr (Signed) {
                const int width = shift + 7;
                if (width < 64 && (b & 0x40u) != 0) result |= ~uint64_t{0} << width;
            }
            return result;
        }
    }
    return 0;
}

template uint64_t Reader::leb<32, false>(const char*);
template uint64_t Reader::leb<64, false>(const char*);
template uint64_t Reader::leb<32, true>(const char*);
template uint64_t Reader::leb<33, true>(const char*);
template uint64_t Reader::leb<64, true>(const char*);

uint32_t Reader::fixed32(const char* what) {
    if (remaining() < 4) {
        failTruncated(4, what);
        return 0;
    }
    uint32_t v = 0;
    for (int i = 0; i < 4; ++i) v |= static_cast<uint32_t>(data_[pos_++]) << (8 * i);
    return v;
}

uint64_t Reader::fixed64(const char* what) {
    if (remaining() < 8) {
        failTruncated(8, what);
        return 0;
    }
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v |= static_cast<uint64_t>(data_[pos_++]) << (8 * i);
    return v;
}

ByteRange Reader::bytes(uint32_t count, const char* what) {
    if (count > remaining()) {
        failTruncated(count, what);
        return {};
    }
    const ByteRange out{pos_, count};
    pos_ += count;
    return out;
}

ByteRange Reader::name(const char* what) {
    const uint32_t length = u32(what);
    const ByteRange out = bytes(length, what);
    if (failed_) return {};
    if (!isValidUtf8(data_ + out.offset, out.size)) {
        fail(out.offset, formatMessage("invalid UTF-8 string for %s", what));
        return {};
    }
    return out;
}

ValType Reader::valType() {
    const uint32_t at = pos_;
    const uint8_t b = u8("value type");
    if (failed_) return ValType::Bottom;
    if (b == kRefNullPrefix || b == kRefPrefix) return heapType(b == kRefNullPrefix);
    if (!isValTypeByte(b)) {
        fail(at, formatMessage("invalid value type 0x%x", static_cast<unsigned>(b)));
        return ValType::Bottom;
    }
    return static_cast<ValType>(b);
}

ValType Reader::refType() {
    const uint32_t at = pos_;
    const uint8_t b = u8("reference type");
    if (failed_) return ValType::Bottom;
    if (b == kRefNullPrefix || b == kRefPrefix) return heapType(b == kRefNullPrefix);
    if (!isAbstractHeapByte(b)) {
        fail(at, formatMessage("invalid reference type 0x%x", static_cast<unsigned>(b)));
        return ValType::Bottom;
    }
    return static_cast<ValType>(b);
}

ValType Reader::heapType(bool nullable) {
    const uint32_t at = pos_;
    const int64_t code = s33("heap type");
    if (failed_) return ValType::Bottom;
    if (code < 0) {
        // A type byte, read as the one-byte signed number it also is.
        const int64_t byte = code + 0x80;
        if (byte >= 0 && pos_ - at == 1 && isAbstractHeapByte(static_cast<uint8_t>(byte))) {
            const auto type = static_cast<ValType>(byte);
            return nullable ? type : asNonNull(type);
        }
        fail(at, formatMessage("invalid heap type %lld", static_cast<long long>(code)));
        return ValType::Bottom;
    }
    return declaredType(static_cast<uint32_t>(code), at, nullable);
}

ValType Reader::declaredType(uint32_t index, uint32_t at, bool nullable) {
    if (index >= firstOpen_ && index - firstOpen_ < open_) return relativeRef(index - firstOpen_, nullable);
    if (!types_ || index >= types_->types.size()) {
        fail(at, formatMessage("type index %u is out of bounds", index));
        return ValType::Bottom;
    }
    const FuncType& type = types_->types[index];
    return refTo(type.kind, type.id, nullable);
}

bool isValTypeByte(uint8_t byte) {
    return (byte >= typeBits(ValType::V128) && byte <= typeBits(ValType::I32)) || byte == kRefNullPrefix ||
           byte == kRefPrefix || isAbstractHeapByte(byte);
}

bool isValidUtf8(const uint8_t* data, uint32_t size) {
    uint32_t i = 0;
    while (i < size) {
        const uint8_t b = data[i];
        if (b < 0x80) {
            ++i;
            continue;
        }
        uint32_t extra = 0;
        // The second byte's range excludes overlong forms, surrogates and
        // code points past U+10FFFF.
        uint8_t low = 0x80;
        uint8_t high = 0xBF;
        if (b >= 0xC2 && b <= 0xDF) {
            extra = 1;
        } else if (b >= 0xE0 && b <= 0xEF) {
            extra = 2;
            if (b == 0xE0) low = 0xA0;
            if (b == 0xED) high = 0x9F;
        } else if (b >= 0xF0 && b <= 0xF4) {
            extra = 3;
            if (b == 0xF0) low = 0x90;
            if (b == 0xF4) high = 0x8F;
        } else {
            return false;
        }
        if (size - i <= extra) return false;
        if (data[i + 1] < low || data[i + 1] > high) return false;
        for (uint32_t k = 2; k <= extra; ++k) {
            if ((data[i + k] & 0xC0) != 0x80) return false;
        }
        i += extra + 1;
    }
    return true;
}

}  // namespace bronze::wasm
