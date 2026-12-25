#include "embed/embed_error.h"

#include <charconv>
#include <string_view>

namespace bronze::embed {

namespace {

// Takes ":<number>" off the end of `text`.
bool takeNumber(std::string_view& text, uint32_t& out) {
    const size_t colon = text.rfind(':');
    if (colon == std::string_view::npos || colon + 1 == text.size()) return false;
    const char* end = text.data() + text.size();
    uint32_t value = 0;
    const auto read = std::from_chars(text.data() + colon + 1, end, value);
    if (read.ec != std::errc() || read.ptr != end) return false;
    out = value;
    text = text.substr(0, colon);
    return true;
}

// "name (file:1:2)" or "file:1:2".
bool readFrame(std::string_view frame, ErrorPlace& out) {
    if (!frame.empty() && frame.back() == ')') {
        const size_t open = frame.find(" (");
        if (open == std::string_view::npos) return false;
        frame = frame.substr(open + 2, frame.size() - open - 3);
    }
    if (!takeNumber(frame, out.column) || !takeNumber(frame, out.line) || frame.empty()) return false;
    out.file = std::string(frame);
    return true;
}

}  // namespace

ErrorPlace placeOfError(Value thrown) {
    if (!isObject(thrown)) return {};
    const Value stack = getProperty(thrown, "stack");
    if (!isString(stack)) return {};
    const std::string text = toUtf8(stack);
    constexpr std::string_view kFrame = "\n    at ";
    for (size_t at = text.find(kFrame); at != std::string::npos; at = text.find(kFrame, at)) {
        at += kFrame.size();
        size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        ErrorPlace place;
        if (readFrame(std::string_view(text).substr(at, end - at), place)) return place;
        at = end;
    }
    return {};
}

}  // namespace bronze::embed
