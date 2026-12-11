#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <numeric>
#include <random>

#include "reed_solomon.h"

using lodge::rs::decode;
using lodge::rs::encode;

TEST_CASE("Reed-Solomon parity matches the Python reedsolo reference", "[rs]") {
    std::vector<uint8_t> data;
    for (int i = 1; i <= 20; ++i) data.push_back(static_cast<uint8_t>(i));
    for (char c : std::string("lodge")) data.push_back(static_cast<uint8_t>(c));

    // generated with: bytes(RSCodec(10).encode(bytes(range(1, 21)) + b"lodge"))[25:]
    const std::vector<uint8_t> expected = {0xbe, 0x38, 0x4a, 0x40, 0x56, 0xcf, 0xdd, 0xda, 0xb8, 0xdb};

    auto block = encode(data, 10);
    REQUIRE(block.size() == data.size() + 10);
    REQUIRE(std::equal(data.begin(), data.end(), block.begin()));
    REQUIRE(std::vector<uint8_t>(block.end() - 10, block.end()) == expected);
}

TEST_CASE("Reed-Solomon corrects errors and erasures up to capacity", "[rs]") {
    std::mt19937 rng(12345);
    for (int nsym : {10, 48}) {
        for (int trial = 0; trial < 150; ++trial) {
            const int len = 1 + static_cast<int>(rng() % (255 - nsym));
            std::vector<uint8_t> data(len);
            for (auto &b : data) b = static_cast<uint8_t>(rng());
            auto block = encode(data, nsym);

            // pick e errors and f erasures with 2e + f <= nsym, at distinct positions
            const int f = static_cast<int>(rng() % (nsym + 1));
            const int e = static_cast<int>(rng() % ((nsym - f) / 2 + 1));
            std::vector<int> positions(block.size());
            std::iota(positions.begin(), positions.end(), 0);
            std::shuffle(positions.begin(), positions.end(), rng);
            if (e + f > static_cast<int>(block.size())) continue;

            auto received = block;
            std::vector<int> erasures;
            for (int i = 0; i < f; ++i) {
                erasures.push_back(positions[i]);
                received[positions[i]] = static_cast<uint8_t>(rng());  // unknown garbage at a known position
            }
            for (int i = f; i < f + e; ++i)
                received[positions[i]] ^= static_cast<uint8_t>(1 + rng() % 255);  // guaranteed change

            std::vector<uint8_t> out;
            INFO("nsym=" << nsym << " len=" << len << " errors=" << e << " erasures=" << f);
            REQUIRE(decode(received, nsym, erasures, out));
            REQUIRE(out == data);
        }
    }
}

TEST_CASE("Reed-Solomon reports failure beyond capacity instead of returning the original", "[rs]") {
    std::mt19937 rng(777);
    const int nsym = 16;
    int failures = 0;
    for (int trial = 0; trial < 100; ++trial) {
        std::vector<uint8_t> data(100);
        for (auto &b : data) b = static_cast<uint8_t>(rng());
        auto received = encode(data, nsym);
        std::vector<int> positions(received.size());
        std::iota(positions.begin(), positions.end(), 0);
        std::shuffle(positions.begin(), positions.end(), rng);
        for (int i = 0; i < nsym / 2 + 4; ++i) received[positions[i]] ^= static_cast<uint8_t>(1 + rng() % 255);

        std::vector<uint8_t> out;
        if (!decode(received, nsym, {}, out)) {
            ++failures;
        } else {
            REQUIRE(out != data);  // a miscorrection to another codeword is possible, the original is not
        }
    }
    REQUIRE(failures > 50);  // overwhelmingly detected
}

TEST_CASE("Reed-Solomon encode refuses blocks that decode could never accept", "[rs]") {
    REQUIRE_THROWS_AS(encode(std::vector<uint8_t>(210, 1), 48), std::invalid_argument);   // 258 > 255
    REQUIRE_THROWS_AS(encode(std::vector<uint8_t>(10, 1), 0), std::invalid_argument);
    REQUIRE_NOTHROW(encode(std::vector<uint8_t>(207, 1), 48));                              // exactly 255
}

TEST_CASE("Reed-Solomon rejects malformed input", "[rs]") {
    std::vector<uint8_t> out;
    REQUIRE_FALSE(decode(std::vector<uint8_t>(10, 0), 10, {}, out));        // no data bytes
    REQUIRE_FALSE(decode(std::vector<uint8_t>(300, 0), 10, {}, out));       // longer than a block
    auto block = encode(std::vector<uint8_t>(20, 7), 8);
    REQUIRE_FALSE(decode(block, 8, {99}, out));                              // erasure index out of range
    REQUIRE_FALSE(decode(block, 8, std::vector<int>(9, 0), out));            // more erasures than parity
}
