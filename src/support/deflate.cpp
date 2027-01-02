#include "support/deflate.h"

#include <algorithm>
#include <array>
#include <cstring>

namespace bronze::support::deflate {

namespace {

constexpr uint16_t kLenBase[29] = {
    3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
    31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258,
};
constexpr uint8_t kLenExtra[29] = {
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
    2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0,
};
constexpr uint16_t kDistBase[30] = {
    1,    2,    3,    4,    5,    7,    9,    13,    17,    25,
    33,   49,   65,   97,   129,  193,  257,  385,   513,   769,
    1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577,
};
constexpr uint8_t kDistExtra[30] = {
    0, 0, 0, 0, 1, 1, 2, 2,  3,  3,  4,  4,  5,  5,  6,
    6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13,
};
constexpr uint8_t kCodeLenOrder[19] = {
    16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15,
};

const std::array<uint32_t, 256>& crc32Table() {
    static const std::array<uint32_t, 256> kTbl = [] {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) {
                c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            }
            t[i] = c;
        }
        return t;
    }();
    return kTbl;
}

}  // namespace

uint32_t crc32Update(uint32_t crc, const uint8_t* data, size_t len) {
    const auto& tbl = crc32Table();
    uint32_t c = crc ^ 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        c = tbl[(c ^ data[i]) & 0xFFu] ^ (c >> 8);
    }
    return c ^ 0xFFFFFFFFu;
}

uint32_t adler32Update(uint32_t adler, const uint8_t* data, size_t len) {
    uint32_t s1 = adler & 0xFFFFu;
    uint32_t s2 = (adler >> 16) & 0xFFFFu;
    size_t i = 0;
    while (i < len) {
        const size_t chunk = std::min<size_t>(len - i, 5552);
        for (size_t j = 0; j < chunk; ++j) {
            s1 += data[i + j];
            s2 += s1;
        }
        s1 %= 65521u;
        s2 %= 65521u;
        i += chunk;
    }
    return (s2 << 16) | s1;
}

// ---- Inflater --------------------------------------------------------------

bool Inflater::HuffTable::build(const uint8_t* lengths, int numSymbols, int maxLen) {
    maxBits = maxLen;
    count.assign(static_cast<size_t>(maxLen + 1), 0);
    for (int i = 0; i < numSymbols; ++i) {
        if (lengths[i] > maxLen) return false;
        count[lengths[i]]++;
    }
    if (count[0] == numSymbols) {
        symbol.clear();
        return true;
    }
    int left = 1;
    for (int len = 1; len <= maxLen; ++len) {
        left <<= 1;
        left -= count[len];
        if (left < 0) return false;  // over-subscribed
    }
    std::vector<int> offs(static_cast<size_t>(maxLen + 1), 0);
    for (int len = 1; len < maxLen; ++len) offs[len + 1] = offs[len] + count[len];
    symbol.assign(static_cast<size_t>(numSymbols), 0);
    for (int sym = 0; sym < numSymbols; ++sym) {
        if (lengths[sym] != 0) symbol[static_cast<size_t>(offs[lengths[sym]]++)] = sym;
    }
    return true;
}

Inflater::Inflater(DeflateFormat format) : format_(format) {
    uint8_t fl[288];
    for (int i = 0; i <= 143; ++i) fl[i] = 8;
    for (int i = 144; i <= 255; ++i) fl[i] = 9;
    for (int i = 256; i <= 279; ++i) fl[i] = 7;
    for (int i = 280; i <= 287; ++i) fl[i] = 8;
    fixedLitTable_.build(fl, 288, 15);
    uint8_t fd[32];
    std::memset(fd, 5, sizeof(fd));
    fixedDistTable_.build(fd, 32, 15);
    state_ = (format_ == DeflateFormat::Raw) ? State::BlockHeader : State::Header;
}

bool Inflater::ensureBits(int n) {
    while (bitCount_ < n) {
        if (inPos_ >= inBuf_.size()) return false;
        bitBuf_ |= static_cast<uint64_t>(inBuf_[inPos_++]) << bitCount_;
        bitCount_ += 8;
    }
    return true;
}

uint32_t Inflater::peekBits(int n) const {
    return static_cast<uint32_t>(bitBuf_ & ((uint64_t{1} << n) - 1));
}

