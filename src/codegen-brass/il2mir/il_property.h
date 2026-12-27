#pragma once

#include <brass/mir/builder.hpp>
#include <brass/mir/instruction.hpp>
#include <functional>
#include <string_view>
#include <string>
#include <unordered_map>
#include <vector>
#include <cstdint>
#include "il_ast.h"

namespace il2mir {

// One inline-cache site: its way 0 is at `base + off`. Inline paths load
// its words at immediate offsets from `base` (the function's one table
// address); only a helper call needs the site's own address.
struct IcSite {
    Value* base = nullptr;
    int32_t off = 0;
    // The site's number: its packed way-0 row (bronze_abi_layout.h, "the HOT
    // array") is at index * BRONZE_ABI_IC_HOT_ENTRY_SIZE in the hot table.
    uint32_t index = 0;
    // That row's address, where the number is no constant (SharedSite).
    Value* hot = nullptr;
    explicit operator bool() const noexcept { return base != nullptr; }
};

// The site of a shared operation (il_lowering_shared.cpp), whose one body
// serves every site of the module: addresses made from the numbers it is
// called with, in place of the constants a site's own code has.
struct SharedSite {
    Value* words = nullptr;  // the slow site's words, kSlowSiteArms of them
    Value* image_words = nullptr;  // the same in the image's own table (IlLowering::alloc_memento)
    Value* key = nullptr;    // the runtime's id of the key constant
    Value* cell = nullptr;   // the element cell
    IcSite cache;            // the inline cache
    Value* mode = nullptr;   // a write's mode (an i32)
    uint32_t armed = 0;      // the words written, a bit each, as they are lowered
};

class PropertyLoweringHelper {
public:
    // A key operand that names no key constant.
    static constexpr uint32_t kNoKey = 0xFFFFFFFFu;

    [[nodiscard]] const std::string& key_map_sym() const noexcept { return key_map_sym_; }
    // The module's name for one of its own functions (IlLowering::module_sym):
    // what a stub call names.
    void set_module_sym_fn(std::function<std::string(const char*)> fn) { module_sym_fn_ = std::move(fn); }
    [[nodiscard]] std::string stub_sym(const char* base) const { return module_sym_fn_ ? module_sym_fn_(base) : base; }
    void set_key_map_sym(std::string sym) { key_map_sym_ = std::move(sym); }

    // The module's inline-cache table: `site_count` sites of
    // kBronzeIcSiteSize bytes at the data symbol `sym`. Zero sites (the
    // default) means no table, and every site pointer stays null.
    void set_ic_table(std::string sym, uint32_t site_count) {
        ic_table_sym_ = std::move(sym);
        ic_site_count_ = site_count;
    }
    [[nodiscard]] uint32_t ic_site_count() const noexcept { return ic_site_count_; }

