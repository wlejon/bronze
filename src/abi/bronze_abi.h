#ifndef BRONZE_ABI_H
#define BRONZE_ABI_H

/*
 * The ABI between the C++ runtime and Brass-generated code: every symbol
 * generated code links against, and nothing else. This header is pure C
 * (abi_check.c compiles it as C to enforce that): C cannot express a C++
 * class, so a type whose calling convention differs from its bit pattern
 * (MSVC returns classes with user-defined constructors via a hidden sret
 * pointer, shifting every argument register) is unrepresentable here.
 *
 * The registry below is the single source of truth. It expands into the C
 * prototypes at the bottom of this header (which the runtime's definitions
 * are checked against), and is used by the Brass backend
 * (`src/codegen-brass/il2mir`). Adding a helper is one X(...) line; a
 * signature drift between the two sides is therefore structurally impossible.
 *
 * Drift between two BUILDS is a different failure, and it has its own
 * tripwire: the build hashes this file into BRONZE_ABI_FINGERPRINT
 * (src/abi/CMakeLists.txt), codegen stamps that value into every emitted
 * object as `const uint32_t bronze_object_abi_fingerprint`, and both
 * program entries (src/rt/rt.cpp's main, embed's runMain) compare the
 * object's stamp against the runtime's own value before bronze_main runs
 * (runtime/abi_guard.h). An object compiled by a bronze whose ABI differs
 * from the runtime it is linked with therefore dies at startup with both
 * values named — or at link, for an object old enough to carry no stamp —
 * instead of reading garbage through a drifted signature. (The motivating
 * failure: a host adopted a stale object after a helper grew a parameter,
 * and the runtime read the missing argument as stack garbage — not a
 * crash, but half-minute stalls at nondeterministic points.) Editing this
 * header is what moves the version; there is no number to forget.
 */