void Inflater::dropBits(int n) {
    bitBuf_ >>= n;
    bitCount_ -= n;
}

void Inflater::alignToByte() {
    const int rem = bitCount_ & 7;
    if (rem > 0) dropBits(rem);
}

bool Inflater::readByte(uint8_t& b) {
    if (bitCount_ >= 8) {
        b = static_cast<uint8_t>(bitBuf_ & 0xFFu);
        dropBits(8);
        return true;
    }
    if (inPos_ >= inBuf_.size()) return false;
    b = inBuf_[inPos_++];
    return true;
}

// Returns: 1 = decoded symbol into outSym, 0 = need more bits, -1 = invalid code.
int Inflater::decodeSymbol(const HuffTable& t, int& outSym) {
    int code = 0;
    int first = 0;
    int index = 0;
    for (int len = 1; len <= t.maxBits; ++len) {
        if (!ensureBits(len)) return 0;
        const int bit = static_cast<int>((bitBuf_ >> (len - 1)) & 1u);
        code = (code << 1) | bit;
        const int cnt = t.count[static_cast<size_t>(len)];
        if (code - cnt < first) {
            outSym = t.symbol[static_cast<size_t>(index + (code - first))];
            dropBits(len);
            return 1;
        }
        index += cnt;
        first = (first + cnt) << 1;
    }
    return -1;
}

bool Inflater::emitByte(uint8_t b, std::vector<uint8_t>& out, std::string& err) {
    if (static_cast<size_t>(totalOut_) >= maxOutput_) {
        err = "DecompressionStream: output limit exceeded";
        state_ = State::Error;
        return false;
    }
    out.push_back(b);
    window_[winPos_] = b;
    winPos_ = (winPos_ + 1) & 32767u;
    ++totalOut_;
    if (format_ == DeflateFormat::Gzip) crc_ = crc32Update(crc_, &b, 1);
    else if (format_ == DeflateFormat::Zlib) adler_ = adler32Update(adler_, &b, 1);
    return true;
}

bool Inflater::parseHeader(std::string& err) {
    const size_t avail = inBuf_.size() - inPos_;
    if (format_ == DeflateFormat::Zlib) {
        if (avail < 2) return false;
        const uint8_t cmf = inBuf_[inPos_];
        const uint8_t flg = inBuf_[inPos_ + 1];
        if ((cmf & 0x0Fu) != 8u || (cmf >> 4) > 7u ||
            ((static_cast<uint32_t>(cmf) << 8) | flg) % 31u != 0 || (flg & 0x20u) != 0) {
            err = "DecompressionStream: invalid zlib header";
            state_ = State::Error;
            return false;
        }
        inPos_ += 2;
        state_ = State::BlockHeader;
        return true;
    }
    // GZIP (RFC 1952)
    if (avail < 10) return false;
    size_t p = inPos_;
    if (inBuf_[p] != 0x1Fu || inBuf_[p + 1] != 0x8Bu || inBuf_[p + 2] != 8u) {
        err = "DecompressionStream: invalid gzip header";
        state_ = State::Error;
        return false;
    }
    const uint8_t flg = inBuf_[p + 3];
    if ((flg & 0xE0u) != 0) {
        err = "DecompressionStream: reserved gzip header flags set";
        state_ = State::Error;
        return false;
    }
    p += 10;
    if (flg & 0x04u) {  // FEXTRA
        if (p + 2 > inBuf_.size()) return false;
        const uint16_t xlen = static_cast<uint16_t>(inBuf_[p] | (inBuf_[p + 1] << 8));
        p += 2;
        if (p + xlen > inBuf_.size()) return false;
        p += xlen;
    }
    if (flg & 0x08u) {  // FNAME
        while (p < inBuf_.size() && inBuf_[p] != 0) ++p;
        if (p >= inBuf_.size()) return false;
        ++p;
    }
    if (flg & 0x10u) {  // FCOMMENT
        while (p < inBuf_.size() && inBuf_[p] != 0) ++p;
        if (p >= inBuf_.size()) return false;
        ++p;
    }
    if (flg & 0x02u) {  // FHCRC
        if (p + 2 > inBuf_.size()) return false;
        p += 2;
    }
    inPos_ = p;
    state_ = State::BlockHeader;
    return true;
}

