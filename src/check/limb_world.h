#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "check/integer_facts.h"
#include "runtime/signed_limbs.h"

// The world of runtime/limbs.h over integers that are only partly known: a limb
// is a polynomial, what an operation answers is a new unknown bound by what the
// operation promises, and a question that what is known does not settle is
// answered in every way there is, one run for each.
namespace bronze::check {

class Integers {
public:
    struct Limb {
        Poly p;
    };
    // A number of places to shift by: 2^k and 2^(64 - k).
    struct Places {
        Poly up, down;
    };
    // What a run ends with where an operation is asked something it does not
    // promise to answer, or a claim is not shown.
    struct Refuted {
        std::string why;
    };

    // Runs `body` once for each way its questions can be answered. Throws
    // Refuted.
    static size_t everyWay(const std::function<void(Integers&)>& body);

    // --- What limbs.h asks for.
    Limb of(uint64_t v);
    Limb addCarry(const Limb& a, const Limb& b, Limb& carry);
    Limb subBorrow(const Limb& a, const Limb& b, Limb& borrow);
    Limb mulAdd(const Limb& a, const Limb& b, const Limb& c, const Limb& d, Limb& high);
    Limb divide(const Limb& high, const Limb& low, const Limb& d, Limb& rem);
    Limb shiftUp(const Limb& a, const Places& k, const Limb& low, Limb& high);
    Limb shiftDown(const Limb& high, const Limb& low, const Places& k);
    Limb plus(const Limb& a, const Limb& b);
    Limb minus(const Limb& a, const Limb& b);
    Limb takeTop(Limb& a);
    Limb invert(const Limb& a) { return {base_ - Poly(1) - a.p}; }
    // Of limbs that are not known what comes of their bits is not either; of two
    // that are all sign, each 0 or B - 1, it is.
    Limb bits(runtime::limbs::BitOp op, const Limb& a, const Limb& b);
    bool toTop(const Limb& a, Places& k);
    bool less(const Limb& a, const Limb& b);
    bool equal(const Limb& a, const Limb& b);
    bool isZero(const Limb& a);
    // By what these of runtime::limbs are proven to do.
    Limb quotientDigit(Limb* u, const Limb* v, size_t n);
    Limb subtractProduct(Limb* u, const Limb& q, const Limb* v, size_t n);
    void addBack(Limb* u, const Limb* v, size_t n);
    int compare(const Limb* a, size_t an, const Limb* b, size_t bn);
    void subtract(const Limb* a, size_t an, const Limb* b, size_t bn, Limb* out);

    // --- What a proof asks for.
    enum class Sign { None, Plus, Minus };
    struct Asked {
        runtime::limbs::BitOp op;
        Limb a, b, answer;
        Sign signA, signB;
    };
    // What `bits` was asked in this run, in turn.
    const std::vector<Asked>& asked() const { return asked_; }
    const Poly& base() const { return base_; }
    Poly power(size_t limbs) const;
    std::vector<Limb> number(size_t limbs);
    Poly value(const std::vector<Limb>& limbs, size_t from, size_t count) const {
        return value(limbs.data() + from, count);
    }
    Poly value(const Limb* limbs, size_t count) const;
    // Has everything that is known, times each power of B up to this one, at
    // hand for whatever is to be shown.
    void lookUpTo(size_t power) { reach_ = power; }
    // Tells the ways apart where a carry alone is added to a limb: it is known
    // from there on whether one comes out.
    void followCarries() { followCarries_ = true; }
    // That `p`, a limb, so many times is at most `most`, which bounds what it is
    // multiplied into closer than its being a limb does.
    void cap(const Poly& p, int64_t times, const Poly& most) { caps_.push_back({p, times, most}); }
    // What the opposite of a claim about a limb may be multiplied by.
    void scaleBy(const Poly& p) { scales_.push_back(p); }
    // `p` with what this run found to be 0 or 1 in its place.
    Poly settled(Poly p) const;
    // A power of two between 2 and 2^63, with 2^64 the product of its parts: the
    // one there is in a run, asked for before any number is.
    Places places();
    // Makes 2^64 twice an unknown, by which its half has a name.
    void halves();
    Poly half() const { return *half_; }
    // An unknown of which nothing is known yet.
    uint32_t name() { return unknowns_++; }
    Poly unknown(const Poly& atMost);
    void given(const Poly& notNegative) { facts_.push_back(notNegative); }
    const std::vector<Poly>& facts() const { return facts_; }
    // That `p` is not negative: by what is known, `also` (each itself shown or
    // a product of two such), and that the opposite, times any of `scales`,
    // contradicts it.
    void claim(const Poly& p, const std::string& what, std::vector<Poly> also = {}, std::vector<Poly> scales = {});
    void claimEqual(const Poly& a, const Poly& b, const std::string& what);

private:
    Limb bounded(const Poly& p);
    Limb bit();
    // Which of `ways` this run takes; what each adds is not negative.
    size_t choose(std::vector<std::vector<Poly>> ways);
    bool contradicts(const std::vector<Poly>& more) const;
    std::pair<Poly, Poly> split(const Poly& limb, const Places& k);

    Poly base_ = Poly::unknown(0);
    uint32_t unknowns_ = 1;
    std::vector<Poly> facts_;
    // A number of so many limbs that is `p`.
    void write(Limb* out, size_t limbs, const Poly& p);
    struct Cap {
        Poly limb;
        int64_t times;
        Poly most;
    };
    std::vector<Cap> caps_;
    std::vector<Asked> asked_;
    std::vector<std::pair<Poly, Poly>> movedUp_;
    std::vector<Poly> scales_;
    size_t reach_ = 0;
    bool followCarries_ = false;
    std::vector<std::pair<uint32_t, int64_t>> found_;
    Places places_;
    std::optional<Poly> half_;
    // Not negative, by the bounds of what was multiplied last.
    std::vector<Poly> products_;
    Poly factor_;
    // What the digit before leaves to the next one, times B.
    std::vector<Poly> lent_;
    std::vector<std::pair<Poly, std::pair<Poly, Poly>>> splits_;
    // The ways taken, and how many there were, up to where this run is.
    std::vector<std::pair<size_t, std::vector<size_t>>>* script_ = nullptr;
    size_t at_ = 0;
};

}  // namespace bronze::check
