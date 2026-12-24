// Text segmentation against the UCD's own cases (tools/ucd/*BreakTest.txt),
// each a line of code points with every boundary marked. A failure prints the
// line with the boundaries found beneath those that should be.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "runtime/text_segments.h"

using namespace bronze::runtime;

namespace {

struct Case {
    std::vector<uint16_t> units;
    std::vector<uint32_t> breaks;  // after the start, the end among them
    std::string line;
};

std::vector<Case> readCases(const std::string& file) {
    std::ifstream in(std::string(BRONZE_UCD_DIR) + "/" + file, std::ios::binary);
    std::vector<Case> out;
    std::string line;
    while (std::getline(in, line)) {
        line = line.substr(0, line.find('#'));
        std::istringstream words(line);
        std::string w;
        Case c;
        c.line = line;
        while (words >> w) {
            if (w == "\xC3\xB7") {  // the division sign: a boundary
                if (!c.units.empty()) c.breaks.push_back(static_cast<uint32_t>(c.units.size()));
            } else if (w != "\xC3\x97") {  // the multiplication sign: none
                const uint32_t cp = static_cast<uint32_t>(std::stoul(w, nullptr, 16));
                if (cp >= 0x10000) {
                    c.units.push_back(static_cast<uint16_t>(0xD7C0 + (cp >> 10)));
                    c.units.push_back(static_cast<uint16_t>(0xDC00 + (cp & 0x3FF)));
                } else {
                    c.units.push_back(static_cast<uint16_t>(cp));
                }
            }
        }
        if (!c.units.empty()) out.push_back(std::move(c));
    }
    return out;
}

std::string list(const std::vector<uint32_t>& v) {
    std::string s;
    for (const uint32_t x : v) s += " " + std::to_string(x);
    return s;
}

void checkFile(const std::string& file, SegmentKind kind, size_t least) {
    const std::vector<Case> cases = readCases(file);
    CHECK(cases.size() >= least);
    for (const Case& c : cases) {
        const TextUnits text{nullptr, c.units.data(), static_cast<uint32_t>(c.units.size())};
        std::vector<uint32_t> found;
        for (uint32_t at = 0; at < text.length;) {
            at = nextTextBreak(text, at, kind);
            found.push_back(at);
        }
        CHECK_MESSAGE(found == c.breaks, c.line << "\n  is broken at" << list(found) << "\n  and should be at" << list(c.breaks));
    }
}

}  // namespace

TEST_CASE("text segments: the UCD's grapheme cluster cases") {
    checkFile("GraphemeBreakTest.txt", SegmentKind::Grapheme, 1000);
}

TEST_CASE("text segments: the UCD's word cases") { checkFile("WordBreakTest.txt", SegmentKind::Word, 1800); }

TEST_CASE("text segments: the UCD's sentence cases") {
    checkFile("SentenceBreakTest.txt", SegmentKind::Sentence, 500);
}
