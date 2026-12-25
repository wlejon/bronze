#pragma once

#include "wasm/module.h"

#include <cstdint>
#include <string>

// The binary format's primitives over a stretch of a module.

#if defined(__GNUC__) || defined(__clang__)
#define BRONZE_WASM_PRINTF(fmt, args) __attribute__((format(printf, fmt, args)))
#else
#define BRONZE_WASM_PRINTF(fmt, args)
#endif

namespace bronze::wasm {

// printf into a string of whatever length it comes to.
std::string formatMessage(const char* format, ...) BRONZE_WASM_PRINTF(1, 2);

// Positions are offsets from the module's start. The first failure is kept in
// the CompileError and moves the position to the end, so every later read
// fails too and answers zero: a caller checks ok() once per element rather
// than once per read.
class Reader {
public:
    Reader(const uint8_t* moduleBytes, uint32_t begin, uint32_t stop, CompileError& error)
        : data_(moduleBytes), pos_(begin), end_(stop), error_(&error) {}

    bool ok() const { return !failed_; }
    uint32_t pos() const { return pos_; }
    uint32_t end() const { return end_; }
    uint32_t remaining() const { return end_ - pos_; }
    bool atEnd() const { return pos_ == end_; }

    // Bounds the reads to a section, or back to what holds it. Not for use
    // after a failure.
    void setEnd(uint32_t stop) { end_ = stop; }

    // Always false, for returning.
    bool fail(uint32_t offset, std::string message);

    // `what` names the item in the error for a truncated or malformed one.
    uint8_t u8(const char* what) {
        if (pos_ < end_) return data_[pos_++];
        failTruncated(1, what);
        return 0;
    }
    uint32_t u32(const char* what) {
        if (pos_ < end_ && data_[pos_] < 0x80) return data_[pos_++];
        return static_cast<uint32_t>(leb<32, false>(what));
    }
    uint64_t u64(const char* what) { return leb<64, false>(what); }
    int32_t s32(const char* what) { return static_cast<int32_t>(leb<32, true>(what)); }
    int64_t s33(const char* what) { return static_cast<int64_t>(leb<33, true>(what)); }
    int64_t s64(const char* what) { return static_cast<int64_t>(leb<64, true>(what)); }

    // Little-endian, for the float constants.
    uint32_t fixed32(const char* what);
    uint64_t fixed64(const char* what);

    // `count` bytes, skipped over; an empty range after a failure.
    ByteRange bytes(uint32_t count, const char* what);
    // A length-prefixed UTF-8 name.
    ByteRange name(const char* what);

    // The module whose declared types an index names. While one of its groups is
    // read, the indices [firstOpen, firstOpen + open) are the group's members,
    // which come out as relativeRefs.
    void setTypes(const Module* source, uint32_t firstOpen = 0, uint32_t open = 0) {
        types_ = source;
        firstOpen_ = firstOpen;
        open_ = open;
    }

    ValType valType();
    ValType refType();
    // A heap type, as the reference to it.
    ValType heapType(bool nullable);
    // A declared type by its index, as the reference to it.
    ValType declaredType(uint32_t index, uint32_t at, bool nullable);

    // The next byte without taking it, or -1 at the end.
    int peek() const { return pos_ < end_ ? data_[pos_] : -1; }

private:
    void failTruncated(uint32_t need, const char* what);
    template <int Bits, bool Signed>
    uint64_t leb(const char* what);

    const uint8_t* data_;
    uint32_t pos_;
    uint32_t end_;
    CompileError* error_;
    const Module* types_ = nullptr;
    uint32_t firstOpen_ = 0;
    uint32_t open_ = 0;
    bool failed_ = false;
};

bool isValidUtf8(const uint8_t* data, uint32_t size);

// Whether `byte` begins a value type.
bool isValTypeByte(uint8_t byte);

// The bytes before a heap type that make a nullable and a non-null reference.
inline constexpr uint8_t kRefNullPrefix = 0x63;
inline constexpr uint8_t kRefPrefix = 0x64;

}  // namespace bronze::wasm
