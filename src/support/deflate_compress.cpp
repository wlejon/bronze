#include "support/deflate.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <queue>
#include <utility>
#include <vector>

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

uint32_t reverseBits(uint32_t v, int bits) {
    uint32_t r = 0;
    for (int i = 0; i < bits; ++i) {
        r = (r << 1) | (v & 1u);
        v >>= 1;
    }
    return r;
}

struct HuffCode {
    uint16_t code = 0;
    uint8_t bits = 0;
};

const std::array<HuffCode, 288>& fixedLitEnc() {
    static const std::array<HuffCode, 288> kTbl = [] {
        std::array<HuffCode, 288> t{};
        for (int i = 0; i <= 143; ++i) t[i] = {static_cast<uint16_t>(reverseBits(0x30u + i, 8)), 8};
        for (int i = 144; i <= 255; ++i) t[i] = {static_cast<uint16_t>(reverseBits(0x190u + (i - 144), 9)), 9};
        for (int i = 256; i <= 279; ++i) t[i] = {static_cast<uint16_t>(reverseBits(i - 256, 7)), 7};
        for (int i = 280; i <= 287; ++i) t[i] = {static_cast<uint16_t>(reverseBits(0xC0u + (i - 280), 8)), 8};
        return t;
    }();
    return kTbl;
}

const std::array<HuffCode, 30>& fixedDistEnc() {
    static const std::array<HuffCode, 30> kTbl = [] {
        std::array<HuffCode, 30> t{};
        for (int i = 0; i < 30; ++i) t[i] = {static_cast<uint16_t>(reverseBits(static_cast<uint32_t>(i), 5)), 5};
        return t;
    }();
    return kTbl;
}

int lengthToCode(int len) {
    for (int i = 0; i < 28; ++i) {
        if (len < kLenBase[i + 1]) return i;
    }
    return 28;
}

int distToCode(int dist) {
    for (int i = 0; i < 29; ++i) {
        if (dist < kDistBase[i + 1]) return i;
    }
    return 29;
}

struct Token {
    uint16_t litOrLen;
    uint16_t dist;  // 0 = literal byte, >0 = match (litOrLen in 3..258)
};

struct RleSym {
    uint8_t sym;
    uint8_t extra;
    uint8_t extraBits;
};

