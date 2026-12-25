#pragma once

#include <optional>
#include <string>
#include <vector>

#include "check/static_checker.h"
#include "modules/modules.h"
#include "support/diagnostics.h"
#include "support/source.h"

// `bronze check --fix`: what of a check's findings has one obvious correction,
// made in the files. Those are a loop bound of `<=` a length, `a[a.length]`, a
// misspelt member of the language's own objects, and an import that leaves off
// the extension of the only file it can mean. A value that may be null has no
// such correction: what to do then is the program's to say.
namespace bronze::check {

// Bytes [begin, end) of a file replaced by `text`.
struct SourceFix {
    uint16_t file = 0;
    uint32_t begin = 0;
    uint32_t end = 0;
    std::string text;
    std::string what;  // for the report: "'<=' to '<' in the loop's test"
};

// A member read under a name that nothing in the program gives to a member,
// a letter away from one that exists.
struct MisspeltMember {
    Span span;  // the name
    std::string name;
    std::string meant;
    // `meant` is a member of the language's own objects, not of the program's.
    bool builtin = false;
};
std::vector<MisspeltMember> misspeltMembers(const SourceSet& sources);
std::string renderMisspelt(const SourceSet& sources, const std::vector<MisspeltMember>& found);

std::vector<SourceFix> fixesFor(const SourceSet& sources, const CheckReport& report,
                                const std::vector<MisspeltMember>& misspelt);
// For the error of an import whose file is not there.
std::optional<SourceFix> fixForImport(const SourceSet& sources, const Diagnostic& error);

// `text` with the fixes of file `file` made; of two that overlap, the first.
std::string applyFixes(std::string text, uint16_t file, std::vector<SourceFix> fixes);

// Checks a program, writes the fixes to its files (those in node_modules are
// left alone), checks it again and prints what was changed and what is left.
// 0 when nothing is left.
int runCheckFix(const std::string& sourcePath, std::string* outString = nullptr,
                const std::vector<modules::ModuleRoot>& moduleRoots = {}, const std::string& importMapPath = {});

}  // namespace bronze::check
