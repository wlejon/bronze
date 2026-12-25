#pragma once

#include <filesystem>
#include <string>
#include <string_view>

#include "json/json.h"

// JSON files as the resolver reads them: UTF-8 on disk, UTF-16 code units in
// `src/json`, and UTF-8 again for the names and paths taken out of them.
namespace bronze::modules {

json::Units jsonUnits(std::string_view utf8);
std::string jsonUtf8(const json::Units& units);

// The member `key` of an object, the last one when it is written twice, or
// null. Null too when `object` is not an object.
const json::Value* jsonMember(const json::Value& object, std::string_view key);

// `value`'s text when it is a string, else "".
std::string jsonText(const json::Value* value);

// "a string", "null", "an object": for a message about the wrong kind.
const char* jsonKindName(const json::Value& value);

bool readTextFile(const std::filesystem::path& path, std::string& out);

// `text` with comments and trailing commas blanked out, offsets unchanged: a
// tsconfig.json is JSON with both.
std::string blankJsonComments(std::string_view text);

}  // namespace bronze::modules
