#include "codegen-brass/brass_backend_bcr1.h"

#include "abi/bronze_abi.h"
#include "codegen-brass/brass_backend_sections.h"
#include "support/deflate.h"

#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace bronze::codegen {

namespace {

using brass::object::ObjectFile;
using brass::object::RelocKind;
using brass::object::Section;
using brass::object::SymbolBinding;
using brass::object::SymbolType;

void defineSym(ObjectFile& obj, std::string name, int32_t sectionIndex,
               size_t off, size_t size, SymbolBinding binding) {
    obj.add_symbol({std::move(name), sectionIndex, off, size, binding, SymbolType::Object});
}

void emitPtr(Section& sec, const std::string& sym) {
    if (!sym.empty()) {
        sec.relocations.push_back({sec.data.size(), RelocKind::Abs64, sym, 0});
    }
    sec.emit64(0);
}

void appendU32Le(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
}

struct MaybeCompressed {
    uint32_t rawSize = 0;
    uint32_t compSize = 0;  // 0 = stored raw
    std::vector<uint8_t> bytes;
};

MaybeCompressed deflateIfSmaller(std::vector<uint8_t> raw) {
    MaybeCompressed out;
    if (raw.empty() || raw.size() > std::numeric_limits<uint32_t>::max()) {
        out.rawSize = static_cast<uint32_t>(raw.size());
        out.bytes = std::move(raw);
        return out;
    }
    out.rawSize = static_cast<uint32_t>(raw.size());
    std::vector<uint8_t> comp = support::deflate::deflateRaw(raw.data(), raw.size());
    if (!comp.empty() && comp.size() < raw.size() && comp.size() <= std::numeric_limits<uint32_t>::max()) {
        out.compSize = static_cast<uint32_t>(comp.size());
        out.bytes = std::move(comp);
    } else {
        out.compSize = 0;
        out.bytes = std::move(raw);
    }
    return out;
}

std::string emitPtrArray(ObjectFile& obj, Section& roSec, int32_t roIdx,
                         const std::string& symName, const std::vector<std::string>& syms) {
    if (syms.empty()) return {};
    roSec.align_to(8);
    const size_t off = roSec.data.size();
    for (const std::string& s : syms) emitPtr(roSec, s);
    defineSym(obj, symName, roIdx, off, syms.size() * sizeof(void*), SymbolBinding::Local);
    return symName;
}

std::string emitBlob(ObjectFile& obj, Section& roSec, int32_t roIdx,
                     const std::string& symName, const std::vector<uint8_t>& bytes) {
    if (bytes.empty()) return {};
    roSec.align_to(4);
    const size_t off = roSec.data.size();
    roSec.emit_bytes(bytes);
    defineSym(obj, symName, roIdx, off, bytes.size(), SymbolBinding::Local);
    return symName;
}

}  // namespace