bool Inflater::parseTrailer(std::string& err) {
    alignToByte();
    const size_t need = (format_ == DeflateFormat::Gzip) ? 8 : 4;
    if (!ensureBits(static_cast<int>(need * 8))) return false;
    uint8_t t[8];
    for (size_t i = 0; i < need; ++i) readByte(t[i]);
    if (format_ == DeflateFormat::Zlib) {
        const uint32_t expected = (static_cast<uint32_t>(t[0]) << 24) |
                                  (static_cast<uint32_t>(t[1]) << 16) |
                                  (static_cast<uint32_t>(t[2]) << 8) | t[3];
        if (expected != adler_) {
            err = "DecompressionStream: zlib checksum mismatch";
            state_ = State::Error;
            return false;
        }
    } else if (format_ == DeflateFormat::Gzip) {
        const uint32_t expectedCrc = static_cast<uint32_t>(t[0]) |
                                     (static_cast<uint32_t>(t[1]) << 8) |
                                     (static_cast<uint32_t>(t[2]) << 16) |
                                     (static_cast<uint32_t>(t[3]) << 24);
        const uint32_t expectedSize = static_cast<uint32_t>(t[4]) |
                                      (static_cast<uint32_t>(t[5]) << 8) |
                                      (static_cast<uint32_t>(t[6]) << 16) |
                                      (static_cast<uint32_t>(t[7]) << 24);
        if (expectedCrc != crc_ || expectedSize != totalOut_) {
            err = "DecompressionStream: gzip checksum or length mismatch";
            state_ = State::Error;
            return false;
        }
    }
    state_ = State::Done;
    return true;
}

