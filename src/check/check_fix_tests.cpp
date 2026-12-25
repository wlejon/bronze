// `bronze check --fix`: what is changed, and what is only said.

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include <doctest/doctest.h>

#include "check/check_fix.h"
#include "support/suggest.h"

namespace {

namespace fs = std::filesystem;

// A folder of the test's own, removed after it.
class Folder {
public:
    explicit Folder(const char* name) : path_(fs::temp_directory_path() / (std::string("bronze-check-fix-") + name)) {
        std::error_code ec;
        fs::remove_all(path_, ec);
        fs::create_directories(path_);
    }
    ~Folder() {
        std::error_code ec;
        fs::remove_all(path_, ec);
    }
    std::string write(const char* name, const std::string& text) const {
        std::ofstream out(path_ / name, std::ios::binary);
        out << text;
        return (path_ / name).string();
    }
    std::string read(const char* name) const {
        std::ifstream in(path_ / name, std::ios::binary);
        std::ostringstream all;
        all << in.rdbuf();
        return all.str();
    }

private:
    fs::path path_;
};

std::string nearestOf(const char* name, std::initializer_list<const char*> candidates) {
    bronze::Suggestion s(name);
    for (const char* c : candidates) s.offer(c);
    return s.found();
}

}  // namespace

TEST_CASE("a suggestion is the one nearest name") {
    CHECK(bronze::editDistance("lenght", "length", 2) == 1);
    CHECK(bronze::editDistance("abc", "xyz", 1) == 2);
    CHECK(nearestOf("lenght", {"width", "length", "height"}) == "length");
    CHECK(nearestOf("forEech", {"forEach"}) == "forEach");
    CHECK(nearestOf("foreach", {"forEach", "forEich"}) == "forEach");
    // Two as near, none near, and a name too short to tell.
    CHECK(nearestOf("posiX", {"posiY", "posiZ"}).empty());
    CHECK(nearestOf("velocity", {"length"}).empty());
    CHECK(nearestOf("ab", {"ac"}).empty());
}

TEST_CASE("fixes are made in order, and of two that overlap the first") {
    using bronze::check::SourceFix;
    const std::string text = "abcdef";
    CHECK(bronze::check::applyFixes(text, 0, {SourceFix{0, 4, 5, "E", ""}, SourceFix{0, 1, 2, "BB", ""}}) == "aBBcdEf");
    CHECK(bronze::check::applyFixes(text, 0, {SourceFix{0, 1, 3, "X", ""}, SourceFix{0, 2, 4, "Y", ""}}) == "aXdef");
    CHECK(bronze::check::applyFixes(text, 0, {SourceFix{1, 0, 1, "Z", ""}}) == text);
}

TEST_CASE("check --fix corrects bounds and slips in the file") {
    const Folder folder("bounds");
    const std::string file = folder.write("a.js",
                                          "const list = [1, 2, 3];\n"
                                          "let sum = 0;\n"
                                          "for (let i = 0; i <= list.length; i++) sum += list[i];\n"
                                          "const last = list[list.length];\n"
                                          "console.log(sum, last, list.lenght);\n");
    std::string out;
    bronze::check::runCheckFix(file, &out);
    INFO(out);
    CHECK(folder.read("a.js") ==
          "const list = [1, 2, 3];\n"
          "let sum = 0;\n"
          "for (let i = 0; i < list.length; i++) sum += list[i];\n"
          "const last = list[list.length - 1];\n"
          "console.log(sum, last, list.length);\n");
    CHECK(out.find("a.js:3:19: fixed: ") != std::string::npos);
    CHECK(out.find("3 fixed") != std::string::npos);
}

TEST_CASE("check --fix completes an import that can mean one file") {
    const Folder folder("import");
    folder.write("lib.js", "export const one = 1;\n");
    const std::string file = folder.write("a.js", "import { one } from './lib';\nconsole.log(one);\n");
    std::string out;
    CHECK(bronze::check::runCheckFix(file, &out) == 0);
    INFO(out);
    CHECK(folder.read("a.js") == "import { one } from './lib.js';\nconsole.log(one);\n");
}

TEST_CASE("check --fix leaves fields of data it cannot know") {
    const Folder folder("data");
    const std::string text =
        "const data = JSON.parse('{}');\n"
        "console.log(data.filler, data.wall, data.ground);\n";
    const std::string file = folder.write("a.js", text);
    std::string out;
    bronze::check::runCheckFix(file, &out);
    INFO(out);
    CHECK(folder.read("a.js") == text);
}
