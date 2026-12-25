#include "modules/page_path.h"

#include <system_error>

namespace bronze::modules {

std::string servedPathHint(const std::string& specifier, const std::filesystem::path& importer) {
    namespace fs = std::filesystem;
    std::string inside = specifier.substr(0, specifier.find_first_of("?#"));
    inside.erase(0, inside.find_first_not_of('/'));
    if (inside.empty()) return "it names no file";
    std::error_code ec;
    const fs::path from = fs::weakly_canonical(importer, ec).parent_path();
    for (fs::path folder = from; !ec && !folder.empty(); folder = folder.parent_path()) {
        const fs::path file = folder / inside;
        std::error_code missing;
        if (fs::is_regular_file(file, missing)) {
            std::string relative = file.lexically_relative(from).generic_string();
            if (relative.rfind("../", 0) != 0) relative = "./" + relative;
            const size_t slash = inside.find('/');
            const std::string head = slash == std::string::npos ? inside : inside.substr(0, slash + 1);
            return "for a page served from " + folder.generic_string() + " it is " + file.generic_string() +
                   ": write \"" + relative + "\", or map it with --module-root /" + head + "=" +
                   (folder / head).generic_string();
        }
        if (folder == folder.root_path()) break;
    }
    return "for a page it is a path in the folder the page is served from, and no folder above " +
           importer.generic_string() + " has " + inside;
}

}  // namespace bronze::modules