PackedDescTable collectFunctionDescriptors(const std::string& entrySymbol,
                                           const il::Module& module,
                                           const std::vector<std::string>& uniqueNames) {
    PackedDescTable out;
    out.namePool.push_back('\0');
    out.nameOffsets.emplace("", 0u);
    out.nameOff.reserve(module.functions.size());
    out.fileIdx.reserve(module.functions.size());
    out.defLine.reserve(module.functions.size());
    out.defCol.reserve(module.functions.size());
    out.flags.reserve(module.functions.size());
    out.codeSyms.reserve(module.functions.size());

    const std::vector<LineTable>& lineTables = module.lineTables;
    for (size_t i = 0; i < module.functions.size(); ++i) {
        const auto& fn = module.functions[i];
        if (fn.blocks.empty()) continue;

        std::string_view logicalName = fn.name;
        if (fn.isCoroutineBody() && logicalName.size() > 5 &&
            logicalName.substr(logicalName.size() - 5) == ".body") {
            logicalName.remove_suffix(5);
        }
        std::string_view nameStr;
        if (!fn.displayName.empty()) {
            nameStr = fn.displayName;
        } else if (uniqueNames[i] == "main" || logicalName == "main" ||
                   (fn.descFlags & BRONZE_FN_DESC_TOPLEVEL) != 0) {
            nameStr = "";
        } else if (logicalName.rfind("__anon_fn", 0) == 0) {
            nameStr = "<anonymous>";
        } else {
            nameStr = logicalName;
        }

        uint32_t nameOffset = 0;
        if (!nameStr.empty()) {
            auto [it, inserted] = out.nameOffsets.emplace(std::string(nameStr),
                                                          static_cast<uint32_t>(out.namePool.size()));
            if (inserted) {
                out.namePool.append(nameStr.data(), nameStr.size());
                out.namePool.push_back('\0');
            }
            nameOffset = it->second;
        }

        uint32_t line = 1;
        uint32_t col = 1;
        if (fn.sourceFile < lineTables.size()) {
            const SourceBuffer::LineCol lc = lineTables[fn.sourceFile].lineCol(fn.sourceBegin);
            line = lc.line;
            col = lc.column;
        }

        const uint32_t fileIndex =
            (fn.sourceFile < module.sourceFiles.size()) ? static_cast<uint32_t>(fn.sourceFile) : UINT32_MAX;
        std::string codeSym = (uniqueNames[i] == "main")
                                  ? (entrySymbol.empty() ? std::string("main") : entrySymbol)
                                  : fn.isCoroutineBody() ? uniqueNames[i]
                                                         : ("__wrapper_" + uniqueNames[i]);

        const uint32_t idx = static_cast<uint32_t>(out.codeSyms.size());
        out.nameOff.push_back(nameOffset);
        out.fileIdx.push_back(fileIndex);
        out.defLine.push_back(line);
        out.defCol.push_back(col);
        out.flags.push_back(fn.descFlags);
        out.codeSyms.push_back(std::move(codeSym));

        const std::string fnName = (uniqueNames[i] == "main")
                                       ? (entrySymbol.empty() ? std::string("main") : entrySymbol)
                                       : uniqueNames[i];
        out.fnToDescIdx[fnName] = idx;
        out.uniqueNameToDescIdx[uniqueNames[i]] = idx;
    }
    return out;
}