    // SLOW ARMS (docs/type-feedback.md, "Slow paths"): the instruction being
    // lowered's slow site, set by IlLowering for every instruction.
    // `slow_branch` is `br_if %hit, fast, slow` to a slow arm, `slow_arm`
    // starts one (its counter in a build that may be harvested): every slow
    // block of an inline fast path whose generic code runs the instruction
    // from its start, with nothing done yet that it would do again.
    void set_slow_sites(std::vector<uint32_t> sites) { slow_sites_ = std::move(sites); }
    void slow_branch(Builder& b, Value* hit, BasicBlock* fast, BasicBlock* slow,
                     const std::vector<Value*>& fast_args = {}) {
        b.build_br_if(hit, fast, brass::Span<Value* const>(fast_args.data(), fast_args.size()), slow,
                      brass::Span<Value* const>());
    }
    void slow_arm(Builder& b) {
        if (!slow_count_fn_) return;
        for (const uint32_t site : slow_sites_) slow_count_fn_(b, site);
    }
    void set_slow_count_fn(std::function<void(Builder&, uint32_t)> fn) { slow_count_fn_ = std::move(fn); }
    // ARMS: the alternatives of the instruction's inline
    // path, each an index after its slow site's (below kSlowSiteArms).
    // `arm_begin` starts one, marking it run in a build that may be
    // harvested; `arm_count` adds one to its word instead, where the reader
    // compares counts (a typed-array access's kind bits, il_abi.h).
    void set_arm_mark_fn(std::function<void(Builder&, uint32_t, bool)> mark) { arm_mark_fn_ = std::move(mark); }
    void arm_begin(Builder& b, uint32_t arm) {
        if (arm_mark_fn_ && slow_sites_.size() == 1) arm_mark_fn_(b, slow_sites_[0] + arm, false);
    }
    void arm_count(Builder& b, uint32_t arm) {
        if (arm_mark_fn_ && slow_sites_.size() == 1) arm_mark_fn_(b, slow_sites_[0] + arm, true);
    }
    // One more in the word of slow-site index `index` (a function's entry
    // count), in a build made to be harvested only.
    void count_index(Builder& b, uint32_t index) {
        if (arm_mark_fn_ && shape_turn_fn_) arm_mark_fn_(b, index, true);
    }
    // Whether arm_begin marks here: a build that may be harvested, at an
    // instruction with a site of its own.
    [[nodiscard]] bool arms_marked() const noexcept { return arm_mark_fn_ && slow_sites_.size() == 1; }
    // SHAPE TURNS (il/feedback_site.h kShapeTurnArm), in a build made to be
    // harvested, in front of a named read or write with a cache: one more
    // where `obj`'s keyed shape is not the one the site's last receiver
    // had, and that shape kept. No branch: the count takes the compare's
    // bit. `fn(b, slow site, keyed shape)`.
    void set_shape_turn_fn(std::function<void(Builder&, uint32_t, Value*)> fn) { shape_turn_fn_ = std::move(fn); }
    void count_shape_turn(Builder& b, Value* obj, const IcSite& site);
    // The same for a call or a `new` its code enters directly: `code`, the
    // callee's code pointer, kept with kLastCalleeBit beside bit 63 and a
    // turn counted when it is not the last one's (the harvest's `callee` row).
    void count_callee_turn(Builder& b, Value* code);
    // Whether this is a build made to be harvested at an instruction with a
    // site of its own: where evidence that costs more than a store on the
    // fast path (shape and callee turns, operand kinds) is kept.
    [[nodiscard]] bool evidence_marked() const noexcept { return shape_turn_fn_ && arms_marked(); }
    // The one slow site of the instruction being lowered (arms_marked).
    [[nodiscard]] uint32_t slow_site() const noexcept { return slow_sites_[0]; }
    // Set while a shared operation's body is lowered: its slow site is 0.
    void set_shared_site(SharedSite* site) noexcept { shared_ = site; }
    [[nodiscard]] SharedSite* shared_site() const noexcept { return shared_; }

    // THE ELEMENT CELLS (codegen-brass/elem_cells.h): `sites` is the sorted
    // slow sites of the module's computed reads, `base` the address of the
    // module's cell table. `elem_cell` is the cell of the instruction being
    // lowered (its slow site's), or null when it has none.
    void set_elem_cells(const std::vector<uint32_t>* sites, std::function<Value*(Builder&)> base) {
        elem_cell_sites_ = sites;
        elem_cells_base_fn_ = std::move(base);
    }
    Value* elem_cell(Builder& b);
    // That cell's number in the table, when it has one, and the address of
    // cell `number` (an i32).
    bool elem_cell_number(uint32_t& number) const;
    Value* elem_cell_at(Builder& b, Value* number);

    // With per-thread module data (TranslatorOptions::per_thread_module_data)
    // the table's address is the symbol plus the calling thread's delta,
    // which the owner of the function being lowered supplies; unset, the
    // symbol's own address is the table.
    void set_module_delta_fn(std::function<Value*(Builder&)> fn) { module_delta_fn_ = std::move(fn); }

    // Site `ic_index`, or a null site when the index names none in this
    // module's table (kNoIcIndex, or a module compiled without one).
    IcSite ic_site_ref(Builder& b, uint32_t ic_index);
    // The address of the site's way 0: what the bronze helpers take as their
    // BRONZE_ABI_MU64 operand.
    Value* site_ptr(Builder& b, const IcSite& site);
    // ic_site_ref's address, or null.
    Value* ic_site(Builder& b, uint32_t ic_index);

