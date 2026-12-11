#include "watermark.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <numeric>
#include <stdexcept>

#include <zlib.h>

#include "reed_solomon.h"

namespace lodge {
    namespace wm {

        namespace {

            constexpr uint64_t GOLDEN = 0x9e3779b97f4a7c15ULL;
            constexpr int BLOCK = 255;
            constexpr int LOCK_FRAMES = 32;      // frames used per frame-phase lock attempt
            constexpr int MAX_PENDING = 128;     // frames buffered while looking for the lock
            constexpr double LOCK_RATIO = 1.2;   // phase-energy peak / mean(other phases) needed to lock
            constexpr double SYNC_THRESHOLD = 2.5;
            constexpr int MAX_CANDIDATES = 8;

            inline uint64_t finalize(uint64_t z) {
                z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
                z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
                return z ^ (z >> 31);
            }

            // seed of the splitmix64 stream whose outputs are the per-cell pattern words for a frame phase
            inline uint64_t phase_seed(uint64_t key, int phase) {
                return finalize(key ^ (static_cast<uint64_t>(phase + 1) * 0xD6E8FEB86659FD93ULL));
            }

            inline uint64_t sync_word() {
                static const uint64_t w = finalize(0x53594e43ULL + GOLDEN);
                return w;
            }

            // [64,16] random linear code for the header: codeword(v) = XOR of rows selected by the bits of v
            const std::array<uint64_t, 16> &header_rows() {
                static const std::array<uint64_t, 16> rows = [] {
                    std::array<uint64_t, 16> r{};
                    for (size_t i = 0; i < r.size(); ++i) r[i] = finalize(0x48445244ULL + (i + 1) * GOLDEN);
                    return r;
                }();
                return rows;
            }

            inline uint64_t header_word(uint16_t v) {
                uint64_t w = 0;
                for (int i = 0; i < 16; ++i)
                    if (v >> i & 1) w ^= header_rows()[i];
                return w;
            }

            const std::vector<uint64_t> &header_table() {
                static const std::vector<uint64_t> t = [] {
                    std::vector<uint64_t> v(65536);
                    for (uint32_t i = 0; i < 65536; ++i) v[i] = header_word(static_cast<uint16_t>(i));
                    return v;
                }();
                return t;
            }

            // sum_j soft[j] * (bit j of w ? +1 : -1)
            inline float correlate_word(const float *soft, uint64_t w, float total) {
                float s = 0;
                while (w) {
                    s += soft[__builtin_ctzll(w)];
                    w &= w - 1;
                }
                return 2 * s - total;
            }

            const float (*sign_table())[8] {
                static const auto t = [] {
                    static float tab[256][8];
                    for (int v = 0; v < 256; ++v)
                        for (int k = 0; k < 8; ++k) tab[v][k] = (v >> k & 1) ? 1.0f : -1.0f;
                    return tab;
                }();
                return t;
            }

            inline void put_be32(std::vector<uint8_t> &v, uint32_t x) {
                for (int s = 24; s >= 0; s -= 8) v.push_back(static_cast<uint8_t>(x >> s));
            }

            inline uint32_t get_be32(const uint8_t *p) {
                return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
            }

            // stream bit k <-> word bit k; bytes are written MSB first
            inline uint64_t word_from_bytes(const uint8_t *b) {
                uint64_t w = 0;
                for (int k = 0; k < 64; ++k)
                    if (b[k / 8] >> (7 - k % 8) & 1) w |= 1ULL << k;
                return w;
            }

