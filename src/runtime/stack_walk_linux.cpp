// walkStack on Linux x64: from the unwind tables (.eh_frame) every program and
// library carries, since C++ is compiled without frame pointers. Runs in a signal
// handler on the sampled thread: it allocates nothing and takes no lock
// (_dl_find_object is made for that), and of the thread it reads the stack alone.
// Code no table is of (what the JITs made) keeps frame pointers, and is walked by them.
#include "runtime/stack_sampling.h"

#if defined(__linux__) && defined(__x86_64__)

#include <dlfcn.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

#if defined(__GLIBC__) && defined(__GLIBC_PREREQ)
#if __GLIBC_PREREQ(2, 35)
#define BRONZE_HAS_FIND_OBJECT 1
extern "C" int _dl_find_object(void*, struct dl_find_object*) noexcept __attribute__((weak));
#endif
#endif

namespace bronze::runtime::sampling {

namespace {

constexpr int kRbp = 6, kRsp = 7, kRa = 16, kRegs = 17;

struct Machine {
    uint64_t reg[kRegs];
    uint64_t lo, hi;  // the stack
    bool read(uint64_t at, uint64_t& out) const {
        if (at < lo || at >= hi || hi - at < 8) return false;
        std::memcpy(&out, reinterpret_cast<const void*>(at), 8);
        return true;
    }
};

#if BRONZE_HAS_FIND_OBJECT

struct Cursor {
    const uint8_t* p;
    template <typename T>
    T take() {
        T v;
        std::memcpy(&v, p, sizeof v);
        p += sizeof v;
        return v;
    }
    uint64_t uleb() {
        uint64_t v = 0;
        for (int shift = 0;; shift += 7) {
            const uint8_t b = *p++;
            if (shift < 64) v |= uint64_t(b & 0x7F) << shift;
            if (!(b & 0x80)) return v;
        }
    }
    int64_t sleb() {
        uint64_t v = 0;
        int shift = 0;
        uint8_t b;
        do {
            b = *p++;
            if (shift < 64) v |= uint64_t(b & 0x7F) << shift;
            shift += 7;
        } while (b & 0x80);
        if (shift < 64 && (b & 0x40)) v |= ~uint64_t(0) << shift;
        return static_cast<int64_t>(v);
    }
    // A pointer as a DW_EH_PE_* encoding has it: absolute, or from where it stands.
    bool pointer(uint8_t enc, uint64_t& out) {
        const auto at = reinterpret_cast<uint64_t>(p);
        switch (enc & 0x0F) {
            case 0x00: case 0x04: case 0x0C: out = take<uint64_t>(); break;
            case 0x01: out = uleb(); break;
            case 0x02: out = take<uint16_t>(); break;
            case 0x03: out = take<uint32_t>(); break;
            case 0x09: out = static_cast<uint64_t>(sleb()); break;
            case 0x0A: out = static_cast<uint64_t>(int64_t(take<int16_t>())); break;
            case 0x0B: out = static_cast<uint64_t>(int64_t(take<int32_t>())); break;
            default: return false;
        }
        if ((enc & 0x70) == 0x10) out += at;
        return (enc & 0x70) <= 0x10;
    }
};

struct Rule {
    enum Kind : uint8_t { Same, Unknown, At, Is, Register, AtExpr, IsExpr } kind = Same;
    int64_t n = 0;                  // from the CFA, or a register
    const uint8_t* expr = nullptr;  // its length first
};

struct Rules {
    Rule reg[kRegs];
    int cfaReg = kRsp;
    int64_t cfaOff = 8;
    const uint8_t* cfaExpr = nullptr;
};

// The few of DWARF's operations that compilers and linkers use here.
bool evaluate(const uint8_t* expr, const Machine& m, const uint64_t* first, uint64_t& out) {
    Cursor c{expr};
    const uint64_t length = c.uleb();
    const uint8_t* end = c.p + length;
    uint64_t s[16];
    int n = 0;
    if (first) s[n++] = *first;
    while (c.p < end) {
        const uint8_t op = *c.p++;
        if (n > 14) return false;
        if (op >= 0x30 && op <= 0x4F) { s[n++] = op - 0x30u; continue; }
        if (op >= 0x70 && op <= 0x8F) {
            const int r = op - 0x70;
            const int64_t off = c.sleb();
            if (r >= kRegs) return false;
            s[n++] = m.reg[r] + static_cast<uint64_t>(off);
            continue;
        }
        switch (op) {
            case 0x08: s[n++] = c.take<uint8_t>(); continue;
            case 0x09: s[n++] = static_cast<uint64_t>(int64_t(c.take<int8_t>())); continue;
            case 0x0A: s[n++] = c.take<uint16_t>(); continue;
            case 0x0B: s[n++] = static_cast<uint64_t>(int64_t(c.take<int16_t>())); continue;
            case 0x0C: s[n++] = c.take<uint32_t>(); continue;
            case 0x0D: s[n++] = static_cast<uint64_t>(int64_t(c.take<int32_t>())); continue;
            case 0x10: s[n++] = c.uleb(); continue;
            case 0x11: s[n++] = static_cast<uint64_t>(c.sleb()); continue;
            default: break;
        }
        if (n < 1) return false;
        if (op == 0x06) { if (!m.read(s[n - 1], s[n - 1])) return false; continue; }
        if (op == 0x23) { s[n - 1] += c.uleb(); continue; }
        if (n < 2) return false;
        const uint64_t b = s[--n];
        uint64_t& a = s[n - 1];
        switch (op) {
            case 0x1A: a &= b; break;
            case 0x1C: a -= b; break;
            case 0x1E: a *= b; break;
            case 0x21: a |= b; break;
            case 0x22: a += b; break;
            case 0x24: a = b < 64 ? a << b : 0; break;
            case 0x2A: a = int64_t(a) >= int64_t(b); break;
            default: return false;
        }
    }
    if (n < 1) return false;
    out = s[n - 1];
    return true;
}

struct Entry {
    const uint8_t *start, *end;                // the function's own program
    const uint8_t *commonStart, *commonEnd;    // and what goes before it
    uint64_t pc;
    uint64_t codeAlign;
    int64_t dataAlign;
    uint8_t enc;
    bool signal;
};

// The entry `pc` is in, by the sorted table the linker made.
bool find(uint64_t pc, Entry& e) {
    if (!_dl_find_object) return false;
    struct dl_find_object object;
    if (_dl_find_object(reinterpret_cast<void*>(pc), &object) != 0 || !object.dlfo_eh_frame) return false;
    const auto* head = static_cast<const uint8_t*>(object.dlfo_eh_frame);
    if (head[0] != 1 || head[2] != 0x03 || head[3] != 0x3B) return false;
    Cursor c{head + 4};
    uint64_t section;
    if (!c.pointer(head[1], section)) return false;
    const uint32_t count = c.take<uint32_t>();
    const uint8_t* table = c.p;
    const auto base = reinterpret_cast<uint64_t>(head);
    const auto at = [&](uint32_t i, int which) {
        int32_t v;
        std::memcpy(&v, table + 8 * size_t(i) + 4 * which, 4);
        return base + static_cast<uint64_t>(int64_t(v));
    };
    if (count == 0 || pc < at(0, 0)) return false;
    uint32_t lo = 0, hi = count;
    while (hi - lo > 1) {
        const uint32_t mid = lo + (hi - lo) / 2;
        (at(mid, 0) <= pc ? lo : hi) = mid;
    }
    Cursor f{reinterpret_cast<const uint8_t*>(at(lo, 1))};
    const uint32_t length = f.take<uint32_t>();
    if (length == 0 || length == 0xFFFFFFFFu) return false;
    e.end = f.p + length;
    const uint8_t* here = f.p;
    const uint32_t back = f.take<uint32_t>();
    if (back == 0) return false;

    Cursor k{here - back};
    const uint32_t commonLength = k.take<uint32_t>();
    if (commonLength == 0 || commonLength == 0xFFFFFFFFu) return false;
    e.commonEnd = k.p + commonLength;
    if (k.take<uint32_t>() != 0) return false;
    const uint8_t version = *k.p++;
    const char* more = reinterpret_cast<const char*>(k.p);
    k.p += std::strlen(more) + 1;
    e.codeAlign = k.uleb();
    e.dataAlign = k.sleb();
    if ((version == 1 ? *k.p++ : k.uleb()) != uint64_t(kRa)) return false;
    e.enc = 0;
    e.signal = false;
    if (more[0] == 'z') {
        const uint64_t size = k.uleb();
        const uint8_t* after = k.p + size;
        for (const char* a = more + 1; *a; ++a) {
            uint64_t skipped;
            if (*a == 'R') e.enc = *k.p++;
            else if (*a == 'S') e.signal = true;
            else if (*a == 'L') ++k.p;
            else if (*a == 'P') { const uint8_t enc = *k.p++; if (!k.pointer(enc & 0x7F, skipped)) return false; }
            else break;
        }
        k.p = after;
    } else if (more[0]) {
        return false;
    }
    e.commonStart = k.p;

    uint64_t range;
    if (!f.pointer(e.enc, e.pc) || !f.pointer(e.enc & 0x0F, range)) return false;
    if (pc < e.pc || pc - e.pc >= range) return false;
    if (more[0] == 'z') { const uint64_t size = f.uleb(); f.p += size; }
    e.start = f.p;
    return true;
}

// Runs the rules' program from `p` up to where `pc` is.
bool follow(const Entry& e, const uint8_t* p, const uint8_t* end, uint64_t pc, Rules& r, const Rules& initial) {
    Cursor c{p};
    Rules kept[4];
    int depth = 0;
    uint64_t at = e.pc;
    const auto set = [&](uint64_t reg, Rule::Kind kind, int64_t n, const uint8_t* expr = nullptr) {
        if (reg < uint64_t(kRegs)) r.reg[reg] = Rule{kind, n, expr};
    };
    const auto skipExpr = [&] {
        const uint8_t* expr = c.p;
        const uint64_t n = c.uleb();
        c.p += n;
        return expr;
    };
    while (c.p < end && at <= pc) {
        const uint8_t op = *c.p++;
        const uint8_t low = op & 0x3F;
        if ((op & 0xC0) == 0x40) { at += low * e.codeAlign; continue; }
        if ((op & 0xC0) == 0x80) { set(low, Rule::At, int64_t(c.uleb()) * e.dataAlign); continue; }
        if ((op & 0xC0) == 0xC0) { if (low < kRegs) r.reg[low] = initial.reg[low]; continue; }
        switch (op) {
            case 0x00: break;
            case 0x01: if (!c.pointer(e.enc, at)) return false; break;
            case 0x02: at += c.take<uint8_t>() * e.codeAlign; break;
            case 0x03: at += c.take<uint16_t>() * e.codeAlign; break;
            case 0x04: at += c.take<uint32_t>() * e.codeAlign; break;
            case 0x05: { const uint64_t reg = c.uleb(); set(reg, Rule::At, int64_t(c.uleb()) * e.dataAlign); break; }
            case 0x06: { const uint64_t reg = c.uleb(); if (reg < uint64_t(kRegs)) r.reg[reg] = initial.reg[reg]; break; }
            case 0x07: set(c.uleb(), Rule::Unknown, 0); break;
            case 0x08: set(c.uleb(), Rule::Same, 0); break;
            case 0x09: { const uint64_t reg = c.uleb(); set(reg, Rule::Register, int64_t(c.uleb())); break; }
            case 0x0A: if (depth == 4) return false; kept[depth++] = r; break;
            case 0x0B: if (depth == 0) return false; r = kept[--depth]; break;
            case 0x0C: r.cfaReg = int(c.uleb()); r.cfaOff = int64_t(c.uleb()); r.cfaExpr = nullptr; break;
            case 0x0D: r.cfaReg = int(c.uleb()); r.cfaExpr = nullptr; break;
            case 0x0E: r.cfaOff = int64_t(c.uleb()); break;
            case 0x0F: r.cfaExpr = skipExpr(); break;
            case 0x10: { const uint64_t reg = c.uleb(); set(reg, Rule::AtExpr, 0, skipExpr()); break; }
            case 0x11: { const uint64_t reg = c.uleb(); set(reg, Rule::At, c.sleb() * e.dataAlign); break; }
            case 0x12: r.cfaReg = int(c.uleb()); r.cfaOff = c.sleb() * e.dataAlign; r.cfaExpr = nullptr; break;
            case 0x13: r.cfaOff = c.sleb() * e.dataAlign; break;
            case 0x14: { const uint64_t reg = c.uleb(); set(reg, Rule::Is, int64_t(c.uleb()) * e.dataAlign); break; }
            case 0x15: { const uint64_t reg = c.uleb(); set(reg, Rule::Is, c.sleb() * e.dataAlign); break; }
            case 0x16: { const uint64_t reg = c.uleb(); set(reg, Rule::IsExpr, 0, skipExpr()); break; }
            case 0x2E: c.uleb(); break;
            default: return false;
        }
    }
    return true;
}

// From a function to what called it, by its entry in the tables.
bool climb(Machine& m, uint64_t lookup, bool& signal) {
    Entry e;
    if (!find(lookup, e)) return false;
    Rules initial;
    if (!follow(e, e.commonStart, e.commonEnd, ~uint64_t(0), initial, Rules{})) return false;
    Rules r = initial;
    if (!follow(e, e.start, e.end, lookup, r, initial)) return false;
    uint64_t cfa;
    if (r.cfaExpr) {
        if (!evaluate(r.cfaExpr, m, nullptr, cfa)) return false;
    } else {
        if (r.cfaReg < 0 || r.cfaReg >= kRegs) return false;
        cfa = m.reg[r.cfaReg] + static_cast<uint64_t>(r.cfaOff);
    }
    Machine up = m;
    up.reg[kRsp] = cfa;
    for (int i = 0; i < kRegs; ++i) {
        const Rule& rule = r.reg[i];
        uint64_t at;
        switch (rule.kind) {
            case Rule::Same: break;
            case Rule::Unknown: if (i == kRa) up.reg[i] = 0; break;
            case Rule::At: if (!m.read(cfa + static_cast<uint64_t>(rule.n), up.reg[i])) return false; break;
            case Rule::Is: up.reg[i] = cfa + static_cast<uint64_t>(rule.n); break;
            case Rule::Register: if (rule.n < 0 || rule.n >= kRegs) return false; up.reg[i] = m.reg[rule.n]; break;
            case Rule::AtExpr: if (!evaluate(rule.expr, m, &cfa, at) || !m.read(at, up.reg[i])) return false; break;
            case Rule::IsExpr: if (!evaluate(rule.expr, m, &cfa, up.reg[i])) return false; break;
        }
    }
    m = up;
    signal = e.signal;
    return true;
}

#else

bool climb(Machine&, uint64_t, bool&) { return false; }

#endif

// By frame pointers: [fp] = the caller's, [fp + 8] = where it returns to.
bool climbByFramePointer(Machine& m) {
    const uint64_t fp = m.reg[kRbp];
    uint64_t next, ret;
    if ((fp & 7) != 0 || !m.read(fp, next) || !m.read(fp + 8, ret)) return false;
    m.reg[kRbp] = next;
    m.reg[kRsp] = fp + 16;
    m.reg[kRa] = ret;
    return true;
}

}  // namespace

bool answersSignal(uint64_t tid, int signal) {
    char line[256];
    std::snprintf(line, sizeof line, "/proc/self/task/%llu/status", static_cast<unsigned long long>(tid));
    std::FILE* f = std::fopen(line, "re");
    if (!f) return false;
    bool answers = true;
    while (std::fgets(line, sizeof line, f))
        if (std::strncmp(line, "SigBlk:", 7) == 0) {
            answers = !(std::strtoull(line + 7, nullptr, 16) >> (signal - 1) & 1);
            break;
        }
    std::fclose(f);
    return answers;
}

uint32_t walkStack(const void* context, uint64_t* pcs, uint64_t* sps, uint32_t maxFrames) {
    const auto& ctx = *static_cast<const LinuxX64Context*>(context);
    Machine m;
    for (int i = 0; i < 16; ++i) m.reg[i] = ctx.reg[i];
    m.reg[kRa] = ctx.pc;
    m.lo = ctx.stackLo;
    m.hi = ctx.stackHi;
    uint32_t n = 0;
    bool exact = true;  // the pc is of the instruction it is at, not of the one after a call
    while (n < maxFrames && m.reg[kRa] != 0) {
        const uint64_t pc = m.reg[kRa], sp = m.reg[kRsp];
        if (sps) sps[n] = sp;
        pcs[n++] = pc;
        bool signal = false;
        if (!climb(m, exact ? pc : pc - 1, signal) && !climbByFramePointer(m)) break;
        if (m.reg[kRsp] <= sp) break;  // only toward the stack's base
        exact = signal;
    }
    return n;
}

}  // namespace bronze::runtime::sampling

#endif