    // The runtime's id for key constant `key_index` (read through the
    // module's key map), or kNoKey as itself.
    Value* runtime_key(Builder& b, uint32_t key_index);
    // A write's mode as the helpers take it.
    Value* write_mode(Builder& b, uint32_t mode) {
        return shared_ && shared_->mode ? shared_->mode : b.build_iconst_i32(static_cast<int32_t>(mode));
    }

    // `bronze_prop_get` on key constant `key_index`, through the site (a
    // null site: no cache).
    Value* lower_prop_get(Builder& b, Value* obj, uint32_t key_index, const IcSite& site);

    // A property read's inline-cache site: the receiver's shape word against
    // the site's way 0 and its slot word below the inline-slot count
    // (bronze_abi.h, BRONZE_ABI_IC_SLOTWORD_OFFSET), one slot load on a hit
    // and `bronze_prop_get` on a miss. Requires a real site.
    Value* lower_prop_get_mono(Builder& b, Value* obj, uint32_t key_index, const IcSite& site);
    // `x.length`: an Array's, a String's and a pristine typed array's from
    // their headers (each an ARM, il_abi.h kLengthArm*), anything else
    // lower_prop_get_mono's (il_ic_lowering.cpp).
    Value* lower_length_get(Builder& b, Value* obj, uint32_t key_index, const IcSite& site);
    // `fn.prototype`: non-native functions with a materialized object `.prototype`
    // read FunctionHeader::prototype directly; anything else takes lower_prop_get_mono.
    Value* lower_prototype_get(Builder& b, Value* obj, uint32_t key_index, const IcSite& site);

    // `bronze_prop_set`; `imm` nonzero is a strict-mode write.
    void lower_prop_set(Builder& b, Value* obj, uint32_t key_index, Value* val, uint32_t imm, Value* ic_entry);

    // A property write's inline-cache site: a plain object whose shape is
    // the site's way 0, whose slot word names an own data slot with no flag
    // (not an accessor; an f64 slot only for a Number), stores the value
    // there, inline or overflow, with the write barrier for a reference; the
    // helper on a miss. Requires a real site.
    void lower_prop_set_mono(Builder& b, Value* obj, uint32_t key_index, Value* val, uint32_t imm,
                             const IcSite& site, bool val_is_primitive = false, bool is_length = false);

    // Whether writes get lower_prop_set_mono.
    void set_inline_sets(bool on) noexcept { inline_sets_ = on; }
    [[nodiscard]] bool inline_sets() const noexcept { return inline_sets_; }
    // Whether the body being lowered is one the harvest found cold
    // (BronzeFunction::cold): its property, element, call and `new` sites
    // are the runtime helper alone, with no inline cache test in front, so
    // code the program barely runs is a call per site rather than a
    // hundred bytes. The helpers read and fill the same sites.
    void set_cold_code(bool on) noexcept { cold_code_ = on; }
    [[nodiscard]] bool cold_code() const noexcept { return cold_code_; }
    // Whether the module runs in this process (the tiered pipeline), so its
    // code may hold this process's addresses.
    void set_in_process(bool on) noexcept { in_process_ = on; }
    [[nodiscard]] bool in_process() const noexcept { return in_process_; }
    void set_inline_elem_fast_paths(bool on) noexcept { inline_elem_fast_paths_ = on; }
    [[nodiscard]] bool inline_elem_fast_paths() const noexcept { return inline_elem_fast_paths_; }
    void set_use_module_stubs(bool on) noexcept { use_module_stubs_ = on; }
    [[nodiscard]] bool use_module_stubs() const noexcept { return use_module_stubs_; }

