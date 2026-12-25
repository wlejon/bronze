#include "cli/heap_cmd.h"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "cli/debug_cmd.h"
#include "cli/debug_json.h"
#include "cli/driver_helpers.h"
#include "embed/embed.h"
#include "embed/embed_heap_report.h"

namespace bronze::cli {

namespace {

std::string pathJson(const std::vector<embed::HeapPathStep>& path) {
    std::vector<std::string> steps;
    for (const embed::HeapPathStep& s : path) steps.push_back(JsonObject().text("via", s.via).text("what", s.what).str());
    return jsonArray(steps);
}

std::string reportJson(const embed::HeapReport& report) {
    std::vector<std::string> groups;
    for (const embed::HeapGroup& g : report.groups) {
        groups.push_back(JsonObject()
                             .text("name", g.name)
                             .number("count", g.count)
                             .number("bytes", g.bytes)
                             .raw("path", pathJson(g.path))
                             .str());
    }
    std::vector<std::string> largest;
    for (const embed::HeapHolder& h : report.largest) {
        largest.push_back(JsonObject()
                              .text("name", h.name)
                              .number("retainedBytes", h.retainedBytes)
                              .raw("path", pathJson(h.path))
                              .str());
    }
    return JsonObject()
        .number("objects", report.objects)
        .number("bytes", report.bytes)
        .raw("groups", jsonArray(groups))
        .raw("largest", jsonArray(largest))
        .str();
}

}  // namespace

std::optional<int> runHeapCommand(int argc, char** argv) {
    if (argc < 2 || std::string_view(argv[1]) != "heap") return std::nullopt;
    if (argc >= 3 && (std::string_view(argv[2]) == "--help" || std::string_view(argv[2]) == "-h")) return std::nullopt;

    DebugProgram program;
    program.settings = commandLineSettings();
    bool json = false;
    size_t limit = 20;
    std::string error;
    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        if (!program.file.empty()) {
            if (arg == "--" && program.args.empty()) ++i;
            for (; i < argc; ++i) program.args.emplace_back(argv[i]);
            break;
        }
        std::string value;
        if (takeCompileSetting(arg, i, argc, argv, program.settings, error)) {
            if (!error.empty()) return fail(error);
        } else if (takeFlagValue(arg, "--limit", i, argc, argv, value, error)) {
            if (!error.empty()) return fail(error);
            if (value.empty() || value.size() > 6 || value.find_first_not_of("0123456789") != std::string::npos) {
                return fail("error: --limit takes a number\n");
            }
            limit = static_cast<size_t>(std::strtoul(value.c_str(), nullptr, 10));
        } else if (arg == "--json") {
            json = true;
        } else if (!arg.empty() && arg[0] == '-') {
            return fail("error: unknown flag " + arg + " for bronze heap\n");
        } else {
            program.file = arg;
        }
    }
    if (program.file.empty()) return fail("error: missing <file>\n");

    embed::setupIo();
    std::string uncaught;
    const int code = runDebugged(program, uncaught, [json, limit] {
        const embed::HeapReport report = embed::heapReport(nullptr, limit);
        const std::string text = json ? reportJson(report) + "\n" : embed::formatHeapReport(report, false);
        std::fflush(stdout);
        // JSON is the last line of stdout; text stays out of the program's output.
        std::fputs(text.c_str(), json ? stdout : stderr);
        std::fflush(json ? stdout : stderr);
    });
    if (!uncaught.empty()) std::fprintf(stderr, "%s\n", uncaught.c_str());
    return code;
}

}  // namespace bronze::cli
