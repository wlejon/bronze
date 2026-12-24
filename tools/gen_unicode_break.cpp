// The runtime's TEXT SEGMENTATION data (UAX #29), which Intl.Segmenter
// (src/runtime/text_segments.cpp) applies: for each code point its class in the
// grapheme cluster, the word and the sentence rules.
//
// A class is one byte. The properties read beside a file's own
// (Extended_Pictographic in GB11 and WB3c, Indic_Conjunct_Break in GB9c,
// Alphabetic for what is a word) are in the byte's high bits, so that a code
// point is looked up once.

#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

#include "gen_unicode_common.h"

namespace gen {

namespace {

using Classes = std::vector<uint8_t>;

// The files' names of the classes in the enumerations' order, from 1; 0 is a
// code point the file does not list ("Other").
const std::vector<std::string> kGrapheme = {"CR", "LF",  "Control", "Extend", "ZWJ", "Regional_Indicator",
                                            "Prepend", "SpacingMark", "L", "V", "T", "LV", "LVT"};
const std::vector<std::string> kWord = {"CR", "LF", "Newline", "Extend", "ZWJ", "Regional_Indicator", "Format",
                                        "Katakana", "Hebrew_Letter", "ALetter", "Single_Quote", "Double_Quote",
                                        "MidNumLet", "MidLetter", "MidNum", "Numeric", "ExtendNumLet", "WSegSpace"};
const std::vector<std::string> kSentence = {"CR", "LF", "Extend", "Sep", "Format", "Sp", "Lower", "Upper",
                                            "OLetter", "Numeric", "ATerm", "SContinue", "STerm", "Close"};

Classes readClasses(const std::filesystem::path& path, const std::vector<std::string>& names) {
    std::ifstream in(path, std::ios::binary);
    std::string line;
    if (!in || !std::getline(in, line) || line.find(kUcdVersion) == std::string::npos) {
        std::cerr << "error: " << path << " is missing or is not of UCD " << kUcdVersion << "\n";
        std::exit(1);
    }
    std::map<std::string, uint8_t> number;
    for (size_t i = 0; i < names.size(); ++i) number.emplace(names[i], static_cast<uint8_t>(i + 1));
    Classes out(kMaxCodePoint + 1, 0);
    while (std::getline(in, line)) {
        std::vector<std::string> fields;
        if (!dataFields(line, fields)) continue;
        uint32_t first = 0;
        uint32_t last = 0;
        const auto known = fields.size() == 2 ? number.find(fields[1]) : number.end();
        if (known == number.end() || !parseCodeRange(fields[0], first, last)) {
            std::cerr << "error: unreadable row of " << path << ": " << line << "\n";
            std::exit(1);
        }
        for (uint32_t cp = first; cp <= last; ++cp) out[cp] = known->second;
    }
    return out;
}

// Indic_Conjunct_Break's rows have three fields: `range ; InCB ; value`.
void addConjunctBreak(const std::filesystem::path& path, Classes& classes) {
    std::ifstream in(path, std::ios::binary);
    std::string line;
    size_t rows = 0;
    while (std::getline(in, line)) {
        std::vector<std::string> fields;
        if (!dataFields(line, fields) || fields.size() != 3 || fields[1] != "InCB") continue;
        const uint8_t value = fields[2] == "Consonant" ? 1 : fields[2] == "Extend" ? 2 : fields[2] == "Linker" ? 3 : 0;
        uint32_t first = 0;
        uint32_t last = 0;
        if (value == 0 || !parseCodeRange(fields[0], first, last)) {
            std::cerr << "error: unreadable row of " << path << ": " << line << "\n";
            std::exit(1);
        }
        for (uint32_t cp = first; cp <= last; ++cp) classes[cp] |= static_cast<uint8_t>(value << 6);
        ++rows;
    }
    if (rows == 0) {
        std::cerr << "error: " << path << " carries no Indic_Conjunct_Break\n";
        std::exit(1);
    }
}

void emitTable(std::string& out, const char* name, const Classes& classes) {
    std::string rows;
    size_t count = 0;
    for (uint32_t cp = 0; cp <= kMaxCodePoint;) {
        uint32_t end = cp;
        while (end < kMaxCodePoint && classes[end + 1] == classes[cp]) ++end;
        if (classes[cp] != 0) {
            char buf[48];
            std::snprintf(buf, sizeof buf, "{0x%04X, 0x%04X, 0x%02X},", cp, end, classes[cp]);
            rows += count % 4 == 0 ? "    " : " ";
            rows += buf;
            if (count % 4 == 3) rows += "\n";
            ++count;
        }
        cp = end + 1;
    }
    if (count % 4 != 0) rows += "\n";
    out += std::string("const BreakRange ") + name + "[] = {\n" + rows + "};\n";
    out += std::string("const size_t ") + name + "Count = " + std::to_string(count) + ";\n\n";
}

void emitEnum(std::string& out, const char* name, const std::vector<std::string>& names) {
    out += std::string("enum class ") + name + " : uint8_t {\n    Other = 0,\n";
    for (const std::string& n : names) out += "    " + n + ",\n";
    out += "};\n\n";
}

}  // namespace

void generateBreakTables(const std::filesystem::path& ucdDir, const std::filesystem::path& outDir) {
    Classes grapheme = readClasses(ucdDir / "GraphemeBreakProperty.txt", kGrapheme);
    Classes word = readClasses(ucdDir / "WordBreakProperty.txt", kWord);
    const Classes sentence = readClasses(ucdDir / "SentenceBreakProperty.txt", kSentence);
    for (const PropRange& r : parseDerivedProperty(ucdDir / "emoji-data.txt", "Extended_Pictographic")) {
        for (uint32_t cp = r.first; cp <= r.last; ++cp) {
            grapheme[cp] |= 0x20;
            word[cp] |= 0x20;
        }
    }
    for (const PropRange& r : parseDerivedProperty(ucdDir / "DerivedCoreProperties.txt", "Alphabetic")) {
        for (uint32_t cp = r.first; cp <= r.last; ++cp) word[cp] |= 0x40;
    }
    addConjunctBreak(ucdDir / "DerivedCoreProperties.txt", grapheme);

    std::string header = std::string(kBanner) +
                         "\n#pragma once\n\n#include <cstddef>\n#include <cstdint>\n\n"
                         "namespace bronze::runtime {\n\n"
                         "// The code points `first` to `last` are of `cls`: the class of the enumeration\n"
                         "// below in the low five bits, and the bits after it. One in no range is Other.\n"
                         "struct BreakRange {\n    uint32_t first;\n    uint32_t last;\n    uint8_t cls;\n};\n\n"
                         "inline constexpr uint8_t kBreakClassMask = 0x1F;\n"
                         "inline constexpr uint8_t kBreakPictographic = 0x20;\n"
                         "// Alphabetic, of words: ideographs, Hiragana and Thai are, which no rule joins.\n"
                         "inline constexpr uint8_t kBreakAlphabetic = 0x40;\n"
                         "// Indic_Conjunct_Break, of graphemes: Consonant 1, Extend 2, Linker 3.\n"
                         "inline constexpr uint8_t kBreakConjunctShift = 6;\n\n";
    emitEnum(header, "GraphemeBreak", kGrapheme);
    emitEnum(header, "WordBreak", kWord);
    emitEnum(header, "SentenceBreak", kSentence);
    for (const char* name : {"kGraphemeBreak", "kWordBreak", "kSentenceBreak"}) {
        header += std::string("extern const BreakRange ") + name + "[];\nextern const size_t " + name + "Count;\n";
    }
    header += "\n}  // namespace bronze::runtime\n";
    writeFile(outDir / "runtime" / "unicode_break_data.h", header);

    std::string graphemes = std::string(kBanner) + "\n#include \"runtime/unicode_break_data.h\"\n\nnamespace bronze::runtime {\n\n";
    std::string words = graphemes;
    std::string sentences = graphemes;
    emitTable(graphemes, "kGraphemeBreak", grapheme);
    emitTable(words, "kWordBreak", word);
    emitTable(sentences, "kSentenceBreak", sentence);
    const std::string end = "}  // namespace bronze::runtime\n";
    writeFile(outDir / "runtime" / "unicode_break_data_grapheme.cpp", graphemes + end);
    writeFile(outDir / "runtime" / "unicode_break_data_word.cpp", words + end);
    writeFile(outDir / "runtime" / "unicode_break_data_sentence.cpp", sentences + end);
}

}  // namespace gen
