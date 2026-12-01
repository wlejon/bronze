#pragma once

#include <brass/object/object_writer.hpp>
#include <cstdio>
#include <string>
#include <vector>

#include "il/il.h"

namespace bronze::codegen {

struct CodegenInspectOptions {
    std::string fnFilter;
    bool dumpMir = false;
    bool dumpLir = false;
    bool dumpAsm = false;
    bool codegenStats = false;
    std::string extractMirPattern;
    std::string extractMirOutPath;
};

void printBronzeCodegenStats(const brass::object::ObjectFile& obj, const il::Module& ilMod,
                             const std::vector<std::string>& uniqueNames, FILE* out = stderr);

// Disassembles up to `maxSymbols` functions using scoped `/usr/bin/objdump --disassemble=<sym>`.
void dumpMatchedAsm(const std::string& elfOrObjPath, const std::vector<std::string>& matchedSymbols,
                    FILE* out = stderr, size_t maxSymbols = 8);

}  // namespace bronze::codegen
