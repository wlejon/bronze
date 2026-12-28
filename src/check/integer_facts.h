#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

// Integer reasoning for proofs about arithmetic on limbs, where a product of
// two 64-bit words is far out of reach of a solver that works on bits. A
// quantity is a polynomial with integer coefficients over unknowns, and 2^64
// is itself an unknown, B. Two quantities are equal when their polynomials are
// the same. That some are not all of them 0 or more is shown by a sum of them,
// each a positive number of times, that is a negative number: such a sum is
// looked for in floating point and then added up exactly, so nothing rests on
// the search.
namespace bronze::check {

class Poly {
public:
    // The unknowns of a term, sorted, each as often as it is multiplied.
    using Term = std::vector<uint32_t>;

    Poly() = default;
    Poly(int64_t constant) { add({}, constant); }
    static Poly unknown(uint32_t id) {
        Poly p;
        p.add({id}, 1);
        return p;
    }

    Poly& operator+=(const Poly& o);
    Poly& operator-=(const Poly& o);
    friend Poly operator+(Poly a, const Poly& b) { return a += b; }
    friend Poly operator-(Poly a, const Poly& b) { return a -= b; }
    friend Poly operator*(const Poly& a, const Poly& b);
    friend bool operator==(const Poly&, const Poly&) = default;

    bool isZero() const { return terms_.empty(); }
    std::optional<int64_t> constant() const;
    // The most unknowns multiplied in a term.
    size_t degree() const;
    const std::map<Term, int64_t>& terms() const { return terms_; }
    // With `value` in the place of an unknown.
    Poly with(uint32_t id, const Poly& value) const;
    std::string text() const;

private:
    // Throws std::overflow_error where a coefficient leaves an int64.
    void add(const Term& term, int64_t coefficient);
    std::map<Term, int64_t> terms_;
};

// Whether such a sum was found.
bool impossibleTogether(const std::vector<Poly>& known);

}  // namespace bronze::check