            bool inflate_all(const uint8_t *data, size_t n, std::vector<uint8_t> &out) {
                z_stream zs{};
                if (inflateInit(&zs) != Z_OK) return false;
                zs.next_in = const_cast<Bytef *>(data);
                zs.avail_in = static_cast<uInt>(n);
                out.clear();
                std::vector<uint8_t> chunk(1 << 16);
                int rc;
                do {
                    zs.next_out = chunk.data();
                    zs.avail_out = static_cast<uInt>(chunk.size());
                    rc = inflate(&zs, Z_NO_FLUSH);
                    if (rc != Z_OK && rc != Z_STREAM_END) {
                        inflateEnd(&zs);
                        return false;
                    }
                    out.insert(out.end(), chunk.begin(), chunk.end() - zs.avail_out);
                    if (out.size() > (64u << 20)) {
                        inflateEnd(&zs);
                        return false;
                    }
                } while (rc != Z_STREAM_END && (zs.avail_in > 0 || zs.avail_out == 0));
                inflateEnd(&zs);
                return rc == Z_STREAM_END;
            }
        }

        // ============================================================ framing
        namespace detail {

            std::vector<std::vector<int>> block_layout(size_t n, bool interleave) {
                std::vector<size_t> lens(n / BLOCK, BLOCK);
                if (n % BLOCK) lens.push_back(n % BLOCK);
                std::vector<std::vector<int>> pos(lens.size());
                if (!interleave) {
                    int off = 0;
                    for (size_t b = 0; b < lens.size(); ++b)
                        for (size_t i = 0; i < lens[b]; ++i) pos[b].push_back(off++);
                    return pos;
                }
                int p = 0;
                for (int i = 0; i < BLOCK; ++i)
                    for (size_t b = 0; b < lens.size(); ++b)
                        if (static_cast<size_t>(i) < lens[b]) pos[b].push_back(p++);
                return pos;
            }

            std::vector<uint8_t> frame_payload(const std::vector<uint8_t> &payload, bool interleave) {
                uLongf bound = compressBound(static_cast<uLong>(payload.size()));
                std::vector<uint8_t> body(bound);
                if (compress2(body.data(), &bound, payload.data(), static_cast<uLong>(payload.size()), 9) != Z_OK)
                    throw std::runtime_error("zlib compression failed");
                body.resize(bound);

                std::vector<uint8_t> raw{'L', 'G'};
                put_be32(raw, static_cast<uint32_t>(body.size()));
                put_be32(raw, static_cast<uint32_t>(crc32(0, body.data(), static_cast<uInt>(body.size()))));
                raw.insert(raw.end(), body.begin(), body.end());

                const size_t k = BLOCK - RS_PARITY;
                std::vector<std::vector<uint8_t>> blocks;
                size_t n = 0;
                for (size_t i = 0; i < raw.size(); i += k) {
                    std::vector<uint8_t> chunk(raw.begin() + i, raw.begin() + std::min(raw.size(), i + k));
                    blocks.push_back(rs::encode(chunk, RS_PARITY));
                    n += blocks.back().size();
                }
                if (n > MAX_STREAM_BYTES)
                    throw std::invalid_argument("payload too large for the robust watermark (" +
                                                std::to_string(n) + " coded bytes, max " +
                                                std::to_string(MAX_STREAM_BYTES) + ")");
                std::vector<uint8_t> stream(n);
                auto layout = block_layout(n, interleave);
                for (size_t b = 0; b < blocks.size(); ++b)
                    for (size_t j = 0; j < blocks[b].size(); ++j) stream[layout[b][j]] = blocks[b][j];
                return stream;
            }

            std::vector<uint64_t> build_cycle(const std::vector<uint8_t> &payload, bool interleave, size_t *stream_len) {
                std::vector<uint8_t> stream = frame_payload(payload, interleave);
                const size_t n = stream.size(), K = (n + 7) / 8;
                if (stream_len) *stream_len = n;
                std::vector<uint64_t> cycle;
                cycle.push_back(sync_word());
                cycle.push_back(header_word(static_cast<uint16_t>(n | (interleave ? 0x8000u : 0u))));
                stream.resize(K * 8, 0);
                for (size_t i = 0; i < K; ++i) cycle.push_back(word_from_bytes(&stream[i * 8]));
                return cycle;
            }

            std::array<float, SEGMENT_BITS> header_bits(uint16_t value) {
                std::array<float, SEGMENT_BITS> b{};
                uint64_t w = header_word(value);
                for (int j = 0; j < 64; ++j) b[j] = (w >> j & 1) ? 1.0f : -1.0f;
                return b;
            }