/*
 * ---- the loadable-module surface ----------------------------------------
 *
 * A compiled module is not only an object for a host's own link step: with
 * `--emit-shared` it is a DLL/.so/.dylib a host LOADS at run time, and a
 * loader that cannot see the host's build has to learn everything it needs
 * from symbols. There are exactly four, all named after the module's entry
 * (`--entry-symbol`, default `bronze_main`), and this is the whole contract:
 *
 *   <entry>                    void(void) — the module's top level.
 *   <entry>_abi_fingerprint    const uint32_t — the stamp described above.
 *                              Spelled `bronze_object_abi_fingerprint` for
 *                              the default entry, which is the historical
 *                              name src/rt/rt.cpp and embed_run.cpp link.
 *   <entry>_host_globals       const, 4-byte aligned:
 *
 *                                  uint32_t count;
 *                                  char     names[];  // `count` NUL-terminated
 *                                                     // UTF-8 names, back to back
 *
 *   <entry>_key_constants      const, 4-byte aligned. Uncompressed:
 *                                  uint32_t count;
 *                                  // repeated `count` times:
 *                                  //   uint32_t len; uint8_t bytes[len]; uint8_t 0;
 *                              When `count` carries kCompressedKeyManifestFlag
 *                              (0x80000000u), followed by:
 *                                  uint32_t rawSize;
 *                                  uint32_t compSize;
 *                                  uint8_t  payload[compSize]; // raw deflate of entries
 *
 *   <entry>_native_imports     WRITABLE, 8-byte aligned — the module's
 *                              native import table:
 *
 *                                  uint32_t count;
 *                                  uint32_t namesOffset; // from the table's first byte
 *                                  uint64_t slots[count];
 *                                  char     names[];     // at namesOffset: `count`
 *                                                        // pairs of NUL-terminated
 *                                                        // "name", "signature"
 *
 *                              One slot per native the module was compiled
 *                              to call directly (`--native-manifest`), each
 *                              named "<kind> <path>" — `function
 *                              bro.mesh.box`, `method bro.ai.AIAgent.move`,
 *                              `constructor bro.ai.AIAgent`, `getter
 *                              bro.time.scale`, `setter bro.time.scale` — with
 *                              the canonical signature text beside it, or
 *                              "class <path>" with an empty signature for a
 *                              slot that holds the class's tag. Every call
 *                              site loads its slot and calls through it. The
 *                              slots start as the address of
 *                              bronze_native_unbound (class slots as 0) and
 *                              are filled by name from the host's registry —
 *                              by embed::bindNativeImports if the loader
 *                              asks, and by the entry's own first call
 *                              (bronze_native_bind) regardless. A module
 *                              compiled against no natives defines the table
 *                              with count 0. The symbol names the image's
 *                              own table, which is its HOME thread's (the
 *                              first to run the entry): each other thread
 *                              runs on a per-thread copy of the module's
 *                              writable data (bronze_module_instance) and
 *                              its entry binds that copy for itself.
 *
 * The manifest is what the module was compiled against — the `--host-globals`
 * list, verbatim and in the order the manifest gave it. It exists because
 * `--host-globals` is a CONTRACT between two builds: a name in it compiled
 * into a plain provided-global read, so a host that forgets to register that
 * name hands the program a global read with nothing behind it. A loader diffs
 * this list against what it has registered and refuses by name, before the
 * entry runs, instead of failing somewhere inside the program's top level.
 *
 * A module compiled with no manifest still DEFINES the symbol, with count 0.
 * "No manifest" and "not a bronze module" must not be the same observation,
 * and the absence of a symbol cannot tell them apart.
 *
 * Primitives only, exactly as the registry below is: a count and bytes. The
 * loader is not necessarily C++, and even when it is, the sret rule the top
 * of this header states applies to everything a module exports.
 */

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The one function-pointer shape generated code is entered through
 * (function objects' code pointers). Primitives only, by construction.
 * `env_bits` carries the closure's environment record;
 * `undefined` for a function that captures nothing. */
typedef uint64_t (*bronze_fn_code)(uint64_t env_bits, uint64_t this_bits, uint32_t argc,
                                   const uint64_t* argv_bits);

/* Bit patterns of the NaN-boxed `undefined` and `null` values, so generated
 * code can materialize them as plain i64 constants. Pinned against the
 * runtime's Value constructors by static_asserts in rt_state.cpp. */
#define BRONZE_ABI_FALSE_BITS     0xFFFF000000000000ull
#define BRONZE_ABI_TRUE_BITS      0xFFFF000000000001ull
#define BRONZE_ABI_NULL_BITS      0xFFFF000000000002ull
#define BRONZE_ABI_UNDEFINED_BITS 0xFFFF000000000003ull

/* A function object whose `name` was never recorded, as the key index
 * `bronze_create_function` and `bronze_function_singleton` take.
 *
 * Every function the COMPILER creates has one — 10.2.9 SetFunctionName gives
 * even an anonymous function expression the empty string — so this is not
 * "anonymous". It is the runtime's own native builtins, which are function
 * objects made from a C function pointer and have no key index to name: for
 * those `f.name` and `f.length` stay the named hard error they have always
 * been, rather than answering "" and 0, which would be two wrong facts about
 * `Object.keys`. */
#define BRONZE_ABI_FN_NAME_NONE 0xFFFFFFFFu
/* "there is no interned key index for this read" — what a COMPUTED read passes
 * where a named one passes its site's key id. Runtime-side callers only:
 * no instruction is ever emitted with it. */
#define BRONZE_ABI_KEY_NONE 0xFFFFFFFFu

/* What the SYNTAX of a function decided about the object, as one byte the
 * compiler hands `bronze_create_function` and `bronze_function_singleton`.
 *
 * Two of ECMA-262 10.2's answers cannot be recovered from anything the runtime
 * can see — an arrow, a method and a plain function expression produce the same
 * code pointer, the same parameters and the same body — and both are
 * observable: `new (() => {})` is a TypeError (10.2.2 gives a non-constructor
 * no [[Construct]]), and `({ m(){} }).m.prototype` is `undefined` (15.4.4
 * defines a MethodDefinition without one). So they travel from the parser
 * rather than being guessed at the allocation.
 *
 * GENERATOR and ASYNC ride in the same byte because they are the same kind of
 * fact and are wanted in the same places: `Object.prototype.toString` needs
 * them to answer "[object AsyncGeneratorFunction]", and a generator has a
 * `prototype` while being no constructor at all, which no single bit could say.
 *
 * ORDINARY is the default a function object created with no flags gets — every
 * native builtin, which is a C function pointer with no syntax behind it — and
 * it is today's behaviour spelled out rather than a new one. */
#define BRONZE_ABI_FN_FLAG_CONSTRUCT   0x01u
#define BRONZE_ABI_FN_FLAG_PROTOTYPE   0x02u
#define BRONZE_ABI_FN_FLAG_GENERATOR   0x04u
#define BRONZE_ABI_FN_FLAG_ASYNC       0x08u
#define BRONZE_ABI_FN_FLAG_CLASS_CTOR  0x10u
/* Not compiled from source text: a runtime builtin, a bound function, or a
 * function the host registered. It is the bit `Function.prototype.toString`
 * asks — 20.2.3.5 gives exactly these the NativeFunction string, and every
 * other function object its own source — and generated code never sets it,
 * because a function bronze compiled is by construction not one of these. */
#define BRONZE_ABI_FN_FLAG_NATIVE      0x20u
/* The function requires its closure environment record to be passed on call.
 * When false, the wrapper ignores `env` and passing `undefined` is sound. */
#define BRONZE_ABI_FN_FLAG_NEEDS_ENV   0x40u
/* Compiled code may enter this function's `code` itself — load the code and
 * env words and call it with the pinned register it already holds — instead of
 * through bronze_dynamic_call / bronze_construct. Set only by an image build
 * (an executable, a shared module, an AOT module image: code that is machine
 * code for the life of the process), and only for a function whose body never
 * reads the new.target scope: no GetNewTarget (which every function an arrow
 * reads new.target through has), no `super()` (whose proxy-base path reads
 * it), and neither a generator nor an async function. The flag is one
 * predicate's answer, il::functionEntersDirectly, and the compiler sets nothing
 * else on its strength.
 *
 * Why entering directly is the same call. What the runtime path does that a
 * direct entry skips, and what makes each unobservable for such a function:
 *   - NewTargetScope(undefined) for a call: only a read of the scope sees it,
 *     and the body has none. A NATIVE carries the flag too (set by
 *     FunctionHeader::create), every one but the Object constructor, whose
 *     read of the scope is the one a native makes; its realm slot is 0, which
 *     a direct call's realm test answers as "any realm" only with the
 *     native's arity at most the argument count, since C++ reads argv up to
 *     its arity unpadded;
 *   - CalleeRealmScope: enters nothing when the callee's realm is the current
 *     one, which the caller checks against bronze_tls_block.realm_slot (a
 *     function's realm slot is the top 24 bits of the word at
 *     BRONZE_ABI_FN_FLAGS_WORD_OFFSET);
 *   - rtEnterJs's dynamic-module token, its enter hook and its C++ entry
 *     scope: they exist for JIT code the tiered engine may still interpret or
 *     free, and for a C++ caller without the pinned register — none of which
 *     applies to image code called from compiled code;
 *   - padding a short call to the arity: the compiled wrapper reads an absent
 *     argument as undefined itself, and a function with an `arguments` object
 *     has arity 0;
 *   - a CALL of a class constructor must throw (10.2.1 step 2), so a call
 *     enters directly only with BRONZE_ABI_FN_FLAG_CLASS_CTOR clear; `new`
 *     may enter a class constructor directly (the construct contract below
 *     BRONZE_ABI_FN_CTOR_VETTED_OFFSET). */
#define BRONZE_ABI_FN_FLAG_DIRECT_CALL 0x80u
#define BRONZE_ABI_FN_FLAGS_ORDINARY (BRONZE_ABI_FN_FLAG_CONSTRUCT | BRONZE_ABI_FN_FLAG_PROTOTYPE)

/* The uninitialized-binding singleton (runtime/value.h Tag::Uninitialized):
 * what an environment slot holds for a `let`, `const` or `class` binding
 * between the moment its scope is entered and the moment its declaration is
 * evaluated. Generated code materializes it directly — `env.init.tdz` is a
 * plain `bronze_env_set` of this constant — so no helper exists to produce
 * it, and no helper ever returns it. Pinned against the runtime's Value
 * constructor by a static_assert in rt_object.cpp. */
#define BRONZE_ABI_UNINITIALIZED_BITS 0xFFFF000000000008ull

/* A property descriptor that a compile-time literal already settled, as the
 * mask `bronze_define_own_attr` takes in place of the object 6.2.6.5 would
 * have decoded.
 *
 * Each of the four data fields needs TWO bits and not one, because 10.1.6.3
 * distinguishes a field the descriptor OMITS from a field it sets to false: an
 * omitted `writable` leaves an existing property's writability alone and
 * defaults to false only on a new one, so "absent" and "present and false" are
 * different programs. HAS says the literal wrote the field; the second bit
 * carries what it wrote.
 *
 * `get` and `set` have no bits: an accessor descriptor is not lowered this
 * way, and a mask that could not spell one is what makes that refusal
 * checkable here rather than only at the call site. */
#define BRONZE_ABI_DESC_HAS_VALUE        0x01u
#define BRONZE_ABI_DESC_HAS_WRITABLE     0x02u
#define BRONZE_ABI_DESC_WRITABLE         0x04u
#define BRONZE_ABI_DESC_HAS_ENUMERABLE   0x08u
#define BRONZE_ABI_DESC_ENUMERABLE       0x10u
#define BRONZE_ABI_DESC_HAS_CONFIGURABLE 0x20u
#define BRONZE_ABI_DESC_CONFIGURABLE     0x40u
/* Not a field: the mask came from `Object.defineProperty(o, 'k', {...})`
 * rather than from `defineProperties`, so a non-object target's TypeError names
 * that member. */
#define BRONZE_ABI_DESC_FROM_DEFINE_PROPERTY 0x80u

/* COROUTINE BODIES. A generator, an async function and an async generator
 * each compile to a body that runs on a brass coroutine frame, and to a stub
 * that `bronze_coro_start`s it with one of these kinds.
 *
 * A body suspends with one of the SUSPEND kinds, which the backend puts in
 * the low two bits of the suspension's brass state id so that the resumer
 * reads it off the frame header: START ends a generator's argument binding
 * (15.5.3 runs it at the call, the body at the first `next`), YIELD hands a
 * value out, AWAIT one to await, and DELEGATE hands out an inner iterator's
 * result object as it is (a `yield*`, 27.5.3.8).
 *
 * A resumption continues the body in one of brass's CoroResumeMode modes. The
 * resumer passes the ADDRESS of a rooted cell holding the sent value, and the
 * body reads the value through it: the cell is updated when a collection
 * moves what it names, and the frame's own resume word would not be. */
#define BRONZE_ABI_CORO_GENERATOR       0u
#define BRONZE_ABI_CORO_ASYNC           1u
#define BRONZE_ABI_CORO_ASYNC_GENERATOR 2u
#define BRONZE_ABI_SUSPEND_START        0u
#define BRONZE_ABI_SUSPEND_YIELD        1u
#define BRONZE_ABI_SUSPEND_AWAIT        2u
#define BRONZE_ABI_SUSPEND_DELEGATE     3u
#define BRONZE_ABI_SUSPEND_KIND_MASK    3u
#define BRONZE_ABI_RESUME_NEXT          0u
#define BRONZE_ABI_RESUME_THROW         1u
#define BRONZE_ABI_RESUME_RETURN        2u
/* Not a resumption: `iter.delegate` in this mode answers the value it is given,
 * an awaited iterator result, and throws the TypeError when that is no object. */
#define BRONZE_ABI_DELEGATE_CHECK       3u

#include "abi/bronze_abi_functions.h"
#include "abi/bronze_abi_layout.h"
enum {
    BRONZE_FN_DESC_METHOD      = 1u << 0,
    BRONZE_FN_DESC_CONSTRUCTOR = 1u << 1,
    BRONZE_FN_DESC_ASYNC       = 1u << 2,
    BRONZE_FN_DESC_TOPLEVEL    = 1u << 3,
    BRONZE_FN_DESC_BUILTIN     = 1u << 4,
    /* A helper of the self-hosted builtins (src/selfhost): a frame that is
     * part of a builtin's own algorithm, which Error.stack leaves out as it
     * leaves out a C++ builtin's internal calls. */
    BRONZE_FN_DESC_HIDDEN      = 1u << 5,
    /* Code of the function that calls it, moved out (opt/core/outline_loops.h):
     * the two frames are one, at the position of this one. */
    BRONZE_FN_DESC_PART        = 1u << 6,
};

typedef struct bronze_fn_desc {
    const char* name;
    const char* file;
    uint32_t def_line;
    uint32_t def_col;
    uint32_t flags;
    const void* code;
} bronze_fn_desc;

/*
 * One source position in a compiled function's pc table. `file` indexes the
 * range's `files` (the compiled module's source files): a function's code
 * can come from more than one file — a program's merged top level runs every
 * imported module's top-level statements — so the file is per position, not
 * the descriptor's. BRONZE_PC_FILE_DESC (or an index past `file_count`)
 * means the descriptor's own file.
 */
#define BRONZE_PC_FILE_DESC 0xFFFFFFFFu

/*
 * `inline_frame` is 0 for the range's own code, else a 1-based index into
 * the range's `inline_frames`: the position is in the body of a call that was
 * compiled in place (lower/inline_guarded.cpp), and `line`/`col`/`file` are
 * the callee's own.
 */
typedef struct bronze_pc_entry {
    uint32_t pc_offset;
    uint32_t line;
    uint32_t col;
    uint32_t file;
    uint32_t inline_frame;
} bronze_pc_entry;

/*
 * A call compiled in place, as a stack trace reports it: the callee's frame
 * (`desc`), then the frame the call sits in, at the call's position (`line`,
 * `col`, `file` as a pc entry's) — the range's own function when `parent` is
 * 0, else the callee of inline frame `parent` (1-based, this range's table).
 */
typedef struct bronze_inline_frame {
    const bronze_fn_desc* desc;
    uint32_t line;
    uint32_t col;
    uint32_t file;
    uint32_t parent;
} bronze_inline_frame;

typedef struct bronze_code_range {
    const void* code_start;
    uint32_t code_size;
    uint32_t pc_count;
    const bronze_fn_desc* desc;
    /* `pc_count` bronze_pc_entry positions, encoded: each relative to the one
     * before it, a LEB128 head ((pc_offset delta << 2) | file changed |
     * inline frame changed << 1), the line delta zigzagged, the column, then
     * the file and the inline frame where the head says they changed
     * (src/runtime/pc_table.h reads and writes them).
     * When BRONZE_CODE_RANGE_PC_CHUNKED is set in `flags`, `pc_table` points
     * to a 4-byte-aligned PCTZ v1/v2 chunk blob and `pc_count` holds the 0-based
     * function index in that chunk. */
    const uint8_t* pc_table;
    const char* const* files;
    uint32_t file_count;
    /* The function's brass stack map, encoded (brass encode_stack_maps, one
     * function whose code starts at `code_start`; format version 3, compact,
     * which a runtime reading only versions 1 and 2 refuses, so this text is
     * part of the fingerprint): the frames of this code the
     * collector walks, and where each holds a Value. Emitted into every
     * compiled object; a loaded image's registration hands it to brass's code
     * registry (bronze_register_code_ranges) unless the code's maps are
     * registered already, as a JIT's are. Null when the function has none.
     * When BRONZE_CODE_RANGE_SM_CHUNKED is set in `flags`, `stack_map` points
     * to a 4-byte-aligned BSMZ v1 chunk blob and `stack_map_size` holds the
     * 0-based function index in that chunk's decoded ModuleStackMap. */
    uint32_t stack_map_size;
    const uint8_t* stack_map;
    /* The inline frames the pc table's entries name; null and 0 when none. */
    const bronze_inline_frame* inline_frames;
    uint32_t inline_frame_count;
    uint32_t flags; /* BRONZE_CODE_RANGE_* */
} bronze_code_range;

/* The range is a function's resume twin (brass docs/speculation_and_deopt.md,
 * section 7): its generic code, entered where a guard of the function's
 * speculated code failed and finishing that activation. `desc` is the
 * function's, and the frame under a twin's is the one the guard left: a stack
 * walk reports the twin's position for the activation and, at its caller's,
 * passes over that function and the calls compiled into it. */
#define BRONZE_CODE_RANGE_TWIN 1u
#define BRONZE_CODE_RANGE_PC_CHUNKED 2u
#define BRONZE_CODE_RANGE_SM_CHUNKED 4u

#define BRONZE_CODE_RANGE_COUNT_PACKED 0x80000000u
#define BRONZE_PACKED_CODE_TABLE_MAGIC    0x31524342u /* "BCR1" */
#define BRONZE_PACKED_CODE_TABLE_VER      1u
#define BRONZE_PACKED_CODE_TABLE_MAGIC_V2 0x32524342u /* "BCR2" */
#define BRONZE_PACKED_CODE_TABLE_VER_V2   2u

/*
 * Packed AOT code-range and debug metadata table (BCR1 / BCR2). Emitted at
 * `<entry>_code_ranges` / `bronze_object_code_ranges` when
 * `<entry>_code_range_count` carries BRONZE_CODE_RANGE_COUNT_PACKED
 * (low 31 bits = range_count).
 *
 * BCR1 keeps `.text` entry pointers in `code_addrs[]` and `desc_codes[]`.
 * BCR2 (used for single-`.text` AotLinker images) stores a single `.text` base
 * pointer directly in `code_addrs` (`const void* text_base`), sets
 * `desc_codes = NULL`, prepends modular u32 delta `code_off[range_count]`
 * (`UINT32_MAX` = NULL, else `text_base + prev`) to `bounds_blob`, and appends
 * modular u32 delta `desc_code_off[desc_count]` to `debug_blob` right after
 * `desc.flags`.
 *
 * `bounds_blob` (inflated once at registration):
 *   [BCR2 only] u32 code_off_delta[range_count]
 *   u32 code_size[range_count]
 *   u32 sm_chunk_idx[range_count]   (UINT32_MAX = none)
 *   u32 sm_fn_idx[range_count]
 *
 * `debug_blob` (inflated lazily on first stack trace / profiler lookup):
 *   u32 name_pool_bytes, u32 inline_frame_count
 *   char name_pool[name_pool_bytes] (NUL-terminated; offset 0 is "")
 *   desc SoA [desc_count]: name_off, file_idx, def_line, def_col, flags
 *   [BCR2 only] u32 desc_code_off_delta[desc_count]
 *   inline_frame SoA [inline_frame_count]: desc_idx, line, col, file_idx, parent
 *   range debug SoA [range_count]: desc_idx, pc_chunk_idx, pc_fn_idx,
 *                                  inl_off, inl_cnt, flags
 */
typedef struct bronze_packed_code_table {
    uint32_t magic;
    uint32_t version;
    uint32_t range_count;
    uint32_t desc_count;
    uint32_t file_count;
    uint32_t pc_chunk_count;
    uint32_t sm_chunk_count;
    uint32_t bounds_raw_size;
    uint32_t bounds_comp_size; /* 0 = raw, >0 = raw deflate */
    uint32_t debug_raw_size;
    uint32_t debug_comp_size;  /* 0 = raw, >0 = raw deflate */
    uint32_t reserved;
    const void* const* code_addrs;
    const void* const* desc_codes;
    const char* const* files;
    const uint8_t* const* pc_chunks;
    const uint8_t* const* sm_chunks;
    const uint8_t* bounds_blob;
    const uint8_t* debug_blob;
} bronze_packed_code_table;

/*
 * The per-thread ABI data block: every mutable word generated code shares
 * with the runtime, one instance per OS thread, fetched once per compiled
 * function through bronze_tls_block_addr() and read or written at fixed byte
 * offsets from that base. One block rather than one thread_local per word
 * because Windows cannot import a thread_local across a DLL boundary, so
 * per-thread data costs a call — and one call covering every word is the
 * cheapest that call gets.
 *
 * The layout is ABI: the BRONZE_TLS_*_OFF constants below are what codegen
 * emits, the runtime static_asserts them against this struct (tls_block.cpp),
 * and any change here moves the fingerprint. Field order is by heat.
 *
 * No exception state lives here. A throw is a native raise (brass's
 * zero-cost EH): generated code calls inside a `try` as `invoke` with a
 * landing pad, and a runtime helper throws a C++
 * brass::runtime::BrassException, which the same unwinder carries through
 * compiled frames (runtime/exception.h).
 *
 * The fields:
 *
 *  - proto_epoch: the prototype-mutation epoch (runtime/object.h): what
 *    makes a cached depth > 0 property hit sound, read inline by the
 *    proto-hit fast path. It is always EVEN (it starts at
 *    BRONZE_ABI_PROTO_EPOCH_FIRST and moves by BRONZE_ABI_PROTO_EPOCH_STEP),
 *    so its low word is never a heap header's: every header's low 16 bits
 *    are BRONZE_ABI_TAG_OBJECT, which is odd. That is what lets this block,
 *    which is the first field's address, stand in for a receiver that is no
 *    object: a guard steers its header read here and the header compare
 *    alone refuses it, with no separate test that the value was an object.
 *
 *  - alloc_cursor / alloc_limit: the inline-allocation window. They ARE the
 *    thread heap's young bump region: the collector (brass::gc::Heap, bound
 *    to these two words by runtime/heap.cpp) allocates from them itself and
 *    resets them after each collection. Generated code bump-allocates plain
 *    objects, arrays and environments from [cursor, limit), writing each
 *    one's collector header (gc_cell_header | size) in the word before the
 *    bronze header. The inline path only ever ADVANCES cursor when the
 *    object fits — it can never collect — and every miss falls back to the
 *    allocating helper, which collects when it must. Under a stress mode the
 *    collector keeps the window empty so every allocation reaches it. Zero/
 *    zero is the initial state: the unsigned subtraction limit-cursor is
 *    then 0, no size fits, and the fast path is dormant.
 *
 *  - plain_shape: the plain object root shape pointer for inline object
 *    creation; array_shape the same for an inline array.
 */

#include "abi/bronze_abi_tls.h"

/* proto_epoch's first value and its step: both even, so the epoch's low 16
 * bits are never BRONZE_ABI_TAG_OBJECT (odd) and the block's first word reads
 * as no header (see proto_epoch above). Nonzero, so a zeroed cache entry's
 * epoch word never matches. */
#define BRONZE_ABI_PROTO_EPOCH_FIRST    2
#define BRONZE_ABI_PROTO_EPOCH_STEP     2

/* Shape::slot_keys always allocates at least BRONZE_ABI_SLOTKEY_MIN_SLOTS zeroed
 * entries past word 0, so slots < BRONZE_ABI_SLOTKEY_MIN_SLOTS can be read
 * without a bounds check. Valid data entries carry bit 0 (BRONZE_ABI_SLOTKEY_DATA)
 * set and store the raw key index shifted left by BRONZE_ABI_SLOTKEY_KEY_SHIFT
 * (no +1 bias needed since zeroed empty/non-data entries have bit 0 clear). */
#define BRONZE_ABI_SLOTKEY_MIN_SLOTS    64u

/* C-type expansion of the tokens, scoped to the prototype block below and
 * #undef'd after, so consumers can rebind the tokens. */
#define BRONZE_ABI_U64    uint64_t
#define BRONZE_ABI_U32    uint32_t
#define BRONZE_ABI_I32    int32_t
#define BRONZE_ABI_F64    double
#define BRONZE_ABI_BOOL   bool
#define BRONZE_ABI_CSTR   const char*
#define BRONZE_ABI_PU64   const uint64_t*
#define BRONZE_ABI_PU32   const uint32_t*
#define BRONZE_ABI_PU8    const uint8_t*
#define BRONZE_ABI_MU64   uint64_t*
#define BRONZE_ABI_MU32   uint32_t*
#define BRONZE_ABI_TLSPTR bronze_tls_block*
#define BRONZE_ABI_FNPTR  bronze_fn_code
#define BRONZE_ABI_VPTR   void*
#define BRONZE_ABI_CVPTR  const void*
#define BRONZE_ABI_VOID   void
#define BRONZE_ABI_NOARGS void

#define BRONZE_ABI_DECLARE(name, RET, PARAMS) RET name PARAMS;
BRONZE_ABI_FUNCTIONS(BRONZE_ABI_DECLARE)
#undef BRONZE_ABI_DECLARE

#undef BRONZE_ABI_U64
#undef BRONZE_ABI_U32
#undef BRONZE_ABI_I32
#undef BRONZE_ABI_F64
#undef BRONZE_ABI_BOOL
#undef BRONZE_ABI_CSTR
#undef BRONZE_ABI_PU64
#undef BRONZE_ABI_PU32
#undef BRONZE_ABI_PU8
#undef BRONZE_ABI_MU64
#undef BRONZE_ABI_MU32
#undef BRONZE_ABI_TLSPTR
#undef BRONZE_ABI_FNPTR
#undef BRONZE_ABI_VPTR
#undef BRONZE_ABI_CVPTR
#undef BRONZE_ABI_VOID
#undef BRONZE_ABI_NOARGS

#ifdef __cplusplus
}
#endif

#endif /* BRONZE_ABI_H */
