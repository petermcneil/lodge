#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <numeric>
#include <random>
#include <set>
#include <string>

#include "watermark.h"

using namespace lodge::wm;

namespace {

    std::vector<uint8_t> bytes_of(const std::string &s) { return std::vector<uint8_t>(s.begin(), s.end()); }

    // Words (as built for the video) back to +-1 soft vectors
    std::array<float, SEGMENT_BITS> soft_of_word(uint64_t w) {
        std::array<float, SEGMENT_BITS> s{};
        for (int j = 0; j < 64; ++j) s[j] = (w >> j & 1) ? 1.0f : -1.0f;
        return s;
    }

    // A textured synthetic "video" frame: gradients + sinusoids + moving noise, so there is real content for the
    // decoder's high-pass to remove.
    void make_frame(std::vector<uint8_t> &buf, int stride, int w, int h, int t, std::mt19937 &rng) {
        std::normal_distribution<float> noise(0.0f, 4.0f);
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                float v = 90 + 60.0f * x / w + 40.0f * y / h + 25.0f * std::sin(0.05f * (x + 2 * t)) * std::cos(0.07f * y) +
                          noise(rng);
                buf[static_cast<size_t>(y) * stride + x] = static_cast<uint8_t>(std::min(255.0f, std::max(0.0f, v)));
            }
    }
}

TEST_CASE("header code has a usable minimum distance", "[watermark]") {
    int min_weight = 64;
    for (uint32_t v = 1; v < 65536; ++v) {
        auto b = detail::header_bits(static_cast<uint16_t>(v));
        int w = static_cast<int>(std::count(b.begin(), b.end(), 1.0f));
        min_weight = std::min(min_weight, w);
    }
    INFO("minimum codeword weight = " << min_weight);
    REQUIRE(min_weight >= 14);
}

TEST_CASE("header ML decoding survives heavy noise", "[watermark]") {
    std::mt19937 rng(2024);
    std::normal_distribution<float> noise(0.0f, 1.0f);
    int wrong = 0;
    for (int trial = 0; trial < 300; ++trial) {
        uint16_t value = static_cast<uint16_t>(rng());
        auto bits = detail::header_bits(value);
        for (auto &b : bits) b += noise(rng);   // noise as strong as the signal: ~16% raw bit errors
        if (detail::header_ml(bits.data()) != value) ++wrong;
    }
    REQUIRE(wrong <= 3);
}

TEST_CASE("block layout is a permutation of the stream", "[watermark]") {
    for (size_t n : {127u, 255u, 256u, 402u, 510u, 700u, 1000u}) {
        for (bool il : {false, true}) {
            auto layout = detail::block_layout(n, il);
            std::set<int> seen;
            size_t total = 0;
            for (const auto &blk : layout) {
                REQUIRE(blk.size() <= 255);
                for (int i : blk) seen.insert(i);
                total += blk.size();
            }
            INFO("n=" << n << " interleave=" << il);
            REQUIRE(total == n);
            REQUIRE(seen.size() == n);
            REQUIRE(*seen.begin() == 0);
            REQUIRE(*seen.rbegin() == static_cast<int>(n) - 1);
        }
    }
}

TEST_CASE("interleaving spreads a burst of lost bytes over several blocks", "[watermark]") {
    auto layout = detail::block_layout(700, true);   // blocks of 255, 255 and 190 bytes
    REQUIRE(layout.size() == 3);
    auto burst_hits = [&](const std::vector<std::vector<int>> &lay, int start) {
        std::vector<int> hits(lay.size(), 0);
        for (size_t b = 0; b < lay.size(); ++b)
            for (int i : lay[b])
                if (i >= start && i < start + 30) ++hits[b];
        return *std::max_element(hits.begin(), hits.end());
    };
    // while all three blocks are interleaved a 30-byte burst costs each block at most 10 bytes; in the tail only
    // two blocks remain (the third is shorter) so at most 15
    for (int start : {0, 100, 333}) REQUIRE(burst_hits(layout, start) <= 10);
    REQUIRE(burst_hits(layout, 600) <= 15);

    // without interleaving the same burst lands entirely in one block
    auto plain = detail::block_layout(700, false);
    REQUIRE(burst_hits(plain, 100) == 30);
}

