#pragma once

#include <algorithm>
#include <exception>
#include <string>
#include <vector>

#include "check/prove_limbs.h"

// What the proofs of limb arithmetic share.
namespace bronze::check {

using Limbs = std::vector<Integers::Limb>;
using Hints = std::vector<Poly>;

template <class Body>
LimbProof prove(const Body& body) {
    LimbProof proof;
    try {
        body(proof);
        proof.proven = true;
    } catch (const Integers::Refuted& r) {
        proof.failure = r.why;
    } catch (const std::exception& e) {
        proof.failure = e.what();
    }
    return proof;
}

// Runs every way of one case, and names the case where it is refuted.
template <class Body>
void theCase(LimbProof& proof, const std::string& name, const Body& body) {
    try {
        proof.ways += Integers::everyWay(body);
    } catch (Integers::Refuted& r) {
        throw Integers::Refuted{r.why + " (" + name + ")"};
    }
}

inline std::string sizes(size_t an, size_t bn) { return std::to_string(an) + " limbs, " + std::to_string(bn); }

// The bounds of a number's limbs, each times the limb's place.
inline void bounds(const Integers& w, const Limbs& limbs, size_t count, Hints& out) {
    for (size_t i = 0; i < count; ++i) {
        out.push_back(limbs[i].p * w.power(i));
        out.push_back((w.base() - Poly(1) - limbs[i].p) * w.power(i));
    }
}

// The number a difference is `power(limbs)` times.
inline Poly over(const Poly& difference, const Integers& w, size_t limbs) {
    // B may be a product of unknowns; each of its terms divides the same way.
    Poly rest = difference, out;
    const Poly place = w.power(limbs);
    const auto& [placeTerm, placeTimes] = *place.terms().begin();
    for (const auto& [term, times] : rest.terms()) {
        Poly::Term left = term;
        bool divides = times % placeTimes == 0;
        for (const uint32_t v : placeTerm) {
            const auto at = std::find(left.begin(), left.end(), v);
            if (at == left.end()) {
                divides = false;
                break;
            }
            left.erase(at);
        }
        if (!divides) throw Integers::Refuted{"what differs is more than a carry"};
        Poly one(times / placeTimes);
        for (const uint32_t v : left) one = one * Poly::unknown(v);
        out += one;
    }
    return out;
}

// That `answer`, of `n` limbs, is `wanted`, from which it can differ by a
// carry out of the top only: both are known to be numbers of n limbs.
inline void claimSame(Integers& w, const Limbs& answer, size_t n, const Poly& wanted, const std::string& what, Hints also) {
    const Poly value = w.value(answer, 0, n);
    const Poly carry = over(value - wanted, w, n);
    if (carry.isZero()) return;
    bounds(w, answer, n, also);
    w.claim(carry, what, also, {w.power(n)});
    w.claim(Poly() - carry, what, also, {w.power(n)});
}

}  // namespace bronze::check