// Deterministic length-limited canonical Huffman code-length builder (RFC 1951).
void buildLimitedLengths(const uint32_t* freqs, int n, int maxBits, uint8_t* outLens) {
    std::memset(outLens, 0, static_cast<size_t>(n));
    struct Active {
        uint32_t freq;
        int sym;
        int len;
    };
    std::vector<Active> active;
    active.reserve(static_cast<size_t>(n));
    for (int i = 0; i < n; ++i) {
        if (freqs[i] > 0) active.push_back({freqs[i], i, 0});
    }
    if (active.empty()) return;
    if (active.size() == 1) {
        outLens[active[0].sym] = 1;
        return;
    }

    struct Node {
        uint64_t freq;
        int left;
        int right;
        int activeIdx;
    };
    std::vector<Node> nodes;
    nodes.reserve(active.size() * 2);
    struct HeapItem {
        uint64_t freq;
        int nodeIdx;
        bool operator>(const HeapItem& o) const {
            return freq != o.freq ? freq > o.freq : nodeIdx > o.nodeIdx;
        }
    };
    std::priority_queue<HeapItem, std::vector<HeapItem>, std::greater<HeapItem>> pq;
    for (size_t i = 0; i < active.size(); ++i) {
        const int ni = static_cast<int>(nodes.size());
        nodes.push_back({active[i].freq, -1, -1, static_cast<int>(i)});
        pq.push({active[i].freq, ni});
    }
    while (pq.size() > 1) {
        const HeapItem a = pq.top(); pq.pop();
        const HeapItem b = pq.top(); pq.pop();
        const int ni = static_cast<int>(nodes.size());
        nodes.push_back({a.freq + b.freq, a.nodeIdx, b.nodeIdx, -1});
        pq.push({a.freq + b.freq, ni});
    }

    // Iterative DFS to compute leaf depths.
    std::vector<std::pair<int, int>> stack;
    stack.reserve(active.size() * 2);
    stack.push_back({pq.top().nodeIdx, 0});
    while (!stack.empty()) {
        const auto [ni, depth] = stack.back();
        stack.pop_back();
        const Node& nd = nodes[static_cast<size_t>(ni)];
        if (nd.activeIdx >= 0) {
            active[static_cast<size_t>(nd.activeIdx)].len = std::min(std::max(depth, 1), maxBits);
        } else {
            stack.push_back({nd.left, depth + 1});
            stack.push_back({nd.right, depth + 1});
        }
    }

    const uint64_t target = uint64_t{1} << maxBits;
    uint64_t kraft = 0;
    for (const Active& a : active) kraft += uint64_t{1} << (maxBits - a.len);

    // Fix over-subscription (from clamping depths > maxBits).
    while (kraft > target) {
        int pick = -1;
        for (size_t i = 0; i < active.size(); ++i) {
            if (active[i].len >= maxBits) continue;
            if (pick < 0 ||
                active[i].len > active[pick].len ||
                (active[i].len == active[pick].len &&
                 (active[i].freq < active[pick].freq ||
                  (active[i].freq == active[pick].freq && active[i].sym > active[pick].sym)))) {
                pick = static_cast<int>(i);
            }
        }
        if (pick < 0) break;
        const int oldLen = active[static_cast<size_t>(pick)].len;
        active[static_cast<size_t>(pick)].len = oldLen + 1;
        kraft -= uint64_t{1} << (maxBits - oldLen - 1);
    }

    // Reclaim any under-subscription left by clamping.
    while (kraft < target) {
        int pick = -1;
        for (size_t i = 0; i < active.size(); ++i) {
            const int l = active[i].len;
            if (l <= 1) continue;
            const uint64_t gain = uint64_t{1} << (maxBits - l);
            if (kraft + gain > target) continue;
            if (pick < 0 ||
                active[i].freq > active[pick].freq ||
                (active[i].freq == active[pick].freq && active[i].sym < active[pick].sym)) {
                pick = static_cast<int>(i);
            }
        }
        if (pick < 0) break;
        const int oldLen = active[static_cast<size_t>(pick)].len;
        active[static_cast<size_t>(pick)].len = oldLen - 1;
        kraft += uint64_t{1} << (maxBits - oldLen);
    }

    for (const Active& a : active) outLens[a.sym] = static_cast<uint8_t>(a.len);
}

void buildCanonicalCodes(const uint8_t* lens, int n, int maxBits, HuffCode* outCodes) {
    uint32_t blCount[16]{};
    for (int i = 0; i < n; ++i) blCount[lens[i]]++;
    blCount[0] = 0;
    uint32_t nextCode[16]{};
    uint32_t code = 0;
    for (int bits = 1; bits <= maxBits; ++bits) {
        code = (code + blCount[bits - 1]) << 1;
        nextCode[bits] = code;
    }
    for (int sym = 0; sym < n; ++sym) {
        const uint8_t l = lens[sym];
        if (l != 0) {
            outCodes[sym] = {static_cast<uint16_t>(reverseBits(nextCode[l], l)), l};
            nextCode[l]++;
        } else {
            outCodes[sym] = {0, 0};
        }
    }
}

void rleEncodeLengths(const uint8_t* lens, int total, std::vector<RleSym>& rle, uint32_t clFreq[19]) {
    int i = 0;
    while (i < total) {
        const uint8_t cur = lens[i];
        int run = 1;
        while (i + run < total && lens[i + run] == cur) ++run;
        const int origRun = run;
        if (cur == 0) {
            while (run >= 11) {
                const int chunk = std::min(run, 138);
                rle.push_back({18, static_cast<uint8_t>(chunk - 11), 7});
                clFreq[18]++;
                run -= chunk;
            }
            if (run >= 3) {
                rle.push_back({17, static_cast<uint8_t>(run - 3), 3});
                clFreq[17]++;
                run = 0;
            }
            while (run-- > 0) {
                rle.push_back({0, 0, 0});
                clFreq[0]++;
            }
        } else {
            rle.push_back({cur, 0, 0});
            clFreq[cur]++;
            --run;
            while (run >= 3) {
                const int chunk = std::min(run, 6);
                rle.push_back({16, static_cast<uint8_t>(chunk - 3), 2});
                clFreq[16]++;
                run -= chunk;
            }
            while (run-- > 0) {
                rle.push_back({cur, 0, 0});
                clFreq[cur]++;
            }
        }
        i += origRun;
    }
}

