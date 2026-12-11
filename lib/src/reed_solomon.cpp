#include "reed_solomon.h"

#include <algorithm>
#include <array>
#include <stdexcept>

namespace lodge {
    namespace rs {

        namespace {

            typedef std::vector<uint8_t> poly; // coefficients, highest degree first

            struct tables {
                std::array<uint8_t, 512> exp{};
                std::array<int, 256> log{};

                tables() {
                    int x = 1;
                    for (int i = 0; i < 255; ++i) {
                        exp[i] = static_cast<uint8_t>(x);
                        log[x] = i;
                        x <<= 1;
                        if (x & 0x100) x ^= 0x11d;
                    }
                    for (int i = 255; i < 512; ++i) exp[i] = exp[i - 255];
                }
            };

            const tables &T() {
                static const tables t;
                return t;
            }

            inline uint8_t mul(uint8_t a, uint8_t b) {
                if (!a || !b) return 0;
                return T().exp[T().log[a] + T().log[b]];
            }

            inline uint8_t div(uint8_t a, uint8_t b) { // b != 0
                if (!a) return 0;
                return T().exp[T().log[a] + 255 - T().log[b]];
            }

            inline uint8_t inverse(uint8_t a) { return T().exp[255 - T().log[a]]; }

            // alpha^p for any (possibly negative) integer p
            inline uint8_t alpha_pow(int p) {
                p %= 255;
                if (p < 0) p += 255;
                return T().exp[p];
            }

            poly poly_scale(const poly &p, uint8_t x) {
                poly r(p.size());
                for (size_t i = 0; i < p.size(); ++i) r[i] = mul(p[i], x);
                return r;
            }

            poly poly_add(const poly &p, const poly &q) {
                poly r(std::max(p.size(), q.size()), 0);
                for (size_t i = 0; i < p.size(); ++i) r[i + r.size() - p.size()] = p[i];
                for (size_t i = 0; i < q.size(); ++i) r[i + r.size() - q.size()] ^= q[i];
                return r;
            }

            poly poly_mul(const poly &p, const poly &q) {
                poly r(p.size() + q.size() - 1, 0);
                for (size_t j = 0; j < q.size(); ++j)
                    for (size_t i = 0; i < p.size(); ++i) r[i + j] ^= mul(p[i], q[j]);
                return r;
            }

            uint8_t poly_eval(const poly &p, uint8_t x) {
                uint8_t y = p[0];
                for (size_t i = 1; i < p.size(); ++i) y = mul(y, x) ^ p[i];
                return y;
            }

            // remainder of dividend / divisor (divisor monic, highest degree first)
            poly poly_rem(poly dividend, const poly &divisor) {
                if (dividend.size() < divisor.size()) {
                    poly r(divisor.size() - 1 - (dividend.size() - 1), 0); // pad: remainder keeps its length
                    r.insert(r.end(), dividend.begin(), dividend.end());
                    return r;
                }
                for (size_t i = 0; i + divisor.size() <= dividend.size(); ++i) {
                    uint8_t coef = dividend[i];
                    if (!coef) continue;
                    for (size_t j = 1; j < divisor.size(); ++j) dividend[i + j] ^= mul(divisor[j], coef);
                }
                size_t sep = dividend.size() - (divisor.size() - 1);
                return poly(dividend.begin() + sep, dividend.end());
            }

            poly generator(int nsym) {
                static std::array<poly, 256> cache;
                if (cache[nsym].empty()) {
                    poly g{1};
                    for (int i = 0; i < nsym; ++i) g = poly_mul(g, poly{1, alpha_pow(i)});
                    cache[nsym] = g;
                }
                return cache[nsym];
            }

            // synd[0] is a 0 pad (keeps the maths aligned with the textbook form); synd[1..nsym] are S_0..S_{nsym-1}
            poly syndromes(const poly &msg, int nsym) {
                poly s(nsym + 1, 0);
                for (int i = 0; i < nsym; ++i) s[i + 1] = poly_eval(msg, alpha_pow(i));
                return s;
            }

            poly forney_syndromes(const poly &synd, const std::vector<int> &erasures, size_t n) {
                poly f(synd.begin() + 1, synd.end());
                for (int pos : erasures) {
                    uint8_t x = alpha_pow(static_cast<int>(n) - 1 - pos);
                    for (size_t j = 0; j + 1 < f.size(); ++j) f[j] = mul(f[j], x) ^ f[j + 1];
                }
                return f;
            }

            // Berlekamp-Massey on the Forney syndromes. Returns false if too many errors.
            bool error_locator(const poly &synd, int nsym, int erase_count, poly &err_loc) {
                err_loc = poly{1};
                poly old_loc{1};
                for (int i = 0; i < nsym - erase_count; ++i) {
                    int K = i;
                    uint8_t delta = synd[K];
                    for (size_t j = 1; j < err_loc.size(); ++j)
                        delta ^= mul(err_loc[err_loc.size() - 1 - j], synd[K - j]);
                    old_loc.push_back(0);
                    if (delta != 0) {
                        if (old_loc.size() > err_loc.size()) {
                            poly new_loc = poly_scale(old_loc, delta);
                            old_loc = poly_scale(err_loc, inverse(delta));
                            err_loc = new_loc;
                        }
                        err_loc = poly_add(err_loc, poly_scale(old_loc, delta));
                    }
                }
                while (!err_loc.empty() && err_loc[0] == 0) err_loc.erase(err_loc.begin());
                int errs = static_cast<int>(err_loc.size()) - 1;
                return errs >= 0 && errs * 2 <= nsym - erase_count;
            }

