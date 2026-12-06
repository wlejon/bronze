#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "opt/spec/profile.h"

namespace bronze::cli {

int runMergeFeedback(int argc, const char* const* argv) {
    if (argc < 4) {
        std::fputs("usage: bronze merge-feedback <out.tfb> <in1.tfb> [in2.tfb ...]\n", stderr);
        return 1;
    }

    const std::string outPath = argv[2];
    spec::Harvest merged;
    bool hasBase = false;
    int mergedCount = 0;
    int skippedCount = 0;

    for (int i = 3; i < argc; ++i) {
        const std::string inPath = argv[i];
        std::error_code ec;
        if (!std::filesystem::is_regular_file(inPath, ec)) continue;

        std::string err;
        auto profile = spec::TypeProfile::load(inPath, &err);
        if (!profile || !profile->harvest()) {
            std::fprintf(stderr, "bronze merge-feedback: skipping %s (%s)\n",
                         inPath.c_str(), err.empty() ? "empty harvest" : err.c_str());
            ++skippedCount;
            continue;
        }
        if (!hasBase) {
            merged = *profile->harvest();
            hasBase = true;
            ++mergedCount;
        } else if (merged.merge(*profile->harvest())) {
            ++mergedCount;
        } else {
            std::fprintf(stderr, "bronze merge-feedback: digest mismatch in %s (skipped)\n",
                         inPath.c_str());
            ++skippedCount;
        }
    }

    if (!hasBase) {
        std::fprintf(stderr, "bronze merge-feedback: no valid input profiles found for %s\n",
                     outPath.c_str());
        return 1;
    }

    spec::TypeProfile outProfile;
    outProfile.setHarvest(std::move(merged));
    const std::string text = outProfile.serialize();

    std::filesystem::path dst(outPath);
    std::error_code ec;
    if (dst.has_parent_path()) {
        std::filesystem::create_directories(dst.parent_path(), ec);
    }
    const std::filesystem::path tmp = dst.string() + ".tmp";
    {
        std::ofstream os(tmp, std::ios::binary | std::ios::trunc);
        if (!os) {
            std::fprintf(stderr, "bronze merge-feedback: cannot write %s\n", tmp.string().c_str());
            return 1;
        }
        os.write(text.data(), static_cast<std::streamsize>(text.size()));
        if (!os.good()) {
            std::fprintf(stderr, "bronze merge-feedback: write failed for %s\n", tmp.string().c_str());
            return 1;
        }
    }
    std::filesystem::rename(tmp, dst, ec);
    if (ec) {
        std::filesystem::remove(dst, ec);
        ec.clear();
        std::filesystem::rename(tmp, dst, ec);
        if (ec) {
            std::fprintf(stderr, "bronze merge-feedback: cannot rename %s -> %s: %s\n",
                         tmp.string().c_str(), dst.string().c_str(), ec.message().c_str());
            std::filesystem::remove(tmp, ec);
            return 1;
        }
    }

    std::fprintf(stdout, "merged %d profile(s) into %s%s\n", mergedCount, outPath.c_str(),
                 skippedCount > 0 ? (" (" + std::to_string(skippedCount) + " skipped)").c_str() : "");
    return 0;
}

}  // namespace bronze::cli