void emitPackedCodeTable(ObjectFile& obj, Section& roSec, int32_t roIdx,
                         const std::string& entrySymbol, const std::string& filesSym,
                         uint32_t fileCount, const PackedDescTable& descs,
                         const ChunkTable& pcChunks, const ChunkTable& smChunks,
                         const std::vector<PackedInlineFrame>& inlineFrames,
                         const std::vector<PackedRangeInput>& ranges,
                         bool allowBcr2) {
    const std::string codeRangesSymbol = (entrySymbol == "bronze_main")
                                             ? "bronze_object_code_ranges"
                                             : (entrySymbol + "_code_ranges");
    const std::string codeRangeCountSymbol = (entrySymbol == "bronze_main")
                                                 ? "bronze_object_code_range_count"
                                                 : (entrySymbol + "_code_range_count");

    if (ranges.empty()) {
        roSec.align_to(4);
        const size_t countOff = roSec.data.size();
        roSec.emit32(0);
        defineSym(obj, codeRangeCountSymbol, roIdx, countOff, sizeof(uint32_t), SymbolBinding::Global);
        roSec.align_to(8);
        const size_t rangesOff = roSec.data.size();
        defineSym(obj, codeRangesSymbol, roIdx, rangesOff, 0, SymbolBinding::Global);
        return;
    }

    const uint32_t rangeCount = static_cast<uint32_t>(ranges.size());
    const uint32_t descCount = static_cast<uint32_t>(descs.codeSyms.size());
    const uint32_t inlCount = static_cast<uint32_t>(inlineFrames.size());

    // Try BCR2: single `.text` base pointer + modular u32 delta offsets.
    bool useBcr2 = false;
    std::string baseSym;
    std::vector<uint32_t> codeOffs;
    std::vector<uint32_t> descCodeOffs;
    if (allowBcr2) {
        std::unordered_map<std::string_view, const brass::object::ObjectSymbol*> symMap;
        symMap.reserve(obj.symbols.size());
        for (const auto& s : obj.symbols) {
            if (s.section_index >= 0 && !s.name.empty()) symMap.emplace(s.name, &s);
        }
        int32_t textSecIdx = -1;
        uint64_t baseOff = std::numeric_limits<uint64_t>::max();
        bool ok = true;
        auto consider = [&](const std::string& name) -> const brass::object::ObjectSymbol* {
            if (name.empty()) return nullptr;
            auto it = symMap.find(name);
            if (it == symMap.end()) { ok = false; return nullptr; }
            const auto* s = it->second;
            if (s->section_index < 0) { ok = false; return nullptr; }
            if (textSecIdx < 0) textSecIdx = s->section_index;
            else if (s->section_index != textSecIdx) { ok = false; return nullptr; }
            if (s->value < baseOff) { baseOff = s->value; baseSym = s->name; }
            return s;
        };
        std::vector<const brass::object::ObjectSymbol*> rangeSyms(rangeCount, nullptr);
        std::vector<const brass::object::ObjectSymbol*> descSyms(descCount, nullptr);
        for (uint32_t i = 0; i < rangeCount && ok; ++i) rangeSyms[i] = consider(ranges[i].codeSym);
        for (uint32_t i = 0; i < descCount && ok; ++i) descSyms[i] = consider(descs.codeSyms[i]);
        if (ok && !baseSym.empty() && textSecIdx >= 0) {
            codeOffs.assign(rangeCount, UINT32_MAX);
            descCodeOffs.assign(descCount, UINT32_MAX);
            for (uint32_t i = 0; i < rangeCount && ok; ++i) {
                if (!rangeSyms[i]) continue;
                const uint64_t rel = rangeSyms[i]->value - baseOff;
                if (rel >= UINT32_MAX) { ok = false; break; }
                codeOffs[i] = static_cast<uint32_t>(rel);
            }
            for (uint32_t i = 0; i < descCount && ok; ++i) {
                if (!descSyms[i]) continue;
                const uint64_t rel = descSyms[i]->value - baseOff;
                if (rel >= UINT32_MAX) { ok = false; break; }
                descCodeOffs[i] = static_cast<uint32_t>(rel);
            }
            useBcr2 = ok;
        }
    }

    // Build bounds_blob (SoA: [BCR2: code_off_delta[R]], code_size[R], sm_chunk_idx[R], sm_fn_idx[R]).
    std::vector<uint8_t> boundsRaw;
    boundsRaw.reserve(static_cast<size_t>(rangeCount) * (useBcr2 ? 16u : 12u));
    if (useBcr2) {
        uint32_t prev = 0;
        for (uint32_t off : codeOffs) {
            appendU32Le(boundsRaw, static_cast<uint32_t>(off - prev));
            prev = off;
        }
    }
    for (const auto& r : ranges) appendU32Le(boundsRaw, r.codeSize);
    for (const auto& r : ranges) appendU32Le(boundsRaw, r.smChunkIdx);
    for (const auto& r : ranges) appendU32Le(boundsRaw, r.smFnIdx);
    const MaybeCompressed boundsBlob = deflateIfSmaller(std::move(boundsRaw));

    // Build debug_blob (SoA: header, name_pool, descs, [BCR2: desc_code_off_delta], inline_frames, range debug).
    std::vector<uint8_t> debugRaw;
    const size_t estDebug = 8u + descs.namePool.size() +
                            static_cast<size_t>(descCount) * (useBcr2 ? 24u : 20u) +
                            static_cast<size_t>(inlCount) * 20u +
                            static_cast<size_t>(rangeCount) * 24u;
    debugRaw.reserve(estDebug);
    appendU32Le(debugRaw, static_cast<uint32_t>(descs.namePool.size()));
    appendU32Le(debugRaw, inlCount);
    debugRaw.insert(debugRaw.end(),
                    reinterpret_cast<const uint8_t*>(descs.namePool.data()),
                    reinterpret_cast<const uint8_t*>(descs.namePool.data()) + descs.namePool.size());
    for (uint32_t v : descs.nameOff) appendU32Le(debugRaw, v);
    for (uint32_t v : descs.fileIdx) appendU32Le(debugRaw, v);
    for (uint32_t v : descs.defLine) appendU32Le(debugRaw, v);
    for (uint32_t v : descs.defCol) appendU32Le(debugRaw, v);
    for (uint32_t v : descs.flags) appendU32Le(debugRaw, v);
    if (useBcr2) {
        uint32_t prev = 0;
        for (uint32_t off : descCodeOffs) {
            appendU32Le(debugRaw, static_cast<uint32_t>(off - prev));
            prev = off;
        }
    }
    for (const auto& f : inlineFrames) appendU32Le(debugRaw, f.descIdx);
    for (const auto& f : inlineFrames) appendU32Le(debugRaw, f.line);
    for (const auto& f : inlineFrames) appendU32Le(debugRaw, f.col);
    for (const auto& f : inlineFrames) appendU32Le(debugRaw, f.fileIdx);
    for (const auto& f : inlineFrames) appendU32Le(debugRaw, f.parent);
    for (const auto& r : ranges) appendU32Le(debugRaw, r.descIdx);
    for (const auto& r : ranges) appendU32Le(debugRaw, r.pcChunkIdx);
    for (const auto& r : ranges) appendU32Le(debugRaw, r.pcFnIdx);
    for (const auto& r : ranges) appendU32Le(debugRaw, r.inlOff);
    for (const auto& r : ranges) appendU32Le(debugRaw, r.inlCnt);
    for (const auto& r : ranges) appendU32Le(debugRaw, r.flags);
    const MaybeCompressed debugBlob = deflateIfSmaller(std::move(debugRaw));

    std::string codeAddrsSym;
    std::string descCodesSym;
    if (useBcr2) {
        codeAddrsSym = baseSym;
    } else {
        std::vector<std::string> codeAddrs;
        codeAddrs.reserve(rangeCount);
        for (const auto& r : ranges) codeAddrs.push_back(r.codeSym);
        codeAddrsSym = emitPtrArray(
            obj, roSec, roIdx, moduleSymbolName(entrySymbol, "__bronze_packed_code_addrs"), codeAddrs);
        descCodesSym = emitPtrArray(
            obj, roSec, roIdx, moduleSymbolName(entrySymbol, "__bronze_packed_desc_codes"), descs.codeSyms);
    }
    const std::string pcChunksSym = emitPtrArray(
        obj, roSec, roIdx, moduleSymbolName(entrySymbol, "__bronze_pc_chunks"), pcChunks.chunkSyms);
    const std::string smChunksSym = emitPtrArray(
        obj, roSec, roIdx, moduleSymbolName(entrySymbol, "__bronze_sm_chunks"), smChunks.chunkSyms);
    const std::string boundsSym = emitBlob(
        obj, roSec, roIdx, moduleSymbolName(entrySymbol, "__bronze_packed_bounds"), boundsBlob.bytes);
    const std::string debugSym = emitBlob(
        obj, roSec, roIdx, moduleSymbolName(entrySymbol, "__bronze_packed_debug"), debugBlob.bytes);

    roSec.align_to(4);
    const size_t countOff = roSec.data.size();
    roSec.emit32(rangeCount | BRONZE_CODE_RANGE_COUNT_PACKED);
    defineSym(obj, codeRangeCountSymbol, roIdx, countOff, sizeof(uint32_t), SymbolBinding::Global);

    roSec.align_to(8);
    const size_t tableOff = roSec.data.size();
    roSec.emit32(useBcr2 ? BRONZE_PACKED_CODE_TABLE_MAGIC_V2 : BRONZE_PACKED_CODE_TABLE_MAGIC);
    roSec.emit32(useBcr2 ? BRONZE_PACKED_CODE_TABLE_VER_V2 : BRONZE_PACKED_CODE_TABLE_VER);
    roSec.emit32(rangeCount);
    roSec.emit32(descCount);
    roSec.emit32(fileCount);
    roSec.emit32(static_cast<uint32_t>(pcChunks.chunkSyms.size()));
    roSec.emit32(static_cast<uint32_t>(smChunks.chunkSyms.size()));
    roSec.emit32(boundsBlob.rawSize);
    roSec.emit32(boundsBlob.compSize);
    roSec.emit32(debugBlob.rawSize);
    roSec.emit32(debugBlob.compSize);
    roSec.emit32(0);  // reserved
    emitPtr(roSec, codeAddrsSym);
    emitPtr(roSec, useBcr2 ? std::string{} : descCodesSym);
    emitPtr(roSec, fileCount > 0 ? filesSym : std::string{});
    emitPtr(roSec, pcChunksSym);
    emitPtr(roSec, smChunksSym);
    emitPtr(roSec, boundsSym);
    emitPtr(roSec, debugSym);
    defineSym(obj, codeRangesSymbol, roIdx, tableOff, sizeof(bronze_packed_code_table),
              SymbolBinding::Global);
}

