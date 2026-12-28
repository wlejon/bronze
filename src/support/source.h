#pragma once
#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace bronze {

// An immutable, named source buffer. Offsets are byte offsets; line/column
// queries are computed on demand (1-based, columns in bytes).
class SourceBuffer {
public:
    SourceBuffer(std::string name, std::string text, uint16_t fileId = 0)
        : name_(std::move(name)), text_(std::move(text)), fileId_(fileId) {}

    std::string_view name() const { return name_; }
    std::string_view text() const { return text_; }
    // Which file of the program this is. The lexer stamps it onto every token
    // span so that a diagnostic about a byte offset knows which text to count
    // lines in.
    uint16_t fileId() const { return fileId_; }

    struct LineCol {
        uint32_t line;
        uint32_t column;
    };
    LineCol lineCol(uint32_t offset) const;

    // Keeps text a token stands for that is not in the buffer as written (a
    // name with a unicode escape), for as long as the buffer: a token's text
    // is a view either way.
    std::string_view keepDecoded(std::string decoded) const {
        return decoded_.emplace_back(std::move(decoded));
    }

private:
    std::string name_;
    std::string text_;
    uint16_t fileId_ = 0;
    // A deque, whose elements stay where they are as it grows.
    mutable std::deque<std::string> decoded_;
};

// Line starts of one text, built once, so that a (line, column) query is a
// binary search rather than a scan from byte 0. `SourceBuffer::lineCol` scans,
// which is right for a diagnostic (a handful per build) and wrong for the
// backend, which asks once per IL instruction and once per function over a
// 1.7 MB bundle: that was O(instructions × file size), 21 s of a pixi compile.
class LineTable {
public:
    LineTable() = default;
    explicit LineTable(std::string_view text);

    // 1-based line and byte column of `offset`, clamped to the text's end.
    SourceBuffer::LineCol lineCol(uint32_t offset) const;

    // The table as data, and back: what a module that keeps no text carries
    // to place its positions (codegen-brass/cold_companion.h).
    const std::vector<uint32_t>& lineStarts() const { return lineStarts_; }
    uint32_t size() const { return size_; }
    static LineTable fromLineStarts(std::vector<uint32_t> starts, uint32_t size) {
        LineTable t;
        t.lineStarts_ = std::move(starts);
        t.size_ = size;
        return t;
    }

private:
    // Byte offset of the first character of each line; lineStarts_[0] == 0.
    std::vector<uint32_t> lineStarts_;
    uint32_t size_ = 0;
};

// Half-open byte range [begin, end) into one SourceBuffer of the program.
struct Span {
    uint32_t begin = 0;
    uint32_t end = 0;
    // Which buffer the offsets are into. Defaulted, and the entry file is
    // always 0, so every span written before bronze had a module graph — and
    // every `Span{}` a later stage builds for a diagnostic it has no source
    // location for — still names the file a single-file build compiles.
    uint16_t file = 0;
};

// Every buffer one compilation reads. A build used to be one file and a
// diagnostic rendered against that one buffer; with a module graph a span's
// offsets mean nothing without knowing which text they index, and rendering
// them against the wrong one produces a real-looking line and column
// pointing at unrelated code.
//
// Buffers are held by pointer so that adding one never invalidates a
// reference the parser or the lexer is still holding.
class SourceSet {
public:
    const SourceBuffer& add(std::string name, std::string text) {
        buffers_.push_back(std::make_unique<SourceBuffer>(
            std::move(name), std::move(text), static_cast<uint16_t>(buffers_.size())));
        return *buffers_.back();
    }

    // The buffer a span names, or the entry buffer when the id is out of
    // range — a diagnostic must still render, and file 0 is the file the
    // user named on the command line.
    const SourceBuffer& at(uint16_t id) const {
        return id < buffers_.size() ? *buffers_[id] : *buffers_.front();
    }

    bool empty() const { return buffers_.empty(); }
    size_t size() const { return buffers_.size(); }

private:
    std::vector<std::unique_ptr<SourceBuffer>> buffers_;
};

}  // namespace bronze
