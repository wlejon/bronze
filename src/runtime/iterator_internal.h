#pragma once

#include <cstdint>

#include "runtime/gc.h"
#include "runtime/iterator.h"
#include "runtime/string.h"
#include "runtime/value.h"

namespace bronze::runtime {

StringHeader* keyNext();
StringHeader* keyDone();
StringHeader* keyValue();
StringHeader* keyReturn();

bool isCallable(Value v);
Value callMethod(Rooted<Value>& fn, Rooted<Value>& thisValue);
Value namedProp(Value obj, StringHeader* key);
Value proxyMethodOf(Value proxy, Value symbolKey);
// What CreateAsyncFromSyncIterator's methods do (iterator_async_from_sync.cpp),
// each answering a promise of an iterator result. `Continue` is what follows a
// call of the sync iterator's method that answered the object `result`;
// `closeOnRejection` as 27.1.6.4 has it.
Value asyncFromSyncNext(Rooted<Value>& syncRecord);
Value asyncFromSyncContinue(Rooted<Value>& syncRecord, Rooted<Value>& result, bool closeOnRejection);
uint64_t iteratorProtoSelf(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*);

}  // namespace bronze::runtime