TEST_CASE("soft-decision decoding recovers the payload from noisy segments", "[watermark]") {
    std::string text = "1\n00:00:01,000 --> 00:00:03,000\nThis is working!\n\n2\n00:00:04,000 --> 00:00:06,000\nStill working.\n";
    auto payload = bytes_of(text);
    size_t n = 0;
    auto cycle = detail::build_cycle(payload, true, &n);

    std::mt19937 rng(99);
    std::normal_distribution<float> noise(0.0f, 1.0f);

    auto transmit = [&](size_t segments, float amp, float sigma) {
        std::vector<std::array<float, SEGMENT_BITS>> soft;
        for (size_t s = 0; s < segments; ++s) {
            auto v = soft_of_word(cycle[s % cycle.size()]);
            for (auto &x : v) x = amp * x + sigma * noise(rng);
            soft.push_back(v);
        }
        return soft;
    };

    SECTION("clean, one cycle") {
        auto r = detail::decode_soft(transmit(cycle.size(), 1.0f, 0.0f));
        REQUIRE(r.ok);
        REQUIRE(r.payload == payload);
    }
    SECTION("noisy, repeated cycles combine") {
        // noise as strong as the signal: ~16% raw bit errors in one copy (hopeless), ~1% after combining six
        auto r = detail::decode_soft(transmit(cycle.size() * 6 + 3, 1.0f, 1.0f));
        INFO(r.reason);
        REQUIRE(r.ok);
        REQUIRE(r.payload == payload);
        REQUIRE(r.min_copies >= 6);
    }
    SECTION("starting mid-cycle still decodes") {
        auto soft = transmit(cycle.size() * 3, 1.0f, 0.5f);
        soft.erase(soft.begin(), soft.begin() + 5);
        auto r = detail::decode_soft(soft);
        INFO(r.reason);
        REQUIRE(r.ok);
        REQUIRE(r.payload == payload);
    }
    SECTION("pure noise is rejected") {
        auto r = detail::decode_soft(transmit(cycle.size() * 3, 0.0f, 1.0f));
        REQUIRE_FALSE(r.ok);
    }
    SECTION("too short") {
        auto r = detail::decode_soft(transmit(2, 1.0f, 0.0f));
        REQUIRE_FALSE(r.ok);
    }
}

TEST_CASE("a lost burst of segments is recovered when interleaved", "[watermark]") {
    std::mt19937 rng(5);
    std::vector<uint8_t> payload(285);
    for (auto &b : payload) b = static_cast<uint8_t>(rng());   // incompressible: ~400 coded bytes, 2 RS blocks
    std::normal_distribution<float> noise(0.0f, 1.0f);

    auto run = [&](bool interleave) {
        size_t n = 0;
        auto cycle = detail::build_cycle(payload, interleave, &n);
        std::vector<std::array<float, SEGMENT_BITS>> soft;
        for (size_t s = 0; s < cycle.size(); ++s) {
            auto v = soft_of_word(cycle[s]);
            bool lost = s >= 12 && s < 20;   // 8 consecutive data segments = 64 stream bytes
            for (auto &x : v) x = (lost ? 0.0f : 1.0f) * x + 0.3f * noise(rng);
            soft.push_back(v);
        }
        soft.push_back(soft_of_word(cycle[0]));   // a trailing sync lets the decoder see the cycle end
        return detail::decode_soft(soft);
    };

    auto with = run(true);
    INFO(with.reason);
    REQUIRE(with.ok);
    REQUIRE(with.payload == payload);
    REQUIRE(with.rs_erased > 0);          // needed the erasure fallback: 32 errors/block > 24
    REQUIRE_FALSE(run(false).ok);         // 64 lost bytes land in one block: beyond even erasure decoding (48)
}

