#pragma once

// THE INLINE-CACHE HARVEST (docs/type-feedback.md, "Harvest").
//
// An ordinary build's run fills its inline caches with what its sites met:
// a property site's ways hold the receiver shapes it read or wrote (and
// whether the key was own, inherited, absent or an accessor), a method site's
// two ways the receiver shapes and the callee each latched. A harvest reads
// those words back, names them via shape_naming.h, and writes them as an
// inline-cache harvest file a later build reads with `--feedback-in`. Nothing
// is recorded while the program runs: the caches are the record, kept anyway.
//
// A module is harvested once something names a file for it: its image's
// identity record (`bronze build --harvest-out`), or a host through
// `rtIcHarvestConfigure` (eval::runModule with EvalOptions::harvestOutPath).
// A module built with a profile is never harvested: its caches describe a
// specialized build (a claimed site's hits never touch its cache).
//
// The caches are per (thread, realm) instance and are read on the thread that
// owns them: an instance is folded into its module's harvest when it is
// dropped (a reload puts its tables back as they were, a realm ends) while
// harvesting is armed, and every live one of the calling thread by
// `rtIcHarvestWriteAll`. Folding is a union of what each instance held, so
// folding one twice changes nothing. The fold reads shapes, prototypes and
// constructor names off the live heap: it runs only where a program could
// (never from a thread-exit or atexit hook), and allocates nothing on the JS
// heap.

#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace bronze {
class Shape;
}

namespace bronze::runtime {

// Whether any module is being harvested. One relaxed load; the only cost the
// harvest adds anywhere (on dropping an instance, a cold path).
bool rtIcHarvestArmed() noexcept;

// From `bronze_register_ic_hot`: a module whose identity names a file is
// harvested into it.
void rtIcHarvestNoteIdentity(const uint64_t* identity);

// Harvest the module whose identity record this is into `path` (an empty
// path stops harvesting it). False when the module spent a profile, or the
// record is not one this runtime reads.
bool rtIcHarvestConfigure(const void* identity, const std::string& path);

// One instance's table: `siteCount` sites at `table`, `methodSites` the
// ascending method-call site numbers (null for none). Cold; a no-op unless
// the module is being harvested.
void rtIcHarvestFold(const uint64_t* table, uint64_t siteCount, const uint64_t* identity,
                     const std::vector<uint64_t>* methodSites);

// A property was added through the runtime and `node` is the shape it took:
// `kinds` says what the add held when it was a plain data property —
// kHarvestBirthNumber for a Number (or an Int32), the add a double slot would
// be born from under an eligible key, kHarvestBirthObject for a plain object,
// the add an object slot would be born from — and is 0 for anything else.
// Remembered per node as the kinds every add had. Cold (an add the inline
// transition arm did not answer); called only while armed.
//
// With what the live heap holds when the files are written, this is how the
// harvest says which slots stayed Numbers and which stayed plain objects (the
// `doubles`, `mixed`, `objects` and `nonobject` rows, docs/type-feedback.md)
// without changing a shape of the run it measures.
enum : uint8_t { kHarvestBirthNumber = 1, kHarvestBirthObject = 2 };
void rtIcHarvestNoteBirth(const Shape* node, uint8_t kinds);

// A property read, a property write or a method call reached the runtime with
// a receiver no way of `site` can hold for the code a build on the harvest
// claims (a guard there passes plain objects of one shape only): an Array
// other than at an array-method way, a primitive, a function, a typed array,
// a RegExp, a dictionary-mode object, or a method receiver nothing latched
// for. Such a receiver never fills a way, so without this count the ways read
// as everything the site met. Counted per site on this thread (a helper's
// stack scratch site is not counted) and folded with the site's table into an
// `other` row. Cold (a helper's miss path); called only while armed.
void rtIcHarvestNoteUncached(const uint64_t* site);

// A method call's miss just latched way 0 of `site`. A method site holds two
// ways, so one that meets three receivers keeps evicting, and its table at
// the fold names only the last two: every latch is remembered here instead,
// and the fold writes each as a way of the site. With them the site's rows
// are every plain receiver and callee it met, however many, which is what
// lets a build inline all three bodies of a three-class call. Per thread,
// until the site's table is folded; cold; called only while armed.
void rtIcHarvestNoteMethodLatch(const uint64_t* site);

// Folds this thread's live instances, then writes every harvested module's
// file. The number of files written.
int rtIcHarvestWriteAll();

// The harvest of the module `identity` names, in the file format, after
// folding this thread's live instances. Empty when it is not harvested.
std::string rtIcHarvestText(const void* identity);

// Non-destructive mutator-thread snapshot of selected IC and slow-site ranges
// from a live in-process program, for live-feedback Tier-2 specialization.
struct LiveHarvestSnapshot {
    std::string text;
    std::unordered_map<std::string, const Shape*> shapes;
    // Sparse slow-site evidence populated directly from live `__bronze_slow_counts`
    // and its armed bitmap for the requested `slowRanges`, avoiding O(moduleSlowSites)
    // hex serialization on the mutator thread.
    std::vector<uint32_t> armedSites;
    std::vector<std::pair<uint32_t, uint64_t>> slowCounts;
    std::vector<std::pair<uint32_t, std::string>> slowLast;
    std::vector<std::pair<uint32_t, std::string>> slowCallees;
};
// `icTable` is the calling thread's; `imageIcTable` the image's own, before
// which the armed bitmap is kept for every thread (il2mir::SlowArmedBits).
LiveHarvestSnapshot rtIcHarvestSnapshotLive(
    const uint64_t* icTable, const uint64_t* imageIcTable, uint64_t moduleIcSites, uint32_t moduleSlowSites,
    uint64_t digest,
    const std::vector<uint64_t>& methodSites,
    const std::vector<std::pair<uint32_t, uint32_t>>& icRanges,
    const std::vector<std::pair<uint32_t, uint32_t>>& slowRanges,
    uint32_t forceHotEntrySlowSite,
    const std::function<std::string(const void*)>& extraCalleeName = {});

}  // namespace bronze::runtime
