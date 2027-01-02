// The stack maps of compiled code that brass did not load itself: an object
// linked into a program, or a module image a host loaded. A JIT registers its
// maps in brass's code registry as it loads code; for the rest, each
// function's encoded map rides in its bronze_code_range (bronze_abi.h), and
// registering the ranges hands them to the same registry. A collection's
// stack walk then finds the Values these functions' frames hold, whichever
// way the code came to be in the process.

#include "runtime/code_stack_maps.h"
#include "support/deflate.h"

#include <brass/gc/code_stack_maps.hpp>
#include <brass/gc/stack_map.hpp>

#include <algorithm>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace bronze::runtime {

namespace {

struct Registrations {
    std::mutex mu;
    // Per registered range table, the registry tokens (unchunked, chunked).
    std::unordered_map<const bronze_code_range*,
                       std::pair<std::shared_ptr<const void>, std::shared_ptr<const void>>> tokens;
};

Registrations& registrations() {
    static auto* r = new Registrations();
    return *r;
}

bool inflateStackMapChunk(uint8_t codec, std::span<const uint8_t> compressed,
                          uint32_t rawSize, std::vector<uint8_t>& out) {
    if (codec != 1 || rawSize == 0 || rawSize > support::deflate::kMaxInflateSourceBytes) return false;
    out.clear();
    out.reserve(std::min<size_t>(rawSize, 1u << 20));
    support::deflate::Inflater inf(support::deflate::DeflateFormat::Raw);
    inf.setMaxOutput(rawSize);
    std::string err;
    const bool ok = inf.push(compressed.data(), compressed.size(), out, err) &&
                    inf.finish(out, err) &&
                    out.size() == rawSize;
    if (!ok) out.clear();
    return ok;
}

}  // namespace

void registerCodeStackMaps(const bronze_code_range* ranges, uint32_t count) {
    if (!ranges || count == 0) return;
    Registrations& r = registrations();
    std::lock_guard<std::mutex> lock(r.mu);
    if (r.tokens.count(ranges)) return;
    // The encoded maps stay where they are, in the image beside the code
    // (it outlives the registration: unregisterCodeStackMaps comes first),
    // and each is decoded only when a collection's stack walk meets its
    // function: most of a runtime's functions never are.
    std::vector<brass::EncodedCodeStackMap> encoded;
    std::vector<brass::ChunkedCodeStackMap> chunked;
    for (uint32_t i = 0; i < count; ++i) {
        const bronze_code_range& range = ranges[i];
        if (!range.stack_map || !range.code_start) continue;
        const bool isChunked = (range.flags & BRONZE_CODE_RANGE_SM_CHUNKED) != 0;
        if (!isChunked && range.stack_map_size == 0) continue;
        const auto start = reinterpret_cast<uintptr_t>(range.code_start);
        // Code whose maps its loader registered already (a JIT's).
        if (brass::code_stack_maps_cover(start)) continue;
        if (isChunked) {
            chunked.push_back({start, range.code_size, range.stack_map, range.stack_map_size});
        } else {
            encoded.push_back({start, range.code_size, range.stack_map, range.stack_map_size});
        }
    }
    if (encoded.empty() && chunked.empty()) return;
    std::shared_ptr<const void> encTok;
    std::shared_ptr<const void> chkTok;
    if (!encoded.empty()) encTok = brass::register_encoded_code_stack_maps(encoded);
    if (!chunked.empty()) chkTok = brass::register_chunked_code_stack_maps(chunked, &inflateStackMapChunk);
    if (encTok || chkTok) r.tokens.emplace(ranges, std::make_pair(std::move(encTok), std::move(chkTok)));
}

void unregisterCodeStackMaps(const bronze_code_range* ranges) {
    if (!ranges) return;
    Registrations& r = registrations();
    std::lock_guard<std::mutex> lock(r.mu);
    r.tokens.erase(ranges);
}

}  // namespace bronze::runtime