bool Inflater::step(std::vector<uint8_t>& out, std::string& err) {
    switch (state_) {
        case State::Header:
            return parseHeader(err);
        case State::BlockHeader: {
            if (!ensureBits(3)) return false;
            finalBlock_ = (peekBits(1) != 0);
            dropBits(1);
            const uint32_t btype = peekBits(2);
            dropBits(2);
            if (btype == 0) {
                alignToByte();
                state_ = State::StoredLen;
            } else if (btype == 1) {
                usingFixed_ = true;
                state_ = State::DecodeSym;
            } else if (btype == 2) {
                usingFixed_ = false;
                state_ = State::DynHeader;
            } else {
                err = "DecompressionStream: invalid deflate block type";
                state_ = State::Error;
                return false;
            }
            return true;
        }
        case State::StoredLen: {
            if (!ensureBits(32)) return false;
            const uint16_t len = static_cast<uint16_t>(peekBits(16));
            dropBits(16);
            const uint16_t nlen = static_cast<uint16_t>(peekBits(16));
            dropBits(16);
            if (static_cast<uint16_t>(len ^ 0xFFFFu) != nlen) {
                err = "DecompressionStream: invalid stored block length";
                state_ = State::Error;
                return false;
            }
            storedRem_ = len;
            state_ = (storedRem_ == 0) ? (finalBlock_ ? (format_ == DeflateFormat::Raw ? State::Done : State::Trailer) : State::BlockHeader)
                                       : State::StoredData;
            return true;
        }
        case State::StoredData: {
            uint8_t b = 0;
            while (storedRem_ > 0) {
                if (!readByte(b)) return false;
                if (!emitByte(b, out, err)) return false;
                --storedRem_;
            }
            state_ = finalBlock_ ? (format_ == DeflateFormat::Raw ? State::Done : State::Trailer)
                                 : State::BlockHeader;
            return true;
        }
        case State::DynHeader: {
            if (!ensureBits(14)) return false;
            nLit_ = static_cast<int>(peekBits(5)) + 257;
            dropBits(5);
            nDist_ = static_cast<int>(peekBits(5)) + 1;
            dropBits(5);
            nCode_ = static_cast<int>(peekBits(4)) + 4;
            dropBits(4);
            if (nLit_ > 286 || nDist_ > 30) {
                err = "DecompressionStream: invalid dynamic Huffman counts";
                state_ = State::Error;
                return false;
            }
            std::memset(codeLens_, 0, sizeof(codeLens_));
            idx_ = 0;
            state_ = State::DynCodeLens;
            return true;
        }
        case State::DynCodeLens: {
            while (idx_ < nCode_) {
                if (!ensureBits(3)) return false;
                codeLens_[kCodeLenOrder[idx_++]] = static_cast<uint8_t>(peekBits(3));
                dropBits(3);
            }
            if (!codeLenTable_.build(codeLens_, 19, 7)) {
                err = "DecompressionStream: invalid code length tree";
                state_ = State::Error;
                return false;
            }
            std::memset(treeLens_, 0, sizeof(treeLens_));
            idx_ = 0;
            state_ = State::DynTreeLens;
            return true;
        }
        case State::DynTreeLens: {
            const int total = nLit_ + nDist_;
            while (idx_ < total) {
                const uint64_t savedBuf = bitBuf_;
                const int savedCnt = bitCount_;
                const size_t savedPos = inPos_;
                int sym = 0;
                const int rc = decodeSymbol(codeLenTable_, sym);
                if (rc == 0) {
                    bitBuf_ = savedBuf;
                    bitCount_ = savedCnt;
                    inPos_ = savedPos;
                    return false;
                }
                if (rc < 0) {
                    err = "DecompressionStream: invalid symbol in code length stream";
                    state_ = State::Error;
                    return false;
                }
                if (sym < 16) {
                    treeLens_[idx_++] = static_cast<uint8_t>(sym);
                } else {
                    const int extraBits = (sym == 16) ? 2 : (sym == 17 ? 3 : 7);
                    if (!ensureBits(extraBits)) {
                        bitBuf_ = savedBuf;
                        bitCount_ = savedCnt;
                        inPos_ = savedPos;
                        return false;
                    }
                    const int extra = static_cast<int>(peekBits(extraBits));
                    dropBits(extraBits);
                    const int repeat = (sym == 16) ? (3 + extra) : (sym == 17 ? (3 + extra) : (11 + extra));
                    uint8_t val = 0;
                    if (sym == 16) {
                        if (idx_ == 0) {
                            err = "DecompressionStream: repeat with no previous length";
                            state_ = State::Error;
                            return false;
                        }
                        val = treeLens_[idx_ - 1];
                    }
                    if (idx_ + repeat > total) {
                        err = "DecompressionStream: code length repeat overflow";
                        state_ = State::Error;
                        return false;
                    }
                    for (int r = 0; r < repeat; ++r) treeLens_[idx_++] = val;
                }
            }
            if (treeLens_[256] == 0 ||
                !litLenTable_.build(treeLens_, nLit_, 15) ||
                !distTable_.build(treeLens_ + nLit_, nDist_, 15)) {
                err = "DecompressionStream: invalid dynamic Huffman trees";
                state_ = State::Error;
                return false;
            }
            state_ = State::DecodeSym;
            return true;
        }
        case State::DecodeSym: {
            const HuffTable& lt = usingFixed_ ? fixedLitTable_ : litLenTable_;
            for (;;) {
                int sym = 0;
                const int rc = decodeSymbol(lt, sym);
                if (rc == 0) return false;
                if (rc < 0 || sym > 285) {
                    err = "DecompressionStream: invalid literal/length symbol";
                    state_ = State::Error;
                    return false;
                }
                if (sym < 256) {
                    if (!emitByte(static_cast<uint8_t>(sym), out, err)) return false;
                } else if (sym == 256) {
                    state_ = finalBlock_ ? (format_ == DeflateFormat::Raw ? State::Done : State::Trailer)
                                         : State::BlockHeader;
                    return true;
                } else {
                    const int lc = sym - 257;
                    matchLen_ = kLenBase[lc];
                    matchLenExtra_ = kLenExtra[lc];
                    state_ = (matchLenExtra_ > 0) ? State::CopyLenExtra : State::CopyDist;
                    return true;
                }
            }
        }
        case State::CopyLenExtra: {
            if (!ensureBits(matchLenExtra_)) return false;
            matchLen_ += static_cast<int>(peekBits(matchLenExtra_));
            dropBits(matchLenExtra_);
            state_ = State::CopyDist;
            return true;
        }
        case State::CopyDist: {
            const HuffTable& dt = usingFixed_ ? fixedDistTable_ : distTable_;
            int dsym = 0;
            const int rc = decodeSymbol(dt, dsym);
            if (rc == 0) return false;
            if (rc < 0 || dsym >= 30) {
                err = "DecompressionStream: invalid distance symbol";
                state_ = State::Error;
                return false;
            }
            matchDist_ = kDistBase[dsym];
            matchDistExtra_ = kDistExtra[dsym];
            state_ = (matchDistExtra_ > 0) ? State::CopyDistExtra : State::DecodeSym;
            if (matchDistExtra_ == 0) {
                if (static_cast<uint32_t>(matchDist_) > totalOut_) {
                    err = "DecompressionStream: distance exceeds output";
                    state_ = State::Error;
                    return false;
                }
                for (int i = 0; i < matchLen_; ++i) {
                    const uint8_t b = window_[(winPos_ - static_cast<size_t>(matchDist_)) & 32767u];
                    if (!emitByte(b, out, err)) return false;
                }
            }
            return true;
        }
        case State::CopyDistExtra: {
            if (!ensureBits(matchDistExtra_)) return false;
            matchDist_ += static_cast<int>(peekBits(matchDistExtra_));
            dropBits(matchDistExtra_);
            if (static_cast<uint32_t>(matchDist_) > totalOut_) {
                err = "DecompressionStream: distance exceeds output";
                state_ = State::Error;
                return false;
            }
            for (int i = 0; i < matchLen_; ++i) {
                const uint8_t b = window_[(winPos_ - static_cast<size_t>(matchDist_)) & 32767u];
                if (!emitByte(b, out, err)) return false;
            }
            state_ = State::DecodeSym;
            return true;
        }
        case State::Trailer:
            return parseTrailer(err);
        case State::Done:
        case State::Error:
            return false;
    }
    return false;
}

