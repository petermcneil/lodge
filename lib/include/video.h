#ifndef LODGE_VIDEOFILE_H
#define LODGE_VIDEOFILE_H

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswscale/swscale.h>
#include <libavutil/imgutils.h>
#include <libavutil/avutil.h>
#include <libavutil/opt.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libavutil/log.h>
}

#include <cmath>
#include <memory>
#include <stdexcept>
#include <string>
#include <boost/filesystem.hpp>
#include <boost/regex.hpp>
#include <spdlog/spdlog.h>

#include "subtitle.h"
#include "frame_header.h"
#include "watermark.h"

namespace lodge {

    /**
     * How the subtitle is hidden in the video.
     *  - lsb:    least-significant bits of I-frame pixels. Large capacity and no visible change, but destroyed by
     *            any lossy re-encode. The output is encoded losslessly.
     *  - robust: faint spread-spectrum watermark (see watermark.h). Survives lossy x264/x265 re-encoding up to
     *            about CRF 28 from one copy (about CRF 35 with ~3 repetitions); CRF 40 fails. It only survives
     *            re-encodes at the original resolution and frame rate (scaling/cropping breaks it, trimming the
     *            ends is fine). Capacity is about 100 bits/s before error correction, so it suits subtitle-sized
     *            payloads on videos of at least ~15 s.
     */
    enum class steg_method {
        lsb,
        robust
    };

    class video {
    private:
        boost::filesystem::path input_file_path;
        boost::filesystem::path output_file_path;
        std::vector<frame_header> *headers = new std::vector<frame_header>;

        int read_x = 0;
        int read_y = 0;

        int write_x = 0;
        int write_y = 0;
        int block_size = 1;
        int no_of_frames = 0;
        int no_of_bits_in_char = 8;

        //Keeps a line persisted over multiple frames
        std::vector<std::bitset<8>> *write_line_bs = new std::vector<std::bitset<8>>;

        AVFormatContext *input_format_context{};
        AVFormatContext *output_format_context{};

        typedef struct FilteringContext {
            AVFilterContext *buffersink_ctx;
            AVFilterContext *buffersrc_ctx;
            AVFilterGraph *filter_graph;
        } FilteringContext;

        FilteringContext *filter_ctx{};

        typedef struct StreamContext {
            AVCodecContext *dec_ctx;
            AVCodecContext *enc_ctx;
            int64_t frame_count = 0;  // Counter for generating PTS when timestamps are missing
        } StreamContext;

        StreamContext *stream_ctx{};

        AVPacket packet;
        AVFrame *frame = nullptr;
        bool checked_header = false;
        std::vector<char> character_vector;

        //READ
        std::string output;
        const AVCodec *codec;
        AVCodecParserContext *parser;
        AVCodecContext *context;
        AVFormatContext *format;
        FILE *f;
        AVFrame *picture;
        int ret;
        AVPacket *pkt;
        int video_stream;

        steg_method method = steg_method::lsb;
        wm::params wm_params;
        int robust_crf = 18;
        std::unique_ptr<wm::embedder> wm_embedder;

        char read_char_from_frame(AVFrame *fr);

        int *write_char_to_frame(AVFrame *fr, std::bitset<8> bs);

        int encode_write_frame(AVFrame *filt_frame, unsigned int stream_index, int *got_frame);

        int filter_encode_write_frame(AVFrame *fr, unsigned int stream_index);

        int flush_encoder(unsigned int stream_index);

        int end(int retu);

        int open_input_file();

        int open_output_file();

        int init_filter(FilteringContext *fctx, AVCodecContext *dec_ctx,
                        AVCodecContext *enc_ctx, const char *filter_spec);

        int init_filters();

        int perform_steg_frame(AVFrame *fr);

        void write_steg_header(AVFrame *fr, frame_header h);

        frame_header *read_steg_header(AVFrame *fr);

        int generate_frame_headers(AVFrame *fr);

        int init_read();

    public:
        subtitle *subtitle_file;

        video(std::string inputVideoPath, subtitle *subtitleFile);

        video(std::string videoFilePath, std::string outputFilePath, subtitle *subtitleFile);

        int write_subtitle_file();

        int read_subtitle_file();

        bool has_steg_file();

        /** Choose the steganography method for write_subtitle_file() (default: lsb). */
        void set_method(steg_method m) { method = m; }

        /**
         * Robust method only: RMS amplitude of the watermark in luma levels (default 2.0; higher = sturdier but more
         * visible). @throws std::invalid_argument unless finite and > 0.
         */
        void set_strength(float s) {
            if (!std::isfinite(s) || s <= 0.0f) throw std::invalid_argument("strength must be a finite number greater than 0");
            wm_params.strength = s;
        }

        /**
         * Robust method only: x264/x265 CRF of the output video (default 18). Keep it at or below ~28: a watermarked
         * file that is already compressed harder than the watermark can survive cannot be read back. The lsb method
         * always writes losslessly. @throws std::invalid_argument outside 0..51.
         */
        void set_crf(int crf) {
            if (crf < 0 || crf > 51) throw std::invalid_argument("crf must be between 0 and 51");
            robust_crf = crf;
        }

        /**
         * Decode a subtitle embedded with the robust method. Decodes every video frame, so it is much slower than
         * the lsb check. Writes to subtitle_file if one was given, otherwise next to the video under the original name.
         * @return 0 on success
         */
        int read_subtitle_robust();

    };

}

#endif
