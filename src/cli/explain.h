#pragma once

#include <deque>
#include <mutex>
#include <string>
#include <vector>

#include "cli/source_lines.h"
#include "embed/embed_debug.h"

namespace bronze::cli {

// A debugger that never stops: it notes, for everything thrown, the line it was
// thrown at and what the names on that line held, for a report to add to the
// error's own text. Attached with ExceptionMode::All.
class Explainer : public embed::debug::Delegate {
public:
    // Frames in files under `hidden` (forward slashes) are passed over: an
    // assertion library's throw is its caller's.
    explicit Explainer(std::vector<std::string> hidden = {}) : hidden_(std::move(hidden)) {}

    embed::debug::Resume paused(embed::debug::Paused& at) override;

    // What was noted when `thrown` was, "" for something not seen.
    std::string of(embed::Value thrown);

private:
    struct Note {
        embed::Persistent value;
        std::string text;
    };

    bool isHidden(const std::string& file) const;
    std::string lineOf(const embed::debug::Frame& frame, const embed::debug::Location& at);
    std::string describeFrame(embed::debug::Paused& at, size_t frame);
    std::string origin(embed::debug::Paused& at, size_t frame, const std::string& path);

    std::vector<std::string> hidden_;
    std::mutex mutex_;
    SourceLines lines_;
    std::deque<Note> notes_;
    uint32_t seen_ = 0;
};

}  // namespace bronze::cli
