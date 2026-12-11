#ifndef LODGE_REED_SOLOMON_H
#define LODGE_REED_SOLOMON_H

#include <cstddef>
#include <cstdint>
#include <vector>

namespace lodge {
    namespace rs {

        /**
         * Systematic Reed-Solomon over GF(256) (primitive polynomial 0x11d, generator 2, first root alpha^0,
         * i.e. the same code as the Python `reedsolo` default).
         *
         * A block is at most 255 bytes: `len` data bytes followed by `nsym` parity bytes. Up to nsym/2 unknown
         * errors, or nsym known-position erasures, (or e errors + f erasures with 2e + f <= nsym) are corrected.
         */

        /** @return data followed by nsym parity bytes. @throws std::invalid_argument if data.size() + nsym > 255 or nsym is not in 1..254. */
        std::vector<uint8_t> encode(const std::vector<uint8_t> &data, int nsym);

        /**
         * Decode one block.
         *
         * @param block     received block (data + parity), at most 255 bytes
         * @param nsym      number of parity bytes
         * @param erasures  indices into `block` known (or suspected) to be wrong
         * @param out       receives the corrected data bytes (without parity) on success
         * @param corrected if non-null, receives the number of byte positions that were corrected
         * @return false if the block could not be corrected
         *
         * Note: with many errors a block can occasionally be "corrected" to the wrong codeword; callers
         * should carry their own integrity check (lodge's payload header carries a CRC32).
         */
        bool decode(const std::vector<uint8_t> &block, int nsym, const std::vector<int> &erasures,
                    std::vector<uint8_t> &out, int *corrected = nullptr);
    }
}

#endif //LODGE_REED_SOLOMON_H