uint64_t dataBitsFor(const uint32_t litFreq[286], const uint32_t distFreq[30],
                     const uint8_t* litLens, const uint8_t* distLens) {
    uint64_t bits = 0;
    for (int i = 0; i < 286; ++i) {
        if (litFreq[i] == 0) continue;
        bits += static_cast<uint64_t>(litFreq[i]) * litLens[i];
        if (i >= 257) bits += static_cast<uint64_t>(litFreq[i]) * kLenExtra[i - 257];
    }
    for (int i = 0; i < 30; ++i) {
        if (distFreq[i] == 0) continue;
        bits += static_cast<uint64_t>(distFreq[i]) * (distLens[i] + kDistExtra[i]);
    }
    return bits;
}

uint64_t storedBitsFor(size_t len, int bitCount) {
    const size_t numSub = std::max<size_t>(1, (len + 65534) / 65535);
    const uint64_t firstPad = static_cast<uint64_t>((8 - ((bitCount + 3) & 7)) & 7);
    return 3 + firstPad + 32 + (numSub - 1) * 40 + static_cast<uint64_t>(len) * 8;
}

}  // namespace

// ---- Deflater --------------------------------------------------------------

Deflater::Deflater(DeflateFormat format) : format_(format) {}

void Deflater::writeHeaderIfNeeded(std::vector<uint8_t>& out) {
    if (headerWritten_) return;
    headerWritten_ = true;
    if (format_ == DeflateFormat::Zlib) {
        out.push_back(0x78u);  // CMF: deflate, 32K window
        out.push_back(0x9Cu);  // FLG: default level, FCHECK valid
    } else if (format_ == DeflateFormat::Gzip) {
        static constexpr uint8_t kGzipHdr[10] = {
            0x1Fu, 0x8Bu, 0x08u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0xFFu,
        };
        out.insert(out.end(), kGzipHdr, kGzipHdr + 10);
    }
}

void Deflater::putBits(uint32_t val, int nbits, std::vector<uint8_t>& out) {
    bitBuf_ |= (static_cast<uint64_t>(val) << bitCount_);
    bitCount_ += nbits;
    while (bitCount_ >= 8) {
        out.push_back(static_cast<uint8_t>(bitBuf_ & 0xFFu));
        bitBuf_ >>= 8;
        bitCount_ -= 8;
    }
}

void Deflater::flushBitsToByte(std::vector<uint8_t>& out) {
    if (bitCount_ > 0) {
        out.push_back(static_cast<uint8_t>(bitBuf_ & 0xFFu));
        bitBuf_ = 0;
        bitCount_ = 0;
    }
}

void Deflater::emitStoredBlock(const uint8_t* data, size_t len, bool isFinal,
                               std::vector<uint8_t>& out) {
    size_t off = 0;
    do {
        const size_t n = std::min<size_t>(len - off, 65535);
        const bool lastChunk = isFinal && (off + n == len);
        putBits(lastChunk ? 1u : 0u, 1, out);
        putBits(0u, 2, out);  // BTYPE = 00 (stored)
        flushBitsToByte(out);
        const uint16_t l16 = static_cast<uint16_t>(n);
        const uint16_t nl16 = static_cast<uint16_t>(~l16);
        out.push_back(static_cast<uint8_t>(l16 & 0xFFu));
        out.push_back(static_cast<uint8_t>(l16 >> 8));
        out.push_back(static_cast<uint8_t>(nl16 & 0xFFu));
        out.push_back(static_cast<uint8_t>(nl16 >> 8));
        if (n > 0) out.insert(out.end(), data + off, data + off + n);
        off += n;
    } while (off < len);
}