            uint16_t header_ml(const float *soft) {
                const auto &tab = header_table();
                float total = 0;
                for (int j = 0; j < 64; ++j) total += soft[j];
                float best = -1e30f;
                uint32_t arg = 0;
                for (uint32_t v = 0; v < 65536; ++v) {
                    float s = correlate_word(soft, tab[v], total);
                    if (s > best) {
                        best = s;
                        arg = v;
                    }
                }
                return static_cast<uint16_t>(arg);
            }

            namespace {
                typedef std::array<float, SEGMENT_BITS> seg_t;

                bool try_candidate(size_t p0, const std::vector<seg_t> &soft, decode_result &res) {
                    const size_t S = soft.size();
                    uint16_t hv = header_ml(soft[p0 + 1].data());
                    for (int it = 0; it < 2; ++it) {
                        size_t n = hv & 0x7fff;
                        if (n <= static_cast<size_t>(RS_PARITY)) {
                            res.reason = "implausible stream length";
                            return false;
                        }
                        size_t Lc = (n + 7) / 8 + 2;
                        seg_t hs{};
                        for (size_t q = (p0 + 1) % Lc; q < S; q += Lc)
                            for (int j = 0; j < 64; ++j) hs[j] += soft[q][j];
                        uint16_t hv2 = header_ml(hs.data());
                        if (hv2 == hv) break;
                        hv = hv2;
                    }
                    const size_t n = hv & 0x7fff;
                    const bool il = (hv >> 15) != 0;
                    if (n <= static_cast<size_t>(RS_PARITY)) {
                        res.reason = "implausible stream length";
                        return false;
                    }
                    const size_t K = (n + 7) / 8, Lc = K + 2;

                    std::vector<seg_t> acc(Lc);
                    for (auto &a : acc) a.fill(0);
                    std::vector<int> cnt(Lc, 0);
                    for (size_t s = 0; s < S; ++s) {
                        size_t slot = (s + Lc - p0 % Lc) % Lc;
                        for (int j = 0; j < 64; ++j) acc[slot][j] += soft[s][j];
                        ++cnt[slot];
                    }
                    res.min_copies = *std::min_element(cnt.begin() + 2, cnt.end());
                    if (res.min_copies == 0) {
                        res.reason = "missing segments (clip shorter than one cycle)";
                        return false;
                    }

                    std::vector<uint8_t> stream(n);
                    std::vector<float> rel(n);
                    for (size_t i = 0; i < n; ++i) {
                        const seg_t &a = acc[2 + i / 8];
                        uint8_t byte = 0;
                        float r = 0;
                        for (int b = 0; b < 8; ++b) {
                            float v = a[(i % 8) * 8 + b];
                            byte = static_cast<uint8_t>(byte << 1 | (v > 0 ? 1 : 0));
                            r += std::fabs(v);
                        }
                        stream[i] = byte;
                        rel[i] = r / 8;
                    }
                    std::vector<float> sorted(rel);
                    std::nth_element(sorted.begin(), sorted.begin() + n / 2, sorted.end());
                    const float thr = 0.4f * sorted[n / 2];

                    std::vector<uint8_t> msg;
                    for (const auto &idx : block_layout(n, il)) {
                        std::vector<uint8_t> blk(idx.size()), out;
                        for (size_t j = 0; j < idx.size(); ++j) blk[j] = stream[idx[j]];
                        int fixed = 0;
                        if (!rs::decode(blk, RS_PARITY, {}, out, &fixed)) {
                            // second chance: treat the least reliable bytes as erasures
                            std::vector<int> order(idx.size());
                            std::iota(order.begin(), order.end(), 0);
                            std::sort(order.begin(), order.end(), [&](int a, int b) { return rel[idx[a]] < rel[idx[b]]; });
                            std::vector<int> er;
                            for (int j : order) {
                                if (er.size() >= static_cast<size_t>(RS_PARITY) || rel[idx[j]] >= thr) break;
                                er.push_back(j);
                            }
                            std::sort(er.begin(), er.end());
                            if (!rs::decode(blk, RS_PARITY, er, out, &fixed)) {
                                res.reason = "Reed-Solomon could not correct a block";
                                return false;
                            }
                            res.rs_erased += static_cast<int>(er.size());
                        }
                        res.rs_corrected += fixed;
                        msg.insert(msg.end(), out.begin(), out.end());
                    }

                    if (msg.size() < 10 || msg[0] != 'L' || msg[1] != 'G') {
                        res.reason = "bad payload magic";
                        return false;
                    }
                    const uint32_t len = get_be32(&msg[2]), crc = get_be32(&msg[6]);
                    if (msg.size() < 10 + static_cast<size_t>(len) ||
                        crc32(0, &msg[10], len) != crc) {
                        res.reason = "payload CRC mismatch";
                        return false;
                    }
                    if (!inflate_all(&msg[10], len, res.payload)) {
                        res.reason = "payload decompression failed";
                        return false;
                    }
                    res.ok = true;
                    return true;
                }
            }

