#include "check/integer_facts.h"

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace bronze::check {

namespace {

int64_t checkedAdd(int64_t a, int64_t b) {
    if ((b > 0 && a > INT64_MAX - b) || (b < 0 && a < INT64_MIN - b)) throw std::overflow_error("coefficient");
    return a + b;
}

int64_t checkedMul(int64_t a, int64_t b) {
    if (a > INT32_MAX || a < -INT32_MAX || b > INT32_MAX || b < -INT32_MAX) throw std::overflow_error("coefficient");
    return a * b;
}

}  // namespace

void Poly::add(const Term& term, int64_t coefficient) {
    if (coefficient == 0) return;
    const auto [at, fresh] = terms_.try_emplace(term, coefficient);
    if (fresh) return;
    at->second = checkedAdd(at->second, coefficient);
    if (at->second == 0) terms_.erase(at);
}

Poly& Poly::operator+=(const Poly& o) {
    if (this == &o) return *this = o * Poly(2);
    for (const auto& [term, c] : o.terms_) add(term, c);
    return *this;
}

Poly& Poly::operator-=(const Poly& o) {
    if (this == &o) return *this = Poly();
    for (const auto& [term, c] : o.terms_) add(term, -c);
    return *this;
}

Poly operator*(const Poly& a, const Poly& b) {
    Poly out;
    for (const auto& [ta, ca] : a.terms_) {
        for (const auto& [tb, cb] : b.terms_) {
            Poly::Term term(ta.size() + tb.size());
            std::merge(ta.begin(), ta.end(), tb.begin(), tb.end(), term.begin());
            out.add(term, checkedMul(ca, cb));
        }
    }
    return out;
}

std::optional<int64_t> Poly::constant() const {
    if (terms_.empty()) return 0;
    if (terms_.size() == 1 && terms_.begin()->first.empty()) return terms_.begin()->second;
    return std::nullopt;
}

size_t Poly::degree() const {
    size_t most = 0;
    for (const auto& [term, c] : terms_) most = std::max(most, term.size());
    return most;
}

Poly Poly::with(uint32_t id, const Poly& value) const {
    Poly out;
    for (const auto& [term, c] : terms_) {
        Term rest;
        size_t times = 0;
        for (const uint32_t v : term) {
            if (v == id) ++times;
            else rest.push_back(v);
        }
        Poly part;
        part.add(rest, c);
        while (times-- > 0) part = part * value;
        out += part;
    }
    return out;
}

std::string Poly::text() const {
    std::string s;
    for (const auto& [term, c] : terms_) {
        s += c < 0 ? " - " : " + ";
        if (term.empty() || (c != 1 && c != -1)) s += std::to_string(c < 0 ? -c : c);
        for (const uint32_t v : term) s += v == 0 ? "B" : "x" + std::to_string(v);
    }
    return s.empty() ? "0" : s;
}

bool impossibleTogether(const std::vector<Poly>& known) {
    for (const Poly& k : known) {
        if (const auto c = k.constant(); c && *c < 0) return true;
    }
    // One row for each term: the sum of (coefficient in known[j]) * x[j] is 0,
    // and in the row of the constants -1, where x >= 0 and known[last] is 1.
    // The simplex method, in a tableau of doubles.
    std::map<Poly::Term, size_t> rows;
    const auto rowOf = [&](const Poly::Term& t) { return rows.try_emplace(t, rows.size()).first->second; };
    for (const Poly& k : known) {
        for (const auto& [t, c] : k.terms()) rowOf(t);
    }
    rowOf({});
    const size_t m = rows.size(), n = known.size() + 1;
    std::vector<std::vector<double>> a(m + 1, std::vector<double>(n + 1, 0.0));
    a[rows[{}]][n] = -1.0;
    for (size_t j = 0; j < known.size(); ++j) {
        for (const auto& [t, c] : known[j].terms()) a[rows[t]][j] = static_cast<double>(c);
    }
    a[rows[{}]][n - 1] = 1.0;
    for (size_t i = 0; i < m; ++i) {
        if (a[i][n] < 0) {
            for (double& x : a[i]) x = -x;
        }
        for (size_t j = 0; j <= n; ++j) a[m][j] += a[i][j];
    }
    constexpr double kNone = 1e-9;
    std::vector<size_t> basis(m, SIZE_MAX);
    const auto pivot = [&](size_t out, size_t in) {
        basis[out] = in;
        const double p = a[out][in];
        for (double& x : a[out]) x /= p;
        for (size_t i = 0; i <= m; ++i) {
            const double by = a[i][in];
            if (i == out || by == 0.0) continue;
            for (size_t j = 0; j <= n; ++j) a[i][j] -= by * a[out][j];
        }
    };
    // First that there is a sum, then the one of least weight, which is the
    // argument a person would give, with multipliers that are simple.
    for (const bool least : {false, true}) {
        if (least) {
            if (a[m][n] > kNone) return false;
            std::vector<double> cost(n + 1, 0.0);
            // A term weighs more the more it multiplies, or a small part of a
            // large one would be the lightest.
            for (size_t j = 0; j < known.size(); ++j) {
                for (const auto& [t, c] : known[j].terms()) {
                    cost[j] -= std::fabs(static_cast<double>(c)) * std::pow(3.0, static_cast<double>(t.size()));
                }
            }
            for (size_t i = 0; i < m; ++i) {
                if (basis[i] == SIZE_MAX || cost[basis[i]] == 0.0) continue;
                const double by = cost[basis[i]];
                for (size_t j = 0; j <= n; ++j) cost[j] -= by * a[i][j];
            }
            a[m] = std::move(cost);
        }
        for (size_t step = 0; step < 20 * (m + n) && (least || a[m][n] > kNone); ++step) {
            // After long enough the first column, which cannot cycle.
            size_t in = n;
            for (size_t j = 0; j < n; ++j) {
                if (a[m][j] <= kNone) continue;
                if (in == n || (step < 4 * (m + n) && a[m][j] > a[m][in])) in = j;
            }
            if (in == n) {
                if (least) break;
                return false;
            }
            size_t out = m;
            for (size_t i = 0; i < m; ++i) {
                // A row no sum has filled stays at nothing.
                if (least && basis[i] == SIZE_MAX && std::fabs(a[i][in]) > kNone) {
                    out = i;
                    break;
                }
                if (a[i][in] <= kNone) continue;
                if (out == m) {
                    out = i;
                    continue;
                }
                const double d = a[i][n] / a[i][in] - a[out][n] / a[out][in];
                if (d < -kNone || (d <= kNone && basis[i] < basis[out])) out = i;
            }
            if (out == m) return false;
            pivot(out, in);
        }
    }
    // The same with whole multipliers, checked exactly: the smallest is a small
    // whole number then, and so are the others.
    constexpr double kDust = 1e-10;
    const auto used = [&](size_t i) { return basis[i] != SIZE_MAX && basis[i] + 1 != n && a[i][n] > kDust; };
    double smallest = 1.0;
    for (size_t i = 0; i < m; ++i) {
        if (used(i)) smallest = std::min(smallest, a[i][n]);
    }
    for (int k = 1; k <= 64; ++k) {
        const double by = k / smallest;
        bool fits = true;
        for (size_t i = 0; i < m && fits; ++i) {
            const double x = a[i][n] * by;
            fits = !used(i) || (std::fabs(x - std::round(x)) < 1e-3 && x < 1e9);
        }
        if (!fits) continue;
        Poly sum;
        for (size_t i = 0; i < m; ++i) {
            if (used(i)) sum += known[basis[i]] * Poly(static_cast<int64_t>(std::round(a[i][n] * by)));
        }
        // Nothing but a negative number may be left of it.
        if (const auto left = sum.constant(); left && *left < 0) return true;
    }
    return false;
}

}  // namespace bronze::check