    // `o[i]` read and written (il_elem_lowering.cpp): an Array's element and
    // a typed array's inline or through the module's view stubs, the
    // helpers bronze_elem_get / bronze_elem_set behind them.
    Value* lower_elem_get(Builder& b, Value* obj, Value* index);
    void lower_elem_set(Builder& b, Value* obj, Value* index, Value* val, uint32_t strict);
    // Inline TypedArray and Latin-1 string element fast paths (il_elem_view_fast.cpp).
    void lower_view_get_fast(Builder& b, Value* obj, Value* ptr, Value* idx32, Value* index,
                             BasicBlock* bb_merge, const std::string& prefix);
    void lower_view_set_fast(Builder& b, Value* obj, Value* ptr, Value* idx32, Value* index,
                             Value* val, uint32_t strict, BasicBlock* bb_done, const std::string& prefix);
    void lower_string_elem_get_fast(Builder& b, Value* obj, Value* idx32, Value* idx_ok,
                                    BasicBlock* bb_merge, BasicBlock* bb_slow, const std::string& prefix);
    // `key in obj` (i32): an Array's present element below its length is
    // true inline, everything else bronze_has_property's.
    Value* lower_has_elem(Builder& b, Value* obj, Value* key);
    // `obj instanceof ctor` (i32): inline site-cell memo + TLS mega_instanceof
    // probe in hot code, falling back to __bronze_instanceof_stub on miss.
    Value* lower_instanceof(Builder& b, Value* obj, Value* ctor);
    // `a.push(...v)` / `a.pop()` on an Array at the bare array shape with room
    // (il_elem_lowering.cpp); anything else branches to `miss`. The result
    // is the call's. `known_number`: values are Numbers (array.push with
    // kStoreNumber), so neither the NUMBERS bit nor the barrier is touched.
    // `already_plain`: caller already proved `is.plain_array`, so shape and
    // index-hazard checks are skipped.
    Value* lower_array_push_n(Builder& b, Value* ptr, const std::vector<Value*>& vals, BasicBlock* miss,
                              bool known_number = false, bool already_plain = false,
                              BasicBlock* grow_miss = nullptr);
    Value* lower_array_push(Builder& b, Value* ptr, Value* val, BasicBlock* miss, bool known_number = false);
    Value* lower_array_pop(Builder& b, Value* ptr, BasicBlock* miss, bool already_plain = false,
                           bool known_numbers = false);
    // An array literal's element `k` (key constant `key_index`) defined on
    // the fresh array, bronze_prop_define behind it (`site` or null).
    void lower_literal_element(Builder& b, Value* obj, int32_t k, uint32_t key_index, Value* val, Value* site);

    // `is.dense_array`: whether `obj` is an Array safe to access directly with
    // `max_index < length` (or, with `dynamic`, safe for bounds-checked access
    // including `length == 0` when the array-index hazard is clear).
    Value* lower_is_dense_array(Builder& b, Value* obj, uint32_t max_index, bool numbers, bool dynamic);
    // `is.typed_array`: whether `obj` is a TypedArray of `elem_kind`, as an i32
    // (and, with kTypedArrayPristineLength in `imm`, whether its chain is
    // pristine as typed_array_chain_pristine says).
    Value* lower_is_typed_array(Builder& b, Value* obj, int64_t imm);
    // `is.plain_array`: an Array whose props word holds no object.
    Value* lower_is_plain_array(Builder& b, Value* obj);
    // `is.plain_function`: a Function at the bare function shape with default [[Prototype]].
    Value* lower_is_plain_function(Builder& b, Value* obj);
    // `is.collection`: an object at the instance shape of collection class
    // `cls` (bronze_abi_tls.h collection_shapes), as an i32.
    Value* lower_is_collection(Builder& b, Value* obj, int32_t cls);
    // Whether the view at `ptr`, of element kind `kind` (an i64), answers
    // `length` from its header the way the runtime's read would
    // (rtTypedArrayChainPristine). An i32.
    Value* typed_array_chain_pristine(Builder& b, Value* ptr, Value* kind,
                                      brass::Value** shape_is = nullptr);
    // Whether the runtime has looked at the typed arrays' prototypes since one
    // last changed anywhere, and found them as they were made.
    brass::Value* typed_array_latch_current(brass::Builder& b);

