#pragma once

#include <cstdint>
#include <fstream>
#include <functional>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace bronze::cli {

// Lines of the files a program was written in: from disk, or else the text
// `otherwise` gives for a file that is not there.
class SourceLines {
public:
    // Line `number`, from 1; "" when there is none.
    std::string line(const std::string& file, uint32_t number, const std::function<std::string()>& otherwise = {}) {
        const std::vector<std::string>& lines = read(file, otherwise);
        return number == 0 || number > lines.size() ? std::string() : lines[number - 1];
    }

private:
    const std::vector<std::string>& read(const std::string& file, const std::function<std::string()>& otherwise) {
        const auto known = files_.find(file);
        if (known != files_.end()) return known->second;
        std::string text;
        if (std::ifstream in(file, std::ios::binary); in) {
            std::ostringstream all;
            all << in.rdbuf();
            text = all.str();
        } else if (otherwise) {
            text = otherwise();
        }
        std::vector<std::string> lines;
        std::istringstream split(text);
        for (std::string l; std::getline(split, l);) {
            if (!l.empty() && l.back() == '\r') l.pop_back();
            lines.push_back(l);
        }
        return files_.emplace(file, std::move(lines)).first->second;
    }

    std::map<std::string, std::vector<std::string>> files_;
};

// The line with a mark under `column` (1-based, in bytes), each after `indent`.
// A long line is cut around the mark.
inline std::string excerpt(std::string line, uint32_t number, uint32_t column, const std::string& indent) {
    constexpr size_t kWidth = 120;
    size_t at = column == 0 ? 0 : column - 1;
    if (at > line.size()) at = line.size();
    const auto starts = [&](size_t i) { return i >= line.size() || (static_cast<unsigned char>(line[i]) & 0xC0) != 0x80; };
    if (line.size() > kWidth) {
        size_t from = at > kWidth / 2 ? at - kWidth / 2 : 0;
        while (from > 0 && !starts(from)) --from;
        size_t to = from + kWidth < line.size() ? from + kWidth : line.size();
        while (to > from && !starts(to)) --to;
        line = (from > 0 ? "..." : "") + line.substr(from, to - from) + (to < line.size() ? "..." : "");
        at = at - from + (from > 0 ? 3 : 0);
    }
    const std::string gutter = std::to_string(number) + " | ";
    std::string out = indent + gutter + line + "\n";
    if (column == 0) return out;
    std::string under(gutter.size(), ' ');
    for (size_t i = 0; i < at && i < line.size(); ++i) {
        if (starts(i)) under += line[i] == '\t' ? '\t' : ' ';
    }
    return out + indent + under + "^\n";
}

}  // namespace bronze::cli