void Deflater::emitCompressedBlock(const uint8_t* data, size_t histLen, size_t len, bool isFinal,
                                   std::vector<uint8_t>& out) {
    constexpr uint32_t kHashSize = 32768;
    constexpr uint32_t kHashMask = kHashSize - 1;
    const size_t totalLen = histLen + len;
    std::vector<int32_t> head(kHashSize, -1);
    std::vector<int32_t> prev(totalLen, -1);
    auto hash3 = [&](size_t i) -> uint32_t {
        return (((static_cast<uint32_t>(data[i]) << 10) ^
                 (static_cast<uint32_t>(data[i + 1]) << 5) ^
                 static_cast<uint32_t>(data[i + 2])) * 0x9E3779B1u >> 17) & kHashMask;
    };
    auto findBest = [&](size_t pos, int32_t startCur, int& outLen, int& outDist) {
        outLen = 0;
        outDist = 0;
        if (pos + 3 > totalLen) return;
        const int maxLen = static_cast<int>(std::min<size_t>(258, totalLen - pos));
        int32_t cur = startCur;
        int steps = 0;
        while (cur >= 0 && steps < 48) {
            const int dist = static_cast<int>(pos) - cur;
            if (dist > 32768) break;
            if (data[cur] == data[pos] && data[cur + 1] == data[pos + 1] &&
                data[cur + 2] == data[pos + 2]) {
                int ml = 3;
                while (ml < maxLen && data[cur + ml] == data[pos + ml]) ++ml;
                if (ml > outLen) {
                    outLen = ml;
                    outDist = dist;
                    if (ml >= 128) break;
                }
            }
            cur = prev[static_cast<size_t>(cur)];
            ++steps;
        }
    };
    auto insertPos = [&](size_t p) -> int32_t {
        if (p + 3 > totalLen) return -1;
        const uint32_t h = hash3(p);
        const int32_t old = head[h];
        prev[p] = old;
        head[h] = static_cast<int32_t>(p);
        return old;
    };

    for (size_t p = 0; p < histLen; ++p) insertPos(p);

    std::vector<Token> tokens;
    tokens.reserve(len / 2 + 1);
    uint32_t litFreq[286]{};
    uint32_t distFreq[30]{};
    litFreq[256] = 1;

    size_t pos = histLen;
    while (pos < totalLen) {
        const int32_t oldHead = insertPos(pos);
        int bestLen = 0;
        int bestDist = 0;
        findBest(pos, oldHead, bestLen, bestDist);
        if (bestLen >= 3 && bestLen < 24 && pos + 4 <= totalLen) {
            int nextLen = 0;
            int nextDist = 0;
            const int32_t nextHead = head[hash3(pos + 1)];
            findBest(pos + 1, nextHead, nextLen, nextDist);
            if (nextLen >= bestLen + 1) {
                tokens.push_back({data[pos], 0});
                litFreq[data[pos]]++;
                ++pos;
                continue;
            }
        }
        if (bestLen >= 3) {
            tokens.push_back({static_cast<uint16_t>(bestLen), static_cast<uint16_t>(bestDist)});
            litFreq[257 + lengthToCode(bestLen)]++;
            distFreq[distToCode(bestDist)]++;
            for (int k = 1; k < bestLen; ++k) insertPos(pos + static_cast<size_t>(k));
            pos += static_cast<size_t>(bestLen);
        } else {
            tokens.push_back({data[pos], 0});
            litFreq[data[pos]]++;
            ++pos;
        }
    }

    // 1) Fixed Huffman cost
    uint8_t fixedLitLens[286];
    uint8_t fixedDistLens[30];
    for (int i = 0; i <= 143; ++i) fixedLitLens[i] = 8;
    for (int i = 144; i <= 255; ++i) fixedLitLens[i] = 9;
    for (int i = 256; i <= 279; ++i) fixedLitLens[i] = 7;
    for (int i = 280; i <= 285; ++i) fixedLitLens[i] = 8;
    std::memset(fixedDistLens, 5, sizeof(fixedDistLens));
    const uint64_t fixedBits = 3 + dataBitsFor(litFreq, distFreq, fixedLitLens, fixedDistLens);

    // 2) Dynamic Huffman trees & exact cost
    uint8_t dynLitLens[286]{};
    uint8_t dynDistLens[30]{};
    buildLimitedLengths(litFreq, 286, 15, dynLitLens);
    buildLimitedLengths(distFreq, 30, 15, dynDistLens);
    int hlit = 257;
    for (int i = 285; i >= 257; --i) {
        if (dynLitLens[i] != 0) { hlit = i + 1; break; }
    }
    int hdist = 1;
    for (int i = 29; i >= 1; --i) {
        if (dynDistLens[i] != 0) { hdist = i + 1; break; }
    }
    uint8_t combined[286 + 30];
    std::memcpy(combined, dynLitLens, static_cast<size_t>(hlit));
    std::memcpy(combined + hlit, dynDistLens, static_cast<size_t>(hdist));
    std::vector<RleSym> rle;
    rle.reserve(static_cast<size_t>(hlit + hdist));
    uint32_t clFreq[19]{};
    rleEncodeLengths(combined, hlit + hdist, rle, clFreq);
    uint8_t clLens[19]{};
    buildLimitedLengths(clFreq, 19, 7, clLens);
    int hclen = 4;
    for (int i = 18; i >= 4; --i) {
        if (clLens[kCodeLenOrder[i]] != 0) { hclen = i + 1; break; }
    }
    uint64_t treeBits = 3 + 5 + 5 + 4 + static_cast<uint64_t>(hclen) * 3;
    for (const RleSym& r : rle) treeBits += clLens[r.sym] + r.extraBits;
    const uint64_t dynBits = treeBits + dataBitsFor(litFreq, distFreq, dynLitLens, dynDistLens);

    // 3) Stored block exact cost
    const uint64_t stBits = storedBitsFor(len, bitCount_);

    if (stBits <= fixedBits && stBits <= dynBits) {
        emitStoredBlock(data + histLen, len, isFinal, out);
        return;
    }

    auto emitTokens = [&](const HuffCode* litCodes, const HuffCode* distCodes) {
        for (const Token& t : tokens) {
            if (t.dist == 0) {
                const HuffCode& c = litCodes[t.litOrLen];
                putBits(c.code, c.bits, out);
            } else {
                const int lc = lengthToCode(t.litOrLen);
                const HuffCode& le = litCodes[257 + lc];
                putBits(le.code, le.bits, out);
                if (kLenExtra[lc] > 0) {
                    putBits(static_cast<uint32_t>(t.litOrLen - kLenBase[lc]), kLenExtra[lc], out);
                }
                const int dc = distToCode(t.dist);
                const HuffCode& de = distCodes[dc];
                putBits(de.code, de.bits, out);
                if (kDistExtra[dc] > 0) {
                    putBits(static_cast<uint32_t>(t.dist - kDistBase[dc]), kDistExtra[dc], out);
                }
            }
        }
        const HuffCode& eob = litCodes[256];
        putBits(eob.code, eob.bits, out);
    };

    if (dynBits < fixedBits) {
        HuffCode clCodes[19];
        HuffCode dynLitCodes[286];
        HuffCode dynDistCodes[30];
        buildCanonicalCodes(clLens, 19, 7, clCodes);
        buildCanonicalCodes(dynLitLens, 286, 15, dynLitCodes);
        buildCanonicalCodes(dynDistLens, 30, 15, dynDistCodes);
        putBits(isFinal ? 1u : 0u, 1, out);
        putBits(2u, 2, out);  // BTYPE = 10 (dynamic Huffman)
        putBits(static_cast<uint32_t>(hlit - 257), 5, out);
        putBits(static_cast<uint32_t>(hdist - 1), 5, out);
        putBits(static_cast<uint32_t>(hclen - 4), 4, out);
        for (int i = 0; i < hclen; ++i) putBits(clLens[kCodeLenOrder[i]], 3, out);
        for (const RleSym& r : rle) {
            const HuffCode& c = clCodes[r.sym];
            putBits(c.code, c.bits, out);
            if (r.extraBits > 0) putBits(r.extra, r.extraBits, out);
        }
        emitTokens(dynLitCodes, dynDistCodes);
    } else {
        putBits(isFinal ? 1u : 0u, 1, out);
        putBits(1u, 2, out);  // BTYPE = 01 (fixed Huffman)
        emitTokens(fixedLitEnc().data(), fixedDistEnc().data());
    }
}

