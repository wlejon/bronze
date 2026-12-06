#ifndef BRONZE_ABI_HANDLE_H
#define BRONZE_ABI_HANDLE_H

/* Native handle & FunctionHeader ABI layout constants extracted from
 * bronze_abi_layout.h so both headers stay strictly under 1,000 lines.
 * Included by bronze_abi_layout.h; pure C compatible. */

/* FunctionHeader (runtime/fn.h). A function begins with the object prefix —
 * the shape word and the overflow block, holding its statics (a bare shape:
 * no inline slots) — and its own fields follow. */
#define BRONZE_ABI_OBJ_FLAGS_FUNCTION       2
#define BRONZE_ABI_OBJ_FLAGS_PROXY          14
#define BRONZE_ABI_FN_CODE_OFFSET           24
#define BRONZE_ABI_FN_ENV_OFFSET            32
#define BRONZE_ABI_FN_FLAGS_WORD_OFFSET     40
#define BRONZE_ABI_FN_CTOR_VETTED_OFFSET    41
#define BRONZE_ABI_FN_REALM_SHIFT           40
#define BRONZE_ABI_FN_PROTOTYPE_OFFSET      48
#define BRONZE_ABI_FN_INSTANCE_SHAPE_OFFSET 56
#define BRONZE_ABI_FN_NAME_OFFSET           64
#define BRONZE_ABI_FN_ARITY_OFFSET          72
#define BRONZE_ABI_FN_LENGTH_OFFSET         76
#define BRONZE_ABI_FN_PARENT_OFFSET         80
#define BRONZE_ABI_FN_HEADER_BYTES          88

/* Total bytes of a plain object with no internal slots and default inline slots. */
#define BRONZE_ABI_PLAIN_OBJECT_BYTES       56

/* Function-flags inline-slot prediction bits. */
#define BRONZE_ABI_FN_INLINE_SLOTS_SHIFT    8
#define BRONZE_ABI_FN_INLINE_SLOTS_MASK     0x3Fu

/* Fn-singleton table entry layout. */
#define BRONZE_ABI_FNSLOT_SIZE              16
#define BRONZE_ABI_FNSLOT_CODE_OFFSET       0
#define BRONZE_ABI_FNSLOT_VALUE_OFFSET      8

/* Minimum payload bytes for every Object-tagged heap allocation. */
#define BRONZE_ABI_OBJ_MIN_PAYLOAD          8

/* Native handle cell layout (runtime/native_handle.cpp): a HeapKind::Plain
 * ObjectHeader with BRONZE_ABI_OBJ_INLINE_SLOTS (4) inline property slots
 * followed by BRONZE_ABI_HANDLE_SLOT_COUNT (5) immutable internal slots.
 * Pinned by static_asserts in runtime/native_handle.cpp. */
#define BRONZE_ABI_HANDLE_SLOT_COUNT        5u
#define BRONZE_ABI_HANDLE_SIZE_BYTES        96u
#define BRONZE_ABI_HANDLE_DATA_OFF          56
#define BRONZE_ABI_HANDLE_DTOR_OFF          64
#define BRONZE_ABI_HANDLE_BRAND_MAGIC_OFF   72
#define BRONZE_ABI_HANDLE_CLASS_TAG_OFF     80
#define BRONZE_ABI_HANDLE_REALM_SLOT_OFF    88
#define BRONZE_ABI_HANDLE_BRAND_BITS        0x0000B805EAD1C377ULL
#define BRONZE_ABI_HOST_BRAND_BIT           1ULL

#endif /* BRONZE_ABI_HANDLE_H */
