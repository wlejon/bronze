#pragma once

#include "check/path_explorer.h"

namespace bronze::check {

// Can nothing make `cond` true, for how its tests are put together alone?
// Every comparison in it is taken as a truth value of its own. More can be true
// of that than of `cond`, so where it is impossible (with a checked proof),
// `cond` is; false says nothing. Most questions of a proof about compiled code
// are of this kind, and this answers them in a small part of the time that
// their bits take.
bool impossibleByForm(brass::verify::BVContext& ctx, PathExplorer::Node cond, PathExplorer::Stats& stats);

}  // namespace bronze::check