    bool is_known_non_ref(Value* val) const;
    // Stores the Value bits `val` at `addr` (an access of `alias_class`), then,
    // where `val` is not a Number in its double form, runs `on_non_number` and
    // (with `need_barrier`) the write barrier on the store's own address, as
    // every C++ slot store gives it (HeapValue). The builder leaves in the join.
    void store_value(Builder& b, Value* addr, Value* val, uint8_t alias_class, bool need_barrier,
                     const std::function<void(Builder&)>& on_non_number = {});
    // The same store at `base + index * 8 + offset`, one scaled-index store;
    // the address itself is computed only on the barrier's path.
    void store_value_indexed(Builder& b, Value* base, Value* index, int32_t offset, Value* val, uint8_t alias_class,
                             bool need_barrier, const std::function<void(Builder&)>& on_non_number = {});
    Value* box_number(Builder& b, Value* f64_val);

    void lower_method_def(Builder& b, Value* obj, uint32_t key_index, Value* closure);

    // A value's object payload and shape word (every object kind has one),
    // and whether it is an object at all; a non-object reads its shape word
    // off a mapped block, and `is_object` false refuses every way.
    void receiver_shape(Builder& b, Value* obj, Value*& is_object, Value*& ptr, Value*& shape);
    // The base a header word (offset below 32) of the object at `ptr` is read
    // through: `ptr` where `is_object` holds, else a mapped block, so a read
    // never goes through a payload that is no pointer.
    Value* object_or_blank(Builder& b, Value* ptr, Value* is_object);
    // The base a slot is read at: base + slot_word * 8 +
    // BRONZE_ABI_OBJ_SLOTS_OFFSET, inline or overflow.
    Value* slot_base(Builder& b, Value* ptr, Value* slot_word);
    // Slot `slot_word` of the plain object at `ptr` (inline or overflow).
    Value* load_slot(Builder& b, Value* ptr, Value* slot_word);
    // load_slot as a branch on the slot word (inline or overflow), leaving
    // the builder in the join: for a point that may be split.
    Value* load_slot_br(Builder& b, Value* ptr, Value* slot_word) { return load_slot_at(b, ptr, slot_word); }
    static Value* load_slot_at(Builder& b, Value* ptr, Value* slot_word);
    // The address of slot `slot_word` of the object at `ptr`, by a branch on
    // the slot word as load_slot_at reads it.
    static Value* slot_address(Builder& b, Value* ptr, Value* slot_word);

private:
    // A site's way-0 shape and slot words, from its packed row
    // (bronze_abi_layout.h, "the HOT array"), addressed off the site's own
    // base: what every way-0 guard compares and loads.
    int32_t hot_row_off(const IcSite& site) const;
    Value* way0_shape(Builder& b, const IcSite& site);
    Value* way0_slot_word(Builder& b, const IcSite& site);
    // Monomorphic way-0 guard on a pre-computed receiver shape: checks that
    // `is_object` holds, `shape` matches way 0 of `site`, and its slot word is an
    // own data slot. A write passes `number_store`, its value is a Number,
    // and then also hits a double slot's entry (whose slot word it masks).
    void emit_mono_slot_guard(Builder& b, Value* shape, Value* is_object, const IcSite& site,
                              Value*& hit, Value*& slot_word, Value* number_store = nullptr);

    bool inline_sets_ = true;
    bool cold_code_ = false;
    bool in_process_ = false;
    bool inline_elem_fast_paths_ = false;
    bool use_module_stubs_ = true;
    std::string key_map_sym_ = "__bronze_key_map";
    std::string ic_table_sym_ = "__bronze_ic_table";
    uint32_t ic_site_count_ = 0;
    std::function<Value*(Builder&)> module_delta_fn_;
    std::function<std::string(const char*)> module_sym_fn_;
    std::function<void(Builder&, uint32_t)> slow_count_fn_;
    std::function<void(Builder&, uint32_t, bool)> arm_mark_fn_;
    std::vector<uint32_t> slow_sites_;
    const std::vector<uint32_t>* elem_cell_sites_ = nullptr;
    std::function<Value*(Builder&)> elem_cells_base_fn_;
    std::function<void(Builder&, uint32_t, Value*)> shape_turn_fn_;
    SharedSite* shared_ = nullptr;
};

// An element key as the Value the helpers take.
Value* boxed_elem_key(Builder& b, Value* index);

} // namespace il2mir
