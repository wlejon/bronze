#include "runtime/builtin_web_internal.h"
#include "support/deflate.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "abi/bronze_abi.h"
#include "runtime/exception.h"
#include "runtime/fn.h"
#include "runtime/gc.h"
#include "runtime/native_handle.h"
#include "runtime/object.h"
#include "runtime/promise.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_property.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/shape.h"
#include "runtime/string.h"
#include "runtime/value.h"

namespace bronze::runtime::web_detail {

using bronze::support::deflate::DeflateFormat;
using bronze::support::deflate::Deflater;
using bronze::support::deflate::Inflater;

namespace {

constexpr double kBrandCompressionStream = 9007199254740945.0;
constexpr double kBrandDecompressionStream = 9007199254740946.0;

namespace CodecSlot {
enum : uint32_t { Brand, Readable, Writable, kCount };
}

struct DeflateBox {
    std::unique_ptr<Deflater> state;
};

struct InflateBox {
    std::unique_ptr<Inflater> state;
};

void destroyDeflateBox(void* p) { delete static_cast<DeflateBox*>(p); }
void destroyInflateBox(void* p) { delete static_cast<InflateBox*>(p); }

bool parseCodecFormat(Value arg, DeflateFormat& out) {
    Rooted<Value> s{rtValueToString(arg)};
    const std::string fmt = rtUtf8Chars(s.get().asString<StringHeader>());
    if (fmt == "gzip") {
        out = DeflateFormat::Gzip;
        return true;
    }
    if (fmt == "deflate") {
        out = DeflateFormat::Zlib;
        return true;
    }
    if (fmt == "deflate-raw") {
        out = DeflateFormat::Raw;
        return true;
    }
    return false;
}

bool isCodecObj(Value v, double brand) noexcept {
    if (!v.isObject() || v.asObject<HeapObjectHeader>()->flags != HeapKind::Plain) return false;
    const auto* o = v.asObject<ObjectHeader>();
    return o->internalSlotCount() == CodecSlot::kCount &&
           o->internalSlot(0).rawBits() == Value::fromDouble(brand).rawBits();
}

void enqueueBytes(Rooted<Value>& ctrl, const std::vector<uint8_t>& out) {
    if (out.empty()) return;
    Rooted<Value> chunk{makeUint8Array(out.data(), out.size())};
    Rooted<Value> ek{rtMakeString("enqueue")};
    Rooted<Value> fn{Value(bronze_elem_get(ctrl.get().rawBits(), ek.get().rawBits()))};
    RootedBlock cargs(1);
    cargs.set(0, chunk.get());
    bronze_dynamic_call(fn.get().rawBits(), ctrl.get().rawBits(), 1, cargs.data());
}

uint64_t compressTransformFn(uint64_t envBits, uint64_t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> handle{Value(envBits)};
    RootedArgs args{argc, argv};
    auto* box = static_cast<DeflateBox*>(rtHandleDataAnyRealm(handle.get()));
    if (!box || !box->state) {
        return rtThrowTypeError("CompressionStream is already finished").rawBits();
    }
    std::vector<uint8_t> in;
    if (argc < 1 || !appendBufferSource(args[0], in)) {
        return rtThrowTypeError("CompressionStream chunk must be a BufferSource").rawBits();
    }
    std::vector<uint8_t> out;
    box->state->push(in.data(), in.size(), out);
    if (argc > 1 && args[1].isObject()) {
        Rooted<Value> ctrl{args[1]};
        enqueueBytes(ctrl, out);
    }
    return Value::fromUndefined().rawBits();
}

uint64_t compressFlushFn(uint64_t envBits, uint64_t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> handle{Value(envBits)};
    RootedArgs args{argc, argv};
    auto* box = static_cast<DeflateBox*>(rtHandleDataAnyRealm(handle.get()));
    if (!box || !box->state) return Value::fromUndefined().rawBits();
    std::vector<uint8_t> out;
    box->state->finish(out);
    box->state.reset();
    if (argc > 0 && args[0].isObject()) {
        Rooted<Value> ctrl{args[0]};
        enqueueBytes(ctrl, out);
    }
    return Value::fromUndefined().rawBits();
}

uint64_t decompressTransformFn(uint64_t envBits, uint64_t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> handle{Value(envBits)};
    RootedArgs args{argc, argv};
    auto* box = static_cast<InflateBox*>(rtHandleDataAnyRealm(handle.get()));
    if (!box || !box->state) {
        return rtThrowTypeError("DecompressionStream is already finished").rawBits();
    }
    std::vector<uint8_t> in;
    if (argc < 1 || !appendBufferSource(args[0], in)) {
        return rtThrowTypeError("DecompressionStream chunk must be a BufferSource").rawBits();
    }
    std::vector<uint8_t> out;
    std::string err;
    if (!box->state->push(in.data(), in.size(), out, err)) {
        box->state.reset();
        return rtThrowTypeError(err.empty() ? "DecompressionStream corrupt data" : err).rawBits();
    }
    if (argc > 1 && args[1].isObject()) {
        Rooted<Value> ctrl{args[1]};
        enqueueBytes(ctrl, out);
    }
    return Value::fromUndefined().rawBits();
}

uint64_t decompressFlushFn(uint64_t envBits, uint64_t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> handle{Value(envBits)};
    RootedArgs args{argc, argv};
    auto* box = static_cast<InflateBox*>(rtHandleDataAnyRealm(handle.get()));
    if (!box || !box->state) return Value::fromUndefined().rawBits();
    std::vector<uint8_t> out;
    std::string err;
    const bool ok = box->state->finish(out, err);
    box->state.reset();
    if (!ok) {
        return rtThrowTypeError(err.empty() ? "DecompressionStream truncated input" : err)
            .rawBits();
    }
    if (argc > 0 && args[0].isObject()) {
        Rooted<Value> ctrl{args[0]};
        enqueueBytes(ctrl, out);
    }
    return Value::fromUndefined().rawBits();
}

Value buildCodecStream(double brand, Value proto, Rooted<Value>& handle,
                       NativeFunctionCode transformCode, NativeFunctionCode flushCode) {
    Rooted<Value> protoRoot{proto};
    Rooted<Value> tf{Value(bronze_create_object())};
    Rooted<Value> tfn{rtMakeNativeClosure(transformCode, handle, 2)};
    Rooted<Value> ffn{rtMakeNativeClosure(flushCode, handle, 1)};
    setOwnProp(tf, "transform", tfn, /*enumerable=*/true);
    setOwnProp(tf, "flush", ffn, /*enumerable=*/true);
    Rooted<Value> undef{Value::fromUndefined()};
    Rooted<Value> ts{createTransformStreamInstance(tf, undef, undef)};

    Rooted<Value> rk{rtMakeString("readable")};
    Rooted<Value> wk{rtMakeString("writable")};
    Rooted<Value> readable{Value(bronze_elem_get(ts.get().rawBits(), rk.get().rawBits()))};
    Rooted<Value> writable{Value(bronze_elem_get(ts.get().rawBits(), wk.get().rawBits()))};

    ObjectHeader* inst = ObjectHeader::createWithInternalSlots(
        rtHeap(), rtArena(), rtRootShapeForPrototype(protoRoot.get()), CodecSlot::kCount);
    inst->header.flags = HeapKind::Plain;
    inst->setInternalSlot(CodecSlot::Brand, Value::fromDouble(brand));
    inst->setInternalSlot(CodecSlot::Readable, readable.get());
    inst->setInternalSlot(CodecSlot::Writable, writable.get());
    return Value::fromObject(inst);
}

uint64_t compressionStreamCtorImpl(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    if (argc < 1) {
        return rtThrowTypeError("CompressionStream requires a format argument").rawBits();
    }
    DeflateFormat fmt = DeflateFormat::Gzip;
    if (!parseCodecFormat(args[0], fmt)) {
        return rtThrowTypeError("CompressionStream: unsupported compression format").rawBits();
    }
    auto* box = new DeflateBox{std::make_unique<Deflater>(fmt)};
    Rooted<Value> handle{
        rtMakeHandle(box, destroyDeflateBox, Finalize::InSweep, Value::fromUndefined(), nullptr)};
    return buildCodecStream(kBrandCompressionStream, webBuiltins().compressionStreamProto, handle,
                            compressTransformFn, compressFlushFn)
        .rawBits();
}

uint64_t decompressionStreamCtorImpl(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    if (argc < 1) {
        return rtThrowTypeError("DecompressionStream requires a format argument").rawBits();
    }
    DeflateFormat fmt = DeflateFormat::Gzip;
    if (!parseCodecFormat(args[0], fmt)) {
        return rtThrowTypeError("DecompressionStream: unsupported compression format").rawBits();
    }
    auto* box = new InflateBox{std::make_unique<Inflater>(fmt)};
    Rooted<Value> handle{
        rtMakeHandle(box, destroyInflateBox, Finalize::InSweep, Value::fromUndefined(), nullptr)};
    return buildCodecStream(kBrandDecompressionStream, webBuiltins().decompressionStreamProto,
                            handle, decompressTransformFn, decompressFlushFn)
        .rawBits();
}

uint64_t csGetReadable(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Value self(thisBits);
    if (!isCodecObj(self, kBrandCompressionStream)) {
        return rtThrowTypeError("CompressionStream.prototype.readable: incompatible receiver")
            .rawBits();
    }
    return self.asObject<ObjectHeader>()->internalSlot(CodecSlot::Readable).rawBits();
}

uint64_t csGetWritable(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Value self(thisBits);
    if (!isCodecObj(self, kBrandCompressionStream)) {
        return rtThrowTypeError("CompressionStream.prototype.writable: incompatible receiver")
            .rawBits();
    }
    return self.asObject<ObjectHeader>()->internalSlot(CodecSlot::Writable).rawBits();
}

uint64_t dsGetReadable(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Value self(thisBits);
    if (!isCodecObj(self, kBrandDecompressionStream)) {
        return rtThrowTypeError("DecompressionStream.prototype.readable: incompatible receiver")
            .rawBits();
    }
    return self.asObject<ObjectHeader>()->internalSlot(CodecSlot::Readable).rawBits();
}

uint64_t dsGetWritable(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Value self(thisBits);
    if (!isCodecObj(self, kBrandDecompressionStream)) {
        return rtThrowTypeError("DecompressionStream.prototype.writable: incompatible receiver")
            .rawBits();
    }
    return self.asObject<ObjectHeader>()->internalSlot(CodecSlot::Writable).rawBits();
}

}  // namespace

void initCompressionBuiltins() {
    auto& w = webBuiltins();
    buildWebClass("CompressionStream",
                  webSubclassable<compressionStreamCtorImpl, &WebBuiltins::compressionStreamCtor>, 1,
                  w.compressionStreamCtor, w.compressionStreamProto);
    {
        Rooted<Value> proto{w.compressionStreamProto};
        setProtoGetter(proto, "readable", csGetReadable);
        setProtoGetter(proto, "writable", csGetWritable);
        w.compressionStreamProto = proto.get();
    }

    buildWebClass("DecompressionStream",
                  webSubclassable<decompressionStreamCtorImpl, &WebBuiltins::decompressionStreamCtor>,
                  1, w.decompressionStreamCtor, w.decompressionStreamProto);
    {
        Rooted<Value> proto{w.decompressionStreamProto};
        setProtoGetter(proto, "readable", dsGetReadable);
        setProtoGetter(proto, "writable", dsGetWritable);
        w.decompressionStreamProto = proto.get();
    }
}

}  // namespace bronze::runtime::web_detail
