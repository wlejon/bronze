#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace bronze::support::deflate {

inline constexpr uint32_t kCompressedSourceFlag = 0x80000000u;
inline constexpr uint32_t kCompressedKeyManifestFlag = 0x80000000u;
inline constexpr uint32_t kMaxInflateSourceBytes = 64u * 1024u * 1024u;

enum class DeflateFormat : uint8_t {
    Raw = 0,   // "deflate-raw" (RFC 1951)
    Zlib = 1,  // "deflate"     (RFC 1950)
    Gzip = 2,  // "gzip"        (RFC 1952)
};

uint32_t crc32Update(uint32_t crc, const uint8_t* data, size_t len);
uint32_t adler32Update(uint32_t adler, const uint8_t* data, size_t len);

// One-shot helpers for compiler-emitted rodata blobs.
std::vector<uint8_t> deflateRaw(const uint8_t* data, size_t len);
bool inflateRawExact(const uint8_t* data, size_t len, uint32_t expectedLen, std::string& out);

// Self-contained streaming RFC 1951 / 1950 / 1952 compressor.
class Deflater {
public:
    explicit Deflater(DeflateFormat format);

    void push(const uint8_t* data, size_t len, std::vector<uint8_t>& out);
    void finish(std::vector<uint8_t>& out);

private:
    void writeHeaderIfNeeded(std::vector<uint8_t>& out);
    void putBits(uint32_t val, int nbits, std::vector<uint8_t>& out);
    void flushBitsToByte(std::vector<uint8_t>& out);
    void emitBlock(const uint8_t* data, size_t histLen, size_t len, bool isFinal, std::vector<uint8_t>& out);
    void emitCompressedBlock(const uint8_t* data, size_t histLen, size_t len, bool isFinal, std::vector<uint8_t>& out);
    void emitStoredBlock(const uint8_t* data, size_t len, bool isFinal, std::vector<uint8_t>& out);

    DeflateFormat format_;
    bool headerWritten_ = false;
    bool finished_ = false;
    uint64_t bitBuf_ = 0;
    int bitCount_ = 0;
    uint32_t crc_ = 0;
    uint32_t adler_ = 1;
    uint32_t totalIn_ = 0;
    std::vector<uint8_t> pending_;
    size_t histLen_ = 0;
};

// Self-contained streaming RFC 1951 / 1950 / 1952 decompressor.
class Inflater {
public:
    explicit Inflater(DeflateFormat format);

    // Feeds compressed bytes and appends decompressed output to `out`.
    // Returns false and populates `err` on corrupt or trailing garbage data.
    bool push(const uint8_t* data, size_t len, std::vector<uint8_t>& out, std::string& err);

    // Signals end-of-stream; validates completeness and trailers.
    bool finish(std::vector<uint8_t>& out, std::string& err);

    void setMaxOutput(size_t maxBytes) noexcept { maxOutput_ = maxBytes; }

private:
    struct HuffTable {
        int maxBits = 0;
        std::vector<int> count;   // count[len]
        std::vector<int> symbol;  // sorted symbols
        bool build(const uint8_t* lengths, int numSymbols, int maxLen);
    };

    enum class State : uint8_t {
        Header,
        BlockHeader,
        StoredLen,
        StoredData,
        DynHeader,
        DynCodeLens,
        DynTreeLens,
        DecodeSym,
        CopyLenExtra,
        CopyDist,
        CopyDistExtra,
        Trailer,
        Done,
        Error,
    };

    bool ensureBits(int n);
    uint32_t peekBits(int n) const;
    void dropBits(int n);
    void alignToByte();
    bool readByte(uint8_t& b);
    int decodeSymbol(const HuffTable& t, int& outSym);
    bool emitByte(uint8_t b, std::vector<uint8_t>& out, std::string& err);
    bool step(std::vector<uint8_t>& out, std::string& err);
    bool parseHeader(std::string& err);
    bool parseTrailer(std::string& err);
    void compactInput();

    DeflateFormat format_;
    State state_ = State::Header;
    std::vector<uint8_t> inBuf_;
    size_t inPos_ = 0;
    uint64_t bitBuf_ = 0;
    int bitCount_ = 0;

    bool finalBlock_ = false;
    uint16_t storedRem_ = 0;

    // Dynamic Huffman state
    int nLit_ = 0;
    int nDist_ = 0;
    int nCode_ = 0;
    int idx_ = 0;
    uint8_t codeLens_[19]{};
    uint8_t treeLens_[286 + 32]{};
    HuffTable codeLenTable_;
    HuffTable litLenTable_;
    HuffTable distTable_;
    HuffTable fixedLitTable_;
    HuffTable fixedDistTable_;
    bool usingFixed_ = false;

    // Match copy state
    int matchLen_ = 0;
    int matchLenExtra_ = 0;
    int matchDist_ = 0;
    int matchDistExtra_ = 0;

    // 32 KB sliding window + checksums
    uint8_t window_[32768]{};
    size_t winPos_ = 0;
    uint32_t totalOut_ = 0;
    uint32_t crc_ = 0;
    uint32_t adler_ = 1;
    size_t maxOutput_ = static_cast<size_t>(-1);
};

}  // namespace bronze::support::deflate