void Inflater::compactInput() {
    if (inPos_ == 0) return;
    if (inPos_ >= inBuf_.size()) {
        inBuf_.clear();
        inPos_ = 0;
    } else if (inPos_ >= 4096) {
        inBuf_.erase(inBuf_.begin(), inBuf_.begin() + static_cast<std::ptrdiff_t>(inPos_));
        inPos_ = 0;
    }
}

bool Inflater::push(const uint8_t* data, size_t len, std::vector<uint8_t>& out, std::string& err) {
    if (state_ == State::Error) {
        err = "DecompressionStream: stream already errored";
        return false;
    }
    if (len > 0) {
        if (state_ == State::Done) {
            err = "DecompressionStream: unexpected trailing data after end of stream";
            state_ = State::Error;
            return false;
        }
        inBuf_.insert(inBuf_.end(), data, data + len);
    }
    while (state_ != State::Done && state_ != State::Error) {
        if (!step(out, err)) break;
    }
    compactInput();
    if (state_ == State::Error) {
        if (err.empty()) err = "DecompressionStream: output limit exceeded";
        return false;
    }
    if (state_ == State::Done) {
        alignToByte();
        if (bitCount_ >= 8 || inPos_ < inBuf_.size()) {
            err = "DecompressionStream: trailing bytes after compressed stream";
            state_ = State::Error;
            return false;
        }
    }
    return true;
}

bool Inflater::finish(std::vector<uint8_t>& out, std::string& err) {
    if (!push(nullptr, 0, out, err)) return false;
    if (state_ != State::Done) {
        err = "DecompressionStream: unexpected end of compressed stream";
        state_ = State::Error;
        return false;
    }
    return true;
}

bool inflateRawExact(const uint8_t* data, size_t len, uint32_t expectedLen, std::string& out) {
    out.clear();
    if (len > 0 && !data) return false;
    if (expectedLen > kMaxInflateSourceBytes) return false;
    if (expectedLen == 0) return len == 0;
    std::vector<uint8_t> buf;
    buf.reserve(std::min<size_t>(expectedLen, 1u << 20));
    Inflater inf(DeflateFormat::Raw);
    inf.setMaxOutput(expectedLen);
    std::string err;
    if (!inf.push(data, len, buf, err) || !inf.finish(buf, err) || buf.size() != expectedLen) {
        return false;
    }
    out.assign(reinterpret_cast<const char*>(buf.data()), buf.size());
    return true;
}

}  // namespace bronze::support::deflate