void Deflater::emitBlock(const uint8_t* data, size_t histLen, size_t len, bool isFinal,
                         std::vector<uint8_t>& out) {
    if (len == 0) {
        putBits(isFinal ? 1u : 0u, 1, out);
        putBits(1u, 2, out);
        const HuffCode& eob = fixedLitEnc()[256];
        putBits(eob.code, eob.bits, out);
        return;
    }
    if (len < 16) {
        emitStoredBlock(data + histLen, len, isFinal, out);
        return;
    }
    emitCompressedBlock(data, histLen, len, isFinal, out);
}

void Deflater::push(const uint8_t* data, size_t len, std::vector<uint8_t>& out) {
    if (finished_ || len == 0) return;
    writeHeaderIfNeeded(out);
    if (format_ == DeflateFormat::Gzip) crc_ = crc32Update(crc_, data, len);
    else if (format_ == DeflateFormat::Zlib) adler_ = adler32Update(adler_, data, len);
    totalIn_ += static_cast<uint32_t>(len);

    pending_.insert(pending_.end(), data, data + len);
    constexpr size_t kChunkLimit = 131072;
    constexpr size_t kWindowSize = 32768;
    while (pending_.size() - histLen_ >= kChunkLimit) {
        emitBlock(pending_.data(), histLen_, kChunkLimit, /*isFinal=*/false, out);
        const size_t consumed = histLen_ + kChunkLimit;
        const size_t newHist = std::min<size_t>(kWindowSize, consumed);
        const size_t drop = consumed - newHist;
        pending_.erase(pending_.begin(), pending_.begin() + static_cast<ptrdiff_t>(drop));
        histLen_ = newHist;
    }
}