void emitDeflatedDeoptSites(ObjectFile& obj, Section& roSec, int32_t roIdx,
                            const std::string& entrySymbol, const std::string& text) {
    const std::string sym = moduleSymbolName(entrySymbol, "__bronze_deopt_sites");
    if (text.size() >= 64 && text.size() <= std::numeric_limits<uint32_t>::max()) {
        std::vector<uint8_t> comp = support::deflate::deflateRaw(
            reinterpret_cast<const uint8_t*>(text.data()), text.size());
        if (!comp.empty() && comp.size() + 12 < text.size() + 1 &&
            comp.size() <= std::numeric_limits<uint32_t>::max()) {
            roSec.align_to(4);
            const size_t off = roSec.data.size();
            static constexpr char kMagic[4] = {'\x01', 'D', 'S', 'Z'};
            roSec.emit_bytes(reinterpret_cast<const uint8_t*>(kMagic), 4);
            roSec.emit32(static_cast<uint32_t>(text.size()));
            roSec.emit32(static_cast<uint32_t>(comp.size()));
            roSec.emit_bytes(comp);
            defineSym(obj, sym, roIdx, off, roSec.data.size() - off, SymbolBinding::Local);
            return;
        }
    }
    roSec.align_to(1);
    const size_t off = roSec.data.size();
    roSec.emit_bytes(reinterpret_cast<const uint8_t*>(text.data()), text.size());
    roSec.emit8(0);
    defineSym(obj, sym, roIdx, off, text.size() + 1, SymbolBinding::Local);
}