            decode_result decode_soft(const std::vector<std::array<float, SEGMENT_BITS>> &soft_in) {
                decode_result res;
                const size_t S = soft_in.size();
                if (S < 3) {
                    res.reason = "clip too short";
                    return res;
                }
                // per-segment strength, sync correlation (normalised per segment)
                std::vector<float> rms(S);
                std::vector<float> ps(S);
                const uint64_t sw = sync_word();
                for (size_t s = 0; s < S; ++s) {
                    float e = 0, tot = 0;
                    for (int j = 0; j < 64; ++j) {
                        e += soft_in[s][j] * soft_in[s][j];
                        tot += soft_in[s][j];
                    }
                    rms[s] = std::sqrt(e / 64) + 1e-9f;
                    ps[s] = correlate_word(soft_in[s].data(), sw, tot) / rms[s] / 8.0f;
                }
                res.best_sync = *std::max_element(ps.begin(), ps.end());

                std::vector<size_t> order(S);
                std::iota(order.begin(), order.end(), 0);
                std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return ps[a] > ps[b]; });
                std::vector<size_t> picks;
                for (size_t i : order) {
                    if (ps[i] < SYNC_THRESHOLD || picks.size() >= static_cast<size_t>(MAX_CANDIDATES)) break;
                    if (i + 1 >= S) continue;
                    bool near = false;
                    for (size_t p : picks) near |= (i > p ? i - p : p - i) <= 1;
                    if (!near) picks.push_back(i);
                }
                res.candidates = static_cast<int>(picks.size());
                if (picks.empty()) {
                    res.reason = "no sync found (best correlation " + std::to_string(res.best_sync).substr(0, 4) + ")";
                    return res;
                }

                // one global scale, so reliable segments keep more weight than noisy ones
                std::vector<float> r2(rms);
                std::nth_element(r2.begin(), r2.begin() + S / 2, r2.end());
                const float scale = r2[S / 2];
                std::vector<seg_t> soft(S);
                for (size_t s = 0; s < S; ++s)
                    for (int j = 0; j < 64; ++j) soft[s][j] = soft_in[s][j] / scale;