void Deflater::finish(std::vector<uint8_t>& out) {
    if (finished_) return;
    finished_ = true;
    writeHeaderIfNeeded(out);
    emitBlock(pending_.data(), histLen_, pending_.size() - histLen_, /*isFinal=*/true, out);
    pending_.clear();
    histLen_ = 0;
    flushBitsToByte(out);

    if (format_ == DeflateFormat::Zlib) {
        out.push_back(static_cast<uint8_t>((adler_ >> 24) & 0xFFu));
        out.push_back(static_cast<uint8_t>((adler_ >> 16) & 0xFFu));
        out.push_back(static_cast<uint8_t>((adler_ >> 8) & 0xFFu));
        out.push_back(static_cast<uint8_t>(adler_ & 0xFFu));
    } else if (format_ == DeflateFormat::Gzip) {
        out.push_back(static_cast<uint8_t>(crc_ & 0xFFu));
        out.push_back(static_cast<uint8_t>((crc_ >> 8) & 0xFFu));
        out.push_back(static_cast<uint8_t>((crc_ >> 16) & 0xFFu));
        out.push_back(static_cast<uint8_t>((crc_ >> 24) & 0xFFu));
        out.push_back(static_cast<uint8_t>(totalIn_ & 0xFFu));
        out.push_back(static_cast<uint8_t>((totalIn_ >> 8) & 0xFFu));
        out.push_back(static_cast<uint8_t>((totalIn_ >> 16) & 0xFFu));
        out.push_back(static_cast<uint8_t>((totalIn_ >> 24) & 0xFFu));
    }
}

std::vector<uint8_t> deflateRaw(const uint8_t* data, size_t len) {
    std::vector<uint8_t> out;
    if (len == 0) return out;
    out.reserve(len / 2 + 16);
    Deflater d(DeflateFormat::Raw);
    d.push(data, len, out);
    d.finish(out);
    return out;
}

}  // namespace bronze::support::deflate