            // Chien search. err_loc is highest-degree-first; returns false if root count != degree.
            bool find_errors(const poly &err_loc_rev, size_t n, std::vector<int> &pos) {
                int errs = static_cast<int>(err_loc_rev.size()) - 1;
                pos.clear();
                for (size_t i = 0; i < n; ++i)
                    if (poly_eval(err_loc_rev, alpha_pow(static_cast<int>(i))) == 0)
                        pos.push_back(static_cast<int>(n - 1 - i));
                return static_cast<int>(pos.size()) == errs;
            }

            // Forney: fix all errata positions in msg in place.
            bool correct_errata(poly &msg, const poly &synd, const std::vector<int> &err_pos) {
                std::vector<int> coef_pos;
                for (int p : err_pos) coef_pos.push_back(static_cast<int>(msg.size()) - 1 - p);

                poly err_loc{1};
                for (int c : coef_pos) err_loc = poly_mul(err_loc, poly_add(poly{1}, poly{alpha_pow(c), 0}));

                // error evaluator: (synd_rev * err_loc) mod x^(len(err_loc))
                poly synd_rev(synd.rbegin(), synd.rend());
                poly divisor(err_loc.size() + 1, 0);
                divisor[0] = 1;
                poly eval = poly_rem(poly_mul(synd_rev, err_loc), divisor);

                std::vector<uint8_t> X;
                for (int c : coef_pos) X.push_back(alpha_pow(-(255 - c)));

                poly E(msg.size(), 0);
                for (size_t i = 0; i < X.size(); ++i) {
                    uint8_t Xi_inv = inverse(X[i]);
                    uint8_t prime = 1;
                    for (size_t j = 0; j < X.size(); ++j)
                        if (j != i) prime = mul(prime, 1 ^ mul(Xi_inv, X[j]));
                    if (prime == 0) return false;
                    uint8_t y = mul(X[i], poly_eval(eval, Xi_inv)); // first consecutive root is alpha^0
                    E[err_pos[i]] = div(y, prime);
                }
                msg = poly_add(msg, E);
                return true;
            }
        }

        std::vector<uint8_t> encode(const std::vector<uint8_t> &data, int nsym) {
            if (nsym <= 0 || nsym >= 255 || data.size() + static_cast<size_t>(nsym) > 255)
                throw std::invalid_argument("Reed-Solomon block must be at most 255 bytes including parity");
            poly g = generator(nsym);
            poly buf(data.begin(), data.end());
            buf.resize(data.size() + nsym, 0);
            for (size_t i = 0; i < data.size(); ++i) {
                uint8_t coef = buf[i];
                if (!coef) continue;
                for (size_t j = 1; j < g.size(); ++j) buf[i + j] ^= mul(g[j], coef);
            }
            std::vector<uint8_t> out(data.begin(), data.end());
            out.insert(out.end(), buf.end() - nsym, buf.end());
            return out;
        }

        bool decode(const std::vector<uint8_t> &block, int nsym, const std::vector<int> &erasures,
                    std::vector<uint8_t> &out, int *corrected) {
            if (corrected) *corrected = 0;
            if (block.size() > 255 || static_cast<int>(block.size()) <= nsym) return false;
            if (static_cast<int>(erasures.size()) > nsym) return false;

            poly msg(block.begin(), block.end());
            for (int e : erasures) {
                if (e < 0 || e >= static_cast<int>(msg.size())) return false;
                msg[e] = 0;
            }

            poly synd = syndromes(msg, nsym);
            if (std::all_of(synd.begin(), synd.end(), [](uint8_t s) { return s == 0; })) {
                out.assign(msg.begin(), msg.end() - nsym);
                return true;
            }

            poly fsynd = forney_syndromes(synd, erasures, msg.size());
            poly err_loc;
            if (!error_locator(fsynd, nsym, static_cast<int>(erasures.size()), err_loc)) return false;

            poly err_loc_rev(err_loc.rbegin(), err_loc.rend());
            std::vector<int> err_pos;
            if (!find_errors(err_loc_rev, msg.size(), err_pos)) return false;

            std::vector<int> all(erasures);
            all.insert(all.end(), err_pos.begin(), err_pos.end());
            if (!correct_errata(msg, synd, all)) return false;

            poly check = syndromes(msg, nsym);
            if (!std::all_of(check.begin(), check.end(), [](uint8_t s) { return s == 0; })) return false;

            out.assign(msg.begin(), msg.end() - nsym);
            if (corrected) *corrected = static_cast<int>(all.size());
            return true;
        }
    }
}