TEST_CASE("unusable parameters are rejected up front", "[watermark]") {
    auto payload = bytes_of("hi");
    for (int cell : {0, -4, 64}) {
        params p;
        p.cell = cell;
        REQUIRE_THROWS_AS(embedder(payload, p), std::invalid_argument);
        REQUIRE_THROWS_AS(decoder(p), std::invalid_argument);
    }
    for (float s : {0.0f, -1.0f, std::nanf(""), INFINITY}) {
        params p;
        p.strength = s;
        REQUIRE_THROWS_AS(embedder(payload, p), std::invalid_argument);
        REQUIRE_THROWS_AS(decoder(p), std::invalid_argument);
    }
}

TEST_CASE("embedder rejects payloads that do not fit", "[watermark]") {
    std::mt19937 rng(1);
    std::vector<uint8_t> huge(40000);
    for (auto &b : huge) b = static_cast<uint8_t>(rng());
    REQUIRE_THROWS_AS(embedder(huge), std::invalid_argument);
}

TEST_CASE("watermark round trip through synthetic frames", "[watermark][video]") {
    const int w = 640, h = 360, stride = w + 24;   // deliberately padded rows
    auto payload = bytes_of("1\n00:00:01,000 --> 00:00:03,000\nThis is working!\n");
    std::mt19937 rng(42);

    params p;
    embedder emb(payload, p);
    const size_t frames = emb.cycle_frames() * 5 / 2;   // two and a half cycles

    std::vector<uint8_t> buf(static_cast<size_t>(stride) * h);
    std::vector<std::vector<uint8_t>> marked;
    double sq = 0;
    for (size_t t = 0; t < frames; ++t) {
        make_frame(buf, stride, w, h, static_cast<int>(t), rng);
        auto clean = buf;
        emb.embed_frame(buf.data(), stride, w, h);
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                double d = static_cast<double>(buf[static_cast<size_t>(y) * stride + x]) - clean[static_cast<size_t>(y) * stride + x];
                sq += d * d;
            }
        marked.push_back(buf);
    }
    const double psnr = 10 * std::log10(255.0 * 255.0 / (sq / (static_cast<double>(frames) * w * h)));
    INFO("PSNR = " << psnr << " dB");
    REQUIRE(psnr > 38.0);   // the design target is ~40 dB: nothing visible

    auto decode_all = [&](params dp, size_t skip) {
        decoder dec(dp);
        std::normal_distribution<float> noise(0.0f, 3.0f);   // stand-in for codec noise
        for (size_t t = skip; t < marked.size(); ++t) {
            auto f = marked[t];
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x) {
                    float v = f[static_cast<size_t>(y) * stride + x] + noise(rng);
                    f[static_cast<size_t>(y) * stride + x] = static_cast<uint8_t>(std::min(255.0f, std::max(0.0f, v)));
                }
            dec.add_frame(f.data(), stride, w, h);
        }
        return dec.finish();
    };

    SECTION("decodes the payload") {
        auto r = decode_all(p, 0);
        INFO(r.reason << " (lock ratio " << r.lock_ratio << ", best sync " << r.best_sync << ")");
        REQUIRE(r.ok);
        REQUIRE(r.payload == payload);
        REQUIRE(r.frame_offset == 0);
    }
    SECTION("decodes after dropping frames from the start") {
        auto r = decode_all(p, 37);
        INFO(r.reason << " (lock ratio " << r.lock_ratio << ")");
        REQUIRE(r.ok);
        REQUIRE(r.payload == payload);
        REQUIRE(r.frame_offset == 16 - 37 % 16);
    }
    SECTION("a different key sees nothing") {
        params other = p;
        other.key ^= 0xdeadbeefULL;
        REQUIRE_FALSE(decode_all(other, 0).ok);
    }
}

TEST_CASE("unmarked video is not detected as watermarked", "[watermark][video]") {
    const int w = 640, h = 360;
    std::mt19937 rng(7);
    std::vector<uint8_t> buf(static_cast<size_t>(w) * h);
    decoder dec;
    for (int t = 0; t < 200; ++t) {
        make_frame(buf, w, w, h, t, rng);
        dec.add_frame(buf.data(), w, w, h);
    }
    REQUIRE_FALSE(dec.locked());
    auto r = dec.finish();
    REQUIRE_FALSE(r.ok);
    INFO("lock ratio on unmarked video: " << r.lock_ratio);
    REQUIRE(r.lock_ratio < 1.2);
}
