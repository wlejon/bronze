#include "check/limb_world.h"

#include <algorithm>

namespace bronze::check {

using Limb = Integers::Limb;

size_t Integers::everyWay(const std::function<void(Integers&)>& body) {
    std::vector<std::pair<size_t, std::vector<size_t>>> script;
    size_t runs = 0;
    for (;;) {
        Integers w;
        w.script_ = &script;
        w.given(w.base_ - Poly(4));
        body(w);
        ++runs;
        while (!script.empty() && script.back().first + 1 == script.back().second.size()) script.pop_back();
        if (script.empty()) return runs;
        ++script.back().first;
    }
}

bool Integers::contradicts(const std::vector<Poly>& more) const {
    std::vector<Poly> all = facts_;
    all.insert(all.end(), more.begin(), more.end());
    if (impossibleTogether(all)) return true;
    if (reach_ == 0) return false;
    // That B is 4 or more is left out: by its powers a sum of tiny parts of large
    // products would be the lightest.
    // Nothing is gained by a product of more unknowns than the question has.
    size_t most = reach_ + 1;
    for (const Poly& p : more) most = std::max(most, p.degree());
    const size_t known = all.size();
    for (size_t k = 1; k <= reach_; ++k) {
        for (size_t i = 0; i < known; ++i) {
            if (all[i].degree() + k <= most && !(all[i] == base_ - Poly(4))) all.push_back(all[i] * power(k));
        }
    }
    Poly one(1);
    const Poly unit = half_ ? *half_ : base_;
    for (size_t k = 1; k <= reach_ + 1; ++k) {
        one = one * unit;
        all.push_back(one - Poly(1));
    }
    return impossibleTogether(all);
}

size_t Integers::choose(std::vector<std::vector<Poly>> ways) {
    // Each also times B, for an answer about a limb often tells of its place.
    for (std::vector<Poly>& way : ways) {
        for (size_t i = 0, n = way.size(); i < n; ++i) way.push_back(way[i] * base_);
    }
    if (at_ == script_->size()) {
        std::vector<size_t> open;
        for (size_t i = 0; i < ways.size(); ++i) {
            if (!contradicts(ways[i])) open.push_back(i);
        }
        if (open.empty()) throw Refuted{"what is known contradicts itself"};
        script_->push_back({0, std::move(open)});
    }
    const auto& [taken, open] = (*script_)[at_++];
    const size_t way = open[taken];
    facts_.insert(facts_.end(), ways[way].begin(), ways[way].end());
    return way;
}

Poly Integers::unknown(const Poly& atMost) {
    const Poly p = Poly::unknown(unknowns_++);
    given(p);
    given(atMost - p);
    return p;
}

Limb Integers::bounded(const Poly& p) {
    given(p);
    given(base_ - Poly(1) - p);
    return {p};
}

Limb Integers::bit() { return {unknown(Poly(1))}; }

Limb Integers::of(uint64_t v) {
    if (v == UINT64_MAX) return {base_ - Poly(1)};
    if (half_ && v == UINT64_MAX >> 1) return {*half_ - Poly(1)};
    if (v > 1) throw Refuted{"a constant that is not 0, 1 or B - 1"};
    return {Poly(static_cast<int64_t>(v))};
}

Limb Integers::addCarry(const Limb& a, const Limb& b, Limb& carry) {
    const Poly sum = a.p + b.p + carry.p;
    if ((b.p + carry.p).isZero()) return a;
    if (followCarries_ && b.p.isZero()) {
        carry = of(choose({{base_ - Poly(1) - sum}, {sum - base_}}));
        return bounded(sum - base_ * carry.p);
    }
    carry = bit();
    return bounded(sum - base_ * carry.p);
}

Limb Integers::subBorrow(const Limb& a, const Limb& b, Limb& borrow) {
    const Poly difference = a.p - b.p - borrow.p;
    if ((b.p + borrow.p).isZero()) return a;
    borrow = bit();
    return bounded(difference + base_ * borrow.p);
}

Limb Integers::mulAdd(const Limb& a, const Limb& b, const Limb& c, const Limb& d, Limb& high) {
    const Poly sum = a.p * b.p + c.p + d.p, most = base_ - Poly(1);
    if (a.p.isZero() && (c.p.isZero() || d.p.isZero())) {
        high = of(0);
        return {c.p + d.p};
    }
    // a * b is at most (B - 1)^2.
    products_ = {(most - a.p) * most, a.p * (most - b.p)};
    for (const Cap& cap : caps_) {
        if (cap.limb == b.p) products_ = {(most - a.p) * cap.most, a.p * (cap.most - b.p * Poly(cap.times))};
    }
    factor_ = b.p;
    if (reach_ > 0) facts_.insert(facts_.end(), products_.begin(), products_.end());
    high = {unknown(base_ - Poly(1))};
    return bounded(sum - base_ * high.p);
}

Limb Integers::divide(const Limb& high, const Limb& low, const Limb& d, Limb& rem) {
    claim(d.p - high.p - Poly(1), "the quotient of a division is a limb");
    const Limb q{unknown(base_ - Poly(1))};
    rem = bounded(high.p * base_ + low.p - q.p * d.p);
    given(d.p - rem.p - Poly(1));
    return q;
}

std::pair<Poly, Poly> Integers::split(const Poly& limb, const Places& k) {
    if (limb.isZero()) return {Poly(), Poly()};
    for (const auto& [of, parts] : splits_) {
        if (of == limb) return parts;
    }
    const Poly upper = unknown(k.down - Poly(1));
    const Poly lower = limb - k.up * upper;
    given(lower);
    given(k.up - Poly(1) - lower);
    splits_.push_back({limb, {upper, lower}});
    return splits_.back().second;
}

Limb Integers::shiftUp(const Limb& a, const Places& k, const Limb& low, Limb& high) {
    claim(k.up - Poly(1) - low.p, "what a shift brings in fits below it");
    const Poly moved = a.p * k.up + low.p, over = Poly::unknown(unknowns_) - Poly(1);
    // Nothing goes over where the limb is known to have room.
    if (contradicts({base_ + base_ - Poly(1) - moved + base_ * over, over * base_, moved - base_ - base_ * over}) ||
        contradicts({moved - base_})) {
        high = of(0);
        return bounded(moved);
    }
    high = {unknown(k.up - Poly(1))};
    return bounded(moved - base_ * high.p);
}

Limb Integers::shiftDown(const Limb& high, const Limb& low, const Places& k) {
    const Poly in = split(high.p, k).second, out = split(low.p, k).first + in * k.down;
    // Of the lowest places alone, moved up: 0 where they are.
    if (low.p.isZero()) movedUp_.push_back({out, in});
    return {out};
}

Limb Integers::plus(const Limb& a, const Limb& b) {
    const Poly sum = a.p + b.p;
    claim(base_ - Poly(1) - sum, "a sum is a limb", products_, {base_});
    return bounded(sum);
}

Limb Integers::minus(const Limb& a, const Limb& b) {
    std::vector<Poly> scales = scales_;
    scales.push_back(factor_);
    std::vector<Poly> also;
    for (size_t i = facts_.size() - std::min<size_t>(facts_.size(), 24); i < facts_.size(); ++i) {
        if (facts_[i].terms().size() <= 6) also.push_back(facts_[i] * base_);
    }
    claim(a.p - b.p, "a difference is not negative", std::move(also), std::move(scales));
    return bounded(a.p - b.p);
}

bool Integers::less(const Limb& a, const Limb& b) {
    return choose({{b.p - a.p - Poly(1)}, {a.p - b.p}}) == 0;
}

bool Integers::equal(const Limb& a, const Limb& b) {
    return choose({{a.p - b.p, b.p - a.p}, {b.p - a.p - Poly(1)}, {a.p - b.p - Poly(1)}}) == 0;
}

bool Integers::isZero(const Limb& a) {
    for (const auto& [moved, places] : movedUp_) {
        if (moved == a.p && !(places == a.p)) return isZero({places});
    }
    const bool zero = choose({{Poly() - a.p}, {a.p - Poly(1)}}) == 0;
    // Unknowns are not negative, so a sum of them is 0 where each is.
    const auto& terms = a.p.terms();
    const bool sum = std::all_of(terms.begin(), terms.end(), [](const auto& t) { return t.first.size() == 1 && t.second > 0; });
    if (zero && sum) {
        for (const auto& [term, times] : terms) found_.push_back({term[0], 0});
    }
    if (!zero && sum && terms.size() == 1 && contradicts({a.p - Poly(2)})) found_.push_back({terms.begin()->first[0], 1});
    return zero;
}

Poly Integers::settled(Poly p) const {
    for (const auto& [id, is] : found_) p = p.with(id, Poly(is));
    return p;
}

int Integers::compare(const Limb* a, size_t an, const Limb* b, size_t bn) {
    const Poly more = value(a, an) - value(b, bn);
    if (an != bn) throw Refuted{"numbers of different lengths are compared"};
    constexpr int kOrder[] = {-1, 0, 1};
    return kOrder[choose({{Poly(-1) - more}, {more, Poly() - more}, {more - Poly(1)}})];
}

void Integers::subtract(const Limb* a, size_t an, const Limb* b, size_t bn, Limb* out) {
    const Poly difference = value(a, an) - value(b, bn);
    claim(difference, "what is taken away is not more");
    write(out, an, difference);
}

void Integers::write(Limb* out, size_t limbs, const Poly& p) {
    // The lowest limb is what the others leave.
    Poly rest;
    for (size_t i = 1; i < limbs; ++i) {
        out[i] = {unknown(base_ - Poly(1))};
        rest += out[i].p * power(i);
    }
    out[0] = bounded(p - rest);
    given(p);
    given(power(limbs) - Poly(1) - p);
}

Limb Integers::quotientDigit(Limb* u, const Limb* v, size_t n) {
    const Poly before = value(u, n + 1), divisor = value(v, n);
    std::vector<Poly> also;
    for (size_t i = 0; i <= n; ++i) also.push_back((base_ - Poly(1) - u[i].p) * power(i));
    for (size_t i = 0; i < n; ++i) also.push_back(v[i].p * power(i + 1));
    for (const Poly& f : facts_) {
        if (f.terms().size() <= 6) also.push_back(f * power(n));
    }
    also.insert(also.end(), lent_.begin(), lent_.end());
    claim(divisor * base_ - before - Poly(1), "a digit is asked for where it is a limb", std::move(also));
    const Limb q{unknown(base_ - Poly(1))};
    const Poly left = before - q.p * divisor;
    write(u, n, left);
    u[n] = {Poly()};
    given(divisor - left - Poly(1));
    lent_ = {(divisor - left - Poly(1)) * base_};
    return q;
}

Limb Integers::subtractProduct(Limb* u, const Limb& q, const Limb* v, size_t n) {
    const Poly left = value(u, n + 1) - q.p * value(v, n);
    const bool borrows = choose({{left}, {Poly(-1) - left}}) == 1;
    write(u, n + 1, borrows ? left + power(n + 1) : left);
    return of(borrows);
}

void Integers::addBack(Limb* u, const Limb* v, size_t n) {
    const Poly sum = value(u, n + 1) + value(v, n), place = power(n + 1);
    const bool carries = choose({{place - Poly(1) - sum}, {sum - place}}) == 1;
    write(u, n + 1, carries ? sum - place : sum);
}

Poly Integers::power(size_t limbs) const {
    Poly p(1);
    while (limbs-- > 0) p = p * base_;
    return p;
}

std::vector<Limb> Integers::number(size_t limbs) {
    std::vector<Limb> out;
    for (size_t i = 0; i < limbs; ++i) out.push_back({unknown(base_ - Poly(1))});
    return out;
}

Poly Integers::value(const Limb* limbs, size_t count) const {
    Poly sum;
    for (size_t i = 0; i < count; ++i) sum += limbs[i].p * power(i);
    return sum;
}

Integers::Places Integers::places() {
    if (places_.up.isZero()) {
        places_ = {Poly::unknown(unknowns_), Poly::unknown(unknowns_ + 1)};
        unknowns_ += 2;
        base_ = places_.up * places_.down;
        facts_ = {places_.up - Poly(2), places_.down - Poly(2), base_ - Poly(4), (places_.down - Poly(2)) * places_.up};
    }
    return places_;
}

void Integers::halves() {
    half_ = Poly::unknown(unknowns_++);
    base_ = *half_ + *half_;
    facts_ = {*half_ - Poly(4)};
}

Limb Integers::takeTop(Limb& a) {
    const Limb top = bit();
    a = {a.p - top.p * *half_};
    given(a.p);
    given(*half_ - Poly(1) - a.p);
    return top;
}

Limb Integers::bits(runtime::limbs::BitOp op, const Limb& a, const Limb& b) {
    using runtime::limbs::BitOp;
    const auto signOf = [&](const Limb& x) {
        if (x.p.isZero()) return Sign::Plus;
        return contradicts({base_ - Poly(2) - x.p}) ? Sign::Minus : Sign::None;
    };
    Asked asked{op, a, b, {}, signOf(a), signOf(b)};
    if (asked.signA != Sign::None && asked.signB != Sign::None) {
        const bool x = asked.signA == Sign::Minus, y = asked.signB == Sign::Minus;
        asked.answer = of((op == BitOp::And ? x && y : op == BitOp::Or ? x || y : x != y) ? UINT64_MAX : 0);
    } else {
        asked.answer = {unknown(base_ - Poly(1))};
    }
    asked_.push_back(asked);
    return asked.answer;
}

bool Integers::toTop(const Limb& a, Places& k) {
    k = places();
    // Shifted, it is a limb still, and has the top bit.
    const Poly moved = a.p * k.up;
    return choose({{a.p + a.p - base_}, {k.down - Poly(1) - a.p, (k.down - Poly(1) - a.p) * k.up, moved + moved - base_, base_ - Poly(1) - a.p - a.p}}) == 1;
}

void Integers::claim(const Poly& p, const std::string& what, std::vector<Poly> also, std::vector<Poly> scales) {
    const Poly opposite = Poly(-1) - p;
    also.push_back(opposite);
    for (const Poly& s : scales) also.push_back(opposite * s);
    if (!contradicts(also)) throw Refuted{"not shown: " + what};
}

void Integers::claimEqual(const Poly& a, const Poly& b, const std::string& what) {
    if (!(a - b).isZero()) throw Refuted{"not shown: " + what};
}

}  // namespace bronze::check