bool emitPackedSourceMap(ObjectFile& obj, Section& roSec, int32_t roIdx,
                         const std::string& entrySymbol, const il::Module& module,
                         const std::vector<std::string>& uniqueNames,
                         const PackedDescTable& descs) {
    constexpr uint32_t kSourceMapBsm2Magic = 0x324D5342u;  // "BSM2" LE
    constexpr size_t kSourceChunkTargetBytes = 256u * 1024u;
    struct Entry {
        uint32_t activeFileIdx;
        uint32_t descIdx;
        uint32_t begin;
        uint32_t len;
    };
    struct ActiveFile {
        uint32_t chunkIdx;
        uint32_t offset;
        uint32_t len;
    };
    struct Chunk {
        std::vector<uint8_t> rawBytes;
    };
    std::vector<Chunk> chunks;
    std::vector<ActiveFile> activeFiles;
    std::vector<Entry> entries;
    for (uint16_t file = 0; file < module.sourceTexts.size(); ++file) {
        const std::string& raw = module.sourceTexts[file];
        if (raw.empty() || raw.size() > std::numeric_limits<uint32_t>::max()) continue;
        const uint32_t activeIdx = static_cast<uint32_t>(activeFiles.size());
        size_t before = entries.size();
        for (size_t i = 0; i < module.functions.size(); ++i) {
            const auto& fn = module.functions[i];
            if (fn.blocks.empty() || fn.sourceFile != file || fn.sourceEnd <= fn.sourceBegin ||
                fn.sourceEnd > raw.size() || uniqueNames[i] == "main" || fn.isCoroutineBody()) {
                continue;
            }
            auto it = descs.uniqueNameToDescIdx.find(uniqueNames[i]);
            if (it == descs.uniqueNameToDescIdx.end()) continue;
            entries.push_back({activeIdx, it->second, fn.sourceBegin, fn.sourceEnd - fn.sourceBegin});
        }
        if (entries.size() == before) continue;
        if (chunks.empty() ||
            (!chunks.back().rawBytes.empty() &&
             (raw.size() > std::numeric_limits<uint32_t>::max() - chunks.back().rawBytes.size() ||
              chunks.back().rawBytes.size() + raw.size() > kSourceChunkTargetBytes))) {
            chunks.emplace_back();
        }
        const uint32_t chunkIdx = static_cast<uint32_t>(chunks.size() - 1);
        auto& dst = chunks.back().rawBytes;
        const uint32_t fileOff = static_cast<uint32_t>(dst.size());
        dst.insert(dst.end(), reinterpret_cast<const uint8_t*>(raw.data()),
                   reinterpret_cast<const uint8_t*>(raw.data()) + raw.size());
        activeFiles.push_back({chunkIdx, fileOff, static_cast<uint32_t>(raw.size())});
    }
    if (entries.empty()) return false;

    roSec.align_to(1);
    const size_t textsOff = roSec.data.size();
    std::vector<uint32_t> chunkCompLen;
    std::vector<uint32_t> chunkRawLen;
    chunkCompLen.reserve(chunks.size());
    chunkRawLen.reserve(chunks.size());
    for (auto& ch : chunks) {
        const size_t rawSz = ch.rawBytes.size();
        if (rawSz >= 64 && rawSz < support::deflate::kCompressedSourceFlag &&
            rawSz <= support::deflate::kMaxInflateSourceBytes) {
            MaybeCompressed blob = deflateIfSmaller(std::move(ch.rawBytes));
            chunkCompLen.push_back(blob.compSize);
            chunkRawLen.push_back(blob.rawSize);
            roSec.emit_bytes(blob.bytes);
        } else {
            chunkCompLen.push_back(0);
            chunkRawLen.push_back(static_cast<uint32_t>(rawSz));
            roSec.emit_bytes(ch.rawBytes);
        }
    }
    defineSym(obj, moduleSymbolName(entrySymbol, "__bronze_source_texts"), roIdx, textsOff,
              roSec.data.size() - textsOff, SymbolBinding::Local);

    // BSM2 SoA metadata payload:
    //   chunkCompLen[C], chunkRawLen[C],
    //   fileChunkIdx[F], fileOffset[F], fileLen[F],
    //   entryFileIdx[N], entryDescIdx[N], entryBegin[N], entryLen[N].
    const uint32_t chunkCount = static_cast<uint32_t>(chunkRawLen.size());
    const uint32_t fileCount = static_cast<uint32_t>(activeFiles.size());
    const uint32_t entryCount = static_cast<uint32_t>(entries.size());
    std::vector<uint8_t> metaRaw;
    metaRaw.reserve((static_cast<size_t>(chunkCount) * 2u + static_cast<size_t>(fileCount) * 3u +
                     static_cast<size_t>(entryCount) * 4u) * 4u);
    for (uint32_t v : chunkCompLen) appendU32Le(metaRaw, v);
    for (uint32_t v : chunkRawLen) appendU32Le(metaRaw, v);
    for (const auto& f : activeFiles) appendU32Le(metaRaw, f.chunkIdx);
    for (const auto& f : activeFiles) appendU32Le(metaRaw, f.offset);
    for (const auto& f : activeFiles) appendU32Le(metaRaw, f.len);
    for (const auto& e : entries) appendU32Le(metaRaw, e.activeFileIdx);
    for (const auto& e : entries) appendU32Le(metaRaw, e.descIdx);
    for (const auto& e : entries) appendU32Le(metaRaw, e.begin);
    for (const auto& e : entries) appendU32Le(metaRaw, e.len);
    const MaybeCompressed metaBlob = deflateIfSmaller(std::move(metaRaw));

    roSec.align_to(4);
    const size_t mapOff = roSec.data.size();
    roSec.emit32(kSourceMapBsm2Magic);
    roSec.emit32(chunkCount);
    roSec.emit32(fileCount);
    roSec.emit32(entryCount);
    roSec.emit32(metaBlob.rawSize);
    roSec.emit32(metaBlob.compSize);
    roSec.emit_bytes(metaBlob.bytes);
    defineSym(obj, moduleSymbolName(entrySymbol, "__bronze_source_map"), roIdx, mapOff,
              roSec.data.size() - mapOff, SymbolBinding::Local);
    return true;
}

}  // namespace bronze::codegen