                std::string last = "no candidate decoded";
                for (size_t p0 : picks) {
                    decode_result attempt;
                    if (try_candidate(p0, soft, attempt)) {
                        attempt.best_sync = res.best_sync;
                        attempt.candidates = res.candidates;
                        return attempt;
                    }
                    last = attempt.reason;
                    res.min_copies = attempt.min_copies;
                }
                res.reason = "all " + std::to_string(picks.size()) + " sync candidates failed: " + last;
                return res;
            }
        }

        namespace {
            void check_params(const params &p) {
                if (p.cell < 1 || p.cell > 32) throw std::invalid_argument("watermark cell size must be between 1 and 32");
                if (!std::isfinite(p.strength) || p.strength <= 0.0f)
                    throw std::invalid_argument("watermark strength must be a finite number greater than 0");
            }
        }

        // ============================================================ embedder
        embedder::embedder(const std::vector<uint8_t> &payload, params prm) : p(prm) {
            check_params(p);
            cycle = detail::build_cycle(payload, p.interleave, &stream_len);
        }

        void embedder::embed_frame(uint8_t *luma, int stride, int w, int h) {
            const int c = p.cell, cols = w / c, rows = h / c;
            if (cols < 8 || rows < 8) throw std::invalid_argument("frame too small for the robust watermark");
            const int64_t t = frame_no++;
            const int phase = static_cast<int>(t % SEGMENT_FRAMES);
            const uint64_t S = cycle[static_cast<size_t>(t / SEGMENT_FRAMES) % cycle.size()];

            // per-cell field: sum_j s_j * pattern_j = 64 - 2*popcount(h ^ S), scaled to the requested RMS
            std::vector<float> field(static_cast<size_t>(cols) * rows);
            uint64_t state = phase_seed(p.key, phase);
            const float k = p.strength / 8.0f;
            for (size_t i = 0; i < field.size(); ++i) {
                state += GOLDEN;
                field[i] = static_cast<float>(64 - 2 * __builtin_popcountll(finalize(state) ^ S)) * k;
            }

            // texture weight: local standard deviation over a 16x16 window (integral images)
            const size_t W1 = static_cast<size_t>(w) + 1;
            sum.assign(W1 * (h + 1), 0);
            sum2.assign(W1 * (h + 1), 0);
            for (int y = 0; y < h; ++y) {
                uint64_t rs = 0, rs2 = 0;
                const uint8_t *row = luma + static_cast<size_t>(y) * stride;
                for (int x = 0; x < w; ++x) {
                    rs += row[x];
                    rs2 += static_cast<uint64_t>(row[x]) * row[x];
                    sum[(y + 1) * W1 + x + 1] = sum[y * W1 + x + 1] + rs;
                    sum2[(y + 1) * W1 + x + 1] = sum2[y * W1 + x + 1] + rs2;
                }
            }
            weight.resize(static_cast<size_t>(w) * h);
            double total_sd = 0;
            for (int y = 0; y < h; ++y) {
                const int y0 = std::max(0, y - 8), y1 = std::min(h, y + 8);
                for (int x = 0; x < w; ++x) {
                    const int x0 = std::max(0, x - 8), x1 = std::min(w, x + 8);
                    const double cnt = static_cast<double>(x1 - x0) * (y1 - y0);
                    const double s = static_cast<double>(sum[y1 * W1 + x1] + sum[y0 * W1 + x0] - sum[y0 * W1 + x1] - sum[y1 * W1 + x0]);
                    const double s2 = static_cast<double>(sum2[y1 * W1 + x1] + sum2[y0 * W1 + x0] - sum2[y0 * W1 + x1] - sum2[y1 * W1 + x0]);
                    const double m = s / cnt, var = s2 / cnt - m * m;
                    const float sd = static_cast<float>(std::sqrt(std::max(var, 0.0)));
                    weight[static_cast<size_t>(y) * w + x] = sd;
                    total_sd += sd;
                }
            }
            const float mean_sd = static_cast<float>(total_sd / (static_cast<double>(w) * h)) + 1e-6f;
            double total_w = 0;
            for (auto &v : weight) {
                v = std::min(2.5f, std::max(0.25f, v / mean_sd));
                total_w += v;
            }
            const float norm = static_cast<float>(total_w / (static_cast<double>(w) * h));

            for (int y = 0; y < rows * c; ++y) {
                uint8_t *row = luma + static_cast<size_t>(y) * stride;
                const float *frow = &field[static_cast<size_t>(y / c) * cols];
                const float *wrow = &weight[static_cast<size_t>(y) * w];
                for (int x = 0; x < cols * c; ++x) {
                    const float v = static_cast<float>(row[x]) + frow[x / c] * wrow[x] / norm;
                    row[x] = static_cast<uint8_t>(std::min(255.0f, std::max(0.0f, std::nearbyint(v))));
                }
            }
        }

        // ============================================================ decoder
        decoder::decoder(params prm) : p(prm) {
            check_params(p);
        }

        void decoder::lowres_hp(const uint8_t *luma, int stride, std::vector<float> &out) {
            const int c = p.cell;
            std::vector<float> lr(static_cast<size_t>(cols) * rows);
            const float inv = 1.0f / static_cast<float>(c * c);
            for (int cy = 0; cy < rows; ++cy)
                for (int cx = 0; cx < cols; ++cx) {
                    unsigned s = 0;
                    for (int dy = 0; dy < c; ++dy) {
                        const uint8_t *row = luma + static_cast<size_t>(cy * c + dy) * stride + cx * c;
                        for (int dx = 0; dx < c; ++dx) s += row[dx];
                    }
                    lr[static_cast<size_t>(cy) * cols + cx] = static_cast<float>(s) * inv;
                }
            // subtract a 7x7-cell local mean: removes picture content, leaves the (zero-mean) pattern
            const size_t C1 = static_cast<size_t>(cols) + 1;
            std::vector<double> I(C1 * (rows + 1), 0.0);
            for (int y = 0; y < rows; ++y) {
                double rs = 0;
                for (int x = 0; x < cols; ++x) {
                    rs += lr[static_cast<size_t>(y) * cols + x];
                    I[(y + 1) * C1 + x + 1] = I[y * C1 + x + 1] + rs;
                }
            }
            out.resize(lr.size());
            for (int y = 0; y < rows; ++y) {
                const int y0 = std::max(0, y - 3), y1 = std::min(rows, y + 4);
                for (int x = 0; x < cols; ++x) {
                    const int x0 = std::max(0, x - 3), x1 = std::min(cols, x + 4);
                    const double s = I[y1 * C1 + x1] + I[y0 * C1 + x0] - I[y0 * C1 + x1] - I[y1 * C1 + x0];
                    out[static_cast<size_t>(y) * cols + x] =
                            lr[static_cast<size_t>(y) * cols + x] - static_cast<float>(s / ((x1 - x0) * (y1 - y0)));
                }
            }
        }

        void decoder::correlate(const std::vector<float> &hp, int phase, std::array<float, SEGMENT_BITS> &z) const {
            const auto *tab = sign_table();
            z.fill(0);
            float *zp = z.data();
            uint64_t state = phase_seed(p.key, phase);
            for (size_t i = 0; i < hp.size(); ++i) {
                state += GOLDEN;
                const uint64_t h = finalize(state);
                const float v = hp[i];
                for (int b = 0; b < 8; ++b) {
                    const float *sg = tab[(h >> (8 * b)) & 0xff];
                    for (int k = 0; k < 8; ++k) zp[8 * b + k] += v * sg[k];
                }
            }
        }

        void decoder::add_frame(const uint8_t *luma, int stride, int w, int h) {
            if (frame_no == 0) {
                width = w;
                height = h;
                cols = w / p.cell;
                rows = h / p.cell;
                if (cols < 8 || rows < 8) throw std::invalid_argument("frame too small for the robust watermark");
            } else if (w != width || h != height) {
                throw std::invalid_argument("frame size changed during decoding");
            }
            std::vector<float> hp;
            lowres_hp(luma, stride, hp);
            const int64_t t = frame_no++;
            if (is_locked) {
                consume(hp, t);
                return;
            }
            pending.push_back(std::move(hp));
            if (pending.size() > static_cast<size_t>(MAX_PENDING)) pending.erase(pending.begin());
            // the lock search is the expensive part: try early, then back off so unmarked video costs little
            if (frame_no == 32 || frame_no == 64 || frame_no == 128 || (frame_no > 128 && frame_no % 256 == 0))
                try_lock();
        }

        void decoder::try_lock() {
            const int64_t first_t = frame_no - static_cast<int64_t>(pending.size());
            const size_t use = std::min<size_t>(pending.size(), LOCK_FRAMES);
            if (use < static_cast<size_t>(LOCK_FRAMES)) return;
            // energy of each frame against each of the 16 phases; the true phase alignment maximises the total
            std::vector<std::array<double, SEGMENT_FRAMES>> E(use);
            std::array<float, SEGMENT_BITS> z;
            for (size_t i = 0; i < use; ++i) {
                const auto &hp = pending[pending.size() - use + i];
                for (int ph = 0; ph < SEGMENT_FRAMES; ++ph) {
                    correlate(hp, ph, z);
                    double e = 0;
                    for (float v : z) e += static_cast<double>(v) * v;
                    E[i][ph] = e;
                }
            }
            std::array<double, SEGMENT_FRAMES> score{};
            for (int o = 0; o < SEGMENT_FRAMES; ++o)
                for (size_t i = 0; i < use; ++i) {
                    const int64_t t = first_t + static_cast<int64_t>(pending.size() - use + i);
                    score[o] += E[i][((t - o) % SEGMENT_FRAMES + SEGMENT_FRAMES) % SEGMENT_FRAMES];
                }
            int best = static_cast<int>(std::max_element(score.begin(), score.end()) - score.begin());
            double others = 0;
            for (int o = 0; o < SEGMENT_FRAMES; ++o)
                if (o != best) others += score[o];
            others /= (SEGMENT_FRAMES - 1);
            ratio = score[best] / std::max(others, 1e-9);
            if (ratio < LOCK_RATIO) return;

            is_locked = true;
            offset = best;
            for (size_t i = 0; i < pending.size(); ++i) consume(pending[i], first_t + static_cast<int64_t>(i));
            pending.clear();
            pending.shrink_to_fit();
        }

        void decoder::consume(const std::vector<float> &hp, int64_t t) {
            const int phase = static_cast<int>(((t - offset) % SEGMENT_FRAMES + SEGMENT_FRAMES) % SEGMENT_FRAMES);
            if (frame_z.empty() && phase != 0) return;  // wait for the first full segment boundary
            std::array<float, SEGMENT_BITS> z;
            correlate(hp, phase, z);
            frame_z.push_back(z);
            if (frame_z.size() == SEGMENT_FRAMES) close_segment();
        }

        // Reliability-weighted combination of one segment's 16 frame correlations (likelihood-ratio style):
        // frames that kept the pattern (high signal, low residual noise) count for more.
        void decoder::close_segment() {
            std::array<float, SEGMENT_BITS> s1{}, s2{};
            for (const auto &z : frame_z)
                for (int j = 0; j < 64; ++j) s1[j] += z[j];
            std::array<float, SEGMENT_BITS> bh;
            for (int j = 0; j < 64; ++j) bh[j] = s1[j] < 0 ? -1.0f : 1.0f;
            double abs_sum = 0;
            for (const auto &z : frame_z) {
                double a = 0;
                for (int j = 0; j < 64; ++j) a += z[j] * bh[j];
                a /= 64;
                double m1 = 0, m2 = 0;
                for (int j = 0; j < 64; ++j) {
                    const double r = z[j] - a * bh[j];
                    m1 += r;
                    m2 += r * r;
                }
                m1 /= 64;
                m2 /= 64;
                const double var = m2 - m1 * m1 + 1e-6;
                const float w = static_cast<float>(std::max(a, 0.0) / var);
                for (int j = 0; j < 64; ++j) s2[j] += w * z[j];
            }
            for (float v : s2) abs_sum += std::fabs(v);
            soft.push_back(abs_sum > 0 ? s2 : s1);
            frame_z.clear();
        }

        decode_result decoder::finish() {
            decode_result r;
            if (!is_locked) {
                r.reason = "no watermark detected (frame-phase lock ratio " + std::to_string(ratio).substr(0, 4) + ")";
            } else {
                r = detail::decode_soft(soft);
            }
            r.frames = static_cast<int>(frame_no);
            r.frame_offset = offset;
            r.lock_ratio = ratio;
            return r;
        }
    }
}
