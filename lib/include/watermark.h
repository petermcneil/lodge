#ifndef LODGE_WATERMARK_H
#define LODGE_WATERMARK_H

#include <array>
#include <cstdint>
#include <string>
#include <vector>

/**
 * Robust, visually imperceptible video watermark ("robust" steganography method).
 *
 * Unlike the LSB method this survives lossy re-encoding (tested through x264 up to roughly CRF 28 from one copy
 * of the payload and CRF 35 with ~3 repetitions). It trades capacity for that: roughly 100 bits/s before error
 * correction. See tools/prototype/ for the Python reference implementation and the measurements behind the
 * design.
 *
 * How it works:
 *  - payload -> zlib -> header(magic, length, CRC32) -> Reed-Solomon blocks (48 parity bytes per 255) ->
 *    byte-interleaved across blocks -> 8-byte segments.
 *  - A segment lasts 16 frames and carries 64 bits. Each bit is a keyed pseudo-random +-1 pattern over
 *    4x4-pixel cells of the luma plane; the 64 patterns are summed into one faint noise field (about 2 grey
 *    levels RMS, weighted towards textured areas so flat areas stay clean).
 *  - The video carries repeating cycles: [sync segment][header segment][data segments...]. The decoder finds the
 *    frame phase blindly, locates sync, soft-decodes the header (maximum likelihood), combines every repeated
 *    copy of each segment and runs Reed-Solomon (with erasure marking for unreliable bytes).
 *
 * The decoder never needs the original video. Encoder and decoder must use the same `params` and the same frame
 * dimensions. The pattern key is a fixed default constant: this hides the subtitle from the eye, not from someone
 * who knows the format.
 */
namespace lodge {
    namespace wm {

        constexpr int SEGMENT_FRAMES = 16;  // frames per segment
        constexpr int SEGMENT_BITS = 64;    // bits per segment
        constexpr int RS_PARITY = 48;       // Reed-Solomon parity bytes per block
        constexpr size_t MAX_STREAM_BYTES = 32767;

        struct params {
            int cell = 4;                    // pattern cell size in pixels
            float strength = 2.0f;           // RMS amplitude of the embedded field, in luma levels
            // Seeds the pattern generator. Encoder and decoder must agree. The default is a public constant, so this
            // is NOT a secret: anyone with the source can detect and decode the watermark. (No CLI option sets it yet.)
            uint64_t key = 0x4c6f64676521ULL;
            bool interleave = true;          // interleave RS blocks (written into the stream header)
        };

        class embedder {
        public:
            /** @throws std::invalid_argument if the payload is too large for one cycle (see max_payload_bytes),
             *  or if `params` are unusable (cell outside 1..32, strength not finite and > 0). */
            embedder(const std::vector<uint8_t> &payload, params p = params());

            /**
             * Embed into one frame's 8-bit luma plane, in place. Call once per frame, in display order.
             * The frame counter advances automatically.
             */
            void embed_frame(uint8_t *luma, int stride, int width, int height);

            /** Frames in one full repetition of the payload. */
            size_t cycle_frames() const { return cycle.size() * SEGMENT_FRAMES; }

            /** Bytes in the error-corrected stream carried per cycle. */
            size_t stream_bytes() const { return stream_len; }

            /** Rough upper bound for the payload size accepted (before compression). */
            static size_t max_payload_bytes() { return 24000; }

        private:
            params p;
            std::vector<uint64_t> cycle;     // one 64-bit word per segment
            size_t stream_len = 0;
            int64_t frame_no = 0;
            std::vector<float> weight;       // scratch: per-pixel texture weight
            std::vector<uint64_t> sum, sum2; // scratch: integral images
        };

        struct decode_result {
            bool ok = false;
            std::vector<uint8_t> payload;
            std::string reason;              // why decoding failed
            // diagnostics
            int frames = 0;
            int frame_offset = -1;           // phase of the first full segment
            double lock_ratio = 0.0;         // confidence of the frame-phase lock
            double best_sync = 0.0;          // best sync correlation (max 8)
            int candidates = 0;
            int min_copies = 0;              // fewest repetitions seen of any data segment
            int rs_corrected = 0;
            int rs_erased = 0;
        };

        class decoder {
        public:
            explicit decoder(params p = params());

            /** Feed frames in display order. */
            void add_frame(const uint8_t *luma, int stride, int width, int height);

            /** True once the decoder has locked onto a watermark's frame phase. */
            bool locked() const { return is_locked; }

            /** Try to recover the payload from everything fed so far. May be called more than once. */
            decode_result finish();

        private:
            params p;
            bool is_locked = false;
            int offset = 0;
            double ratio = 0.0;
            int width = 0, height = 0, cols = 0, rows = 0;
            int64_t frame_no = 0;
            std::vector<std::vector<float>> pending;           // low-res frames kept until the phase is known
            std::vector<std::array<float, SEGMENT_BITS>> frame_z; // correlations of the current segment's frames
            std::vector<std::array<float, SEGMENT_BITS>> soft;    // one combined soft vector per finished segment
            std::vector<double> sum;                            // scratch integral image

            void lowres_hp(const uint8_t *luma, int stride, std::vector<float> &out);
            void correlate(const std::vector<float> &hp, int phase, std::array<float, SEGMENT_BITS> &z) const;
            void try_lock();
            void consume(const std::vector<float> &hp, int64_t t);
            void close_segment();
        };

        // ----- internals exposed for unit tests -----
        namespace detail {
            /** payload -> interleaved RS stream bytes. */
            std::vector<uint8_t> frame_payload(const std::vector<uint8_t> &payload, bool interleave);

            /** Bit-exact cycle words: [sync][header][data...]. */
            std::vector<uint64_t> build_cycle(const std::vector<uint8_t> &payload, bool interleave, size_t *stream_len);

            /** Stream byte indices of each RS block, in transmission order. */
            std::vector<std::vector<int>> block_layout(size_t n, bool interleave);

            /** Maximum-likelihood decode of the 16-bit header value from a 64-value soft vector. */
            uint16_t header_ml(const float *soft);
            std::array<float, SEGMENT_BITS> header_bits(uint16_t value);

            /** Decode soft segment vectors (as the decoder produces them). */
            decode_result decode_soft(const std::vector<std::array<float, SEGMENT_BITS>> &soft);
        }
    }
}

#endif //LODGE_WATERMARK_H
