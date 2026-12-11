#include <utility>
#include <iostream>
#include <functional>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <iterator>
#include <unistd.h>
#include "video.h"
#include "encoder.h"

using namespace std;
using namespace boost;
using namespace lodge;

#ifdef av_err2str
#undef av_err2str
#include <string>
av_always_inline std::string av_err2string(int errnum) {
    char str[AV_ERROR_MAX_STRING_SIZE];
    return av_make_error_string(str, AV_ERROR_MAX_STRING_SIZE, errnum);
}
#define av_err2str(err) av_err2string(err).c_str()
#endif


video::video(string inputVideoPath, string outputVideoPath, subtitle *subFile) {
    this->input_file_path = boost::filesystem::canonical(boost::filesystem::path(inputVideoPath));
    this->output_file_path = boost::filesystem::weakly_canonical(boost::filesystem::path(outputVideoPath));
    this->subtitle_file = subFile;
}

video::video(string inputVideoPath, subtitle *subtitleFile) {
    this->input_file_path = boost::filesystem::weakly_canonical(boost::filesystem::path(inputVideoPath));
    this->subtitle_file = subtitleFile;
}

int *video::write_char_to_frame(AVFrame *fr, bitset<8> bs) {
    spdlog::trace("Writing char '{}' | Bitset '{}' at pos ({}, {})", subtitle::bin_to_char(bs), bs.to_string(),
               this->write_x, this->write_y);
    for (int iter = 0; iter < 8; ++iter) {
        for (int block_y = 0; block_y < block_size; ++block_y) {
            for (int block_x = 0; block_x < block_size; ++block_x) {
                unsigned char b;
                auto bit = bs[iter];
                if (bit) {
                    b = static_cast<unsigned char>(1);
                } else {
                    b = static_cast<unsigned char>(0);
                }

                auto _write_x = this->write_x + block_x;

                //If the position reaches the end of the line move the y write position down a block size
                if (_write_x > fr->width - 1) {
                    spdlog::trace("Moving to new block line");
                    auto _write_y = this->write_y + block_size;

                    if (_write_y > fr->height - 1) {
                        //Handle reaching bottom of frame
                    }
                    this->write_y = _write_y;
                    this->write_x = 0;
                }

                auto pos = fr->linesize[0] * (this->write_y + block_y) + (this->write_x + block_x);

                auto rChannel = fr->data[0][pos];
                lsb<unsigned char>::write_lsb(rChannel, b);
                lsb<unsigned char>::set_bit(rChannel, b, 1);
                fr->data[0][pos] = rChannel;
            }
        }
        this->write_x = this->write_x + block_size;
    }
    spdlog::trace("'{}' vs {} | ({}, {})", this->read_char_from_frame(fr), subtitle::bin_to_char(bs), this->write_x,
               this->write_y);
    return nullptr;
}

/**
 * Read a character from a frame, taking into
 * consideration the block_size.
 *
 * @param fr: current frame
 * @return char that was inside video frame
 */
char video::read_char_from_frame(AVFrame *fr) {
    spdlog::trace("Reading char from frame");
    bitset<8> bs = bitset<8>();
    for (size_t iter = 0; iter < 8; ++iter) {
        auto total = 0;
        for (int block_y = 0; block_y < block_size; ++block_y) {
            for (int block_x = 0; block_x < block_size; ++block_x) {
                auto _read_x = this->read_x + block_x;
                spdlog::trace("Read pos: {}", read_x);
                //If the position reaches the end of the line move the y write position down a block size
                if (_read_x > fr->width - 1) {
                    this->read_y = this->read_y + block_size;
                    this->read_x = 0;
                }
                auto pos = fr->linesize[0] * (this->read_y + block_y) + (this->read_x + block_x);
                unsigned char bit = lsb<unsigned char>::read_lsb(fr->data[0][pos]);

                total = total + bit;
            }
        }
        auto mean = round((double) total / (double) block_size * block_size);
        bs.set(iter, mean != 0.0);
        spdlog::trace("Total: {} Mean: {} Read x: {}", total, mean, read_x);
        this->read_x = this->read_x + block_size;
    }
    spdlog::trace("{} vs '{}' | ({}, {})", bs.to_string(), subtitle::bin_to_char(bs), this->read_x, this->read_y);
    return subtitle::bin_to_char(bs);
}

/**
 * Fills the frame with steganographic information, up to
 * the max data that can be inserted in that frame. Found
 * from the frame_header::data_in_frame variable.
 *
 * First writing a Lodge header to the frame, then writing
 * the data given to it continuously until it reaches the
 * limit on the data_in_frame variable.
 *
 * If the
 *
 * @param fr: current frame
 * @return 0: end of steganographic data.
 *         1: steganographic data not finished, run on
 *            another frame.
 */
int video::perform_steg_frame(AVFrame *fr) {
    this->write_x = 0;
    this->write_y = 0;
    this->read_x = 0;
    this->read_y = 0;
    frame_header h = this->headers->front();
    this->headers->erase(this->headers->begin());

    this->write_steg_header(fr, h);
    long length = h.char_data;
    while (true) {
        if (write_line_bs->empty()) {
            long line_length = this->subtitle_file->next_line_length();
            write_line_bs = this->subtitle_file->next_line_bs();
            if (line_length == -1) {
                spdlog::debug("No more data left in the steganographic file");
                return 0;
            } else if (line_length > length || this->write_y >= fr->height) {
                spdlog::debug("No more data left in the frame");
                return 1;
            }
        }
        if (this->write_y > fr->height - 1) {
            spdlog::debug("No more data left in the frame");
            return 1;
        } else {
            auto character = write_line_bs->front();
            this->write_char_to_frame(fr, character);
            length = length - no_of_bits_in_char;
            write_line_bs->erase(write_line_bs->begin());
        }
    }
}

/**
 * Generates a series of frame headers based on the contents
 * of the subtitle file.
 *
 * The amount of data in a frame is generated by the product
 * of the available pixels inside of the frame over the
 * block_size.
 *
 * Total number of headers/frames needed to generate is the
 * ceiling of the size of the subtitle file size * 8 (i.e.
 * number of bits).
 *
 * @param fr: current frame
 * @return 0 for success
 */
int video::generate_frame_headers(AVFrame *fr) {
    long x = fr->width;
    long y = fr->height;
    spdlog::debug("({}, {})", x, y);

    string *filename = this->subtitle_file->get_filename();

    //Bits per frame without considering header size
    long bits_per_frame = (x * y) / block_size;
    spdlog::debug("Per frame: {}", bits_per_frame);

    //Number of bits inside subtitle file
    long no_of_bits = this->subtitle_file->size * no_of_bits_in_char * block_size;
    spdlog::debug("no of bits = {}", no_of_bits);
    //Temporary header to work out bit size
    frame_header temp(bits_per_frame, filename, 99, 1);
    int length_of_header_bits = temp.to_string().length() * no_of_bits_in_char * block_size;

    spdlog::debug("Length of header bits = {}", length_of_header_bits);
    //Bits per frame considering header size
    bits_per_frame = bits_per_frame - length_of_header_bits;
    spdlog::debug("Bits per frame = {}", bits_per_frame);

    int _no_of_frames = (int) ceil((double) no_of_bits / (double) bits_per_frame);
    spdlog::debug("Characters: {}\t No of bits: {}", this->subtitle_file->size, no_of_bits);
    spdlog::debug("Total frames: {}", _no_of_frames);
    for (int iter = 0; iter < _no_of_frames; ++iter) {
        //Data inserted into that particular frame
        long data_in_frame;
        if (no_of_bits < bits_per_frame) {
            data_in_frame = no_of_bits;
        } else {
            data_in_frame = bits_per_frame;
        }
        spdlog::trace("Data in frame: {}", data_in_frame);
        frame_header fh(data_in_frame, filename, _no_of_frames, iter);
        spdlog::trace("Storing header: {}", fh.to_string());
        headers->push_back(fh);
        no_of_bits = no_of_bits - bits_per_frame;
    }

    spdlog::debug(headers->size());
    spdlog::debug(headers->front().to_string());
    return 0;
}

void video::write_steg_header(AVFrame *fr, frame_header h) {
    string h_string = h.to_string();
    spdlog::debug("Writing frame header: '{}' to frame {}", h_string, h.frame_number);
    for (char &ch : h_string) {
        bitset<8> converted = subtitle::char_to_bin(ch);
        this->write_char_to_frame(fr, converted);
    }
}

frame_header *video::read_steg_header(AVFrame *fr) {
    spdlog::debug("Reading steg_header from a frame");
    string found_header;

    int count = 0;
    while (true) {
        if (found_header.empty()) {
            char c = this->read_char_from_frame(fr);
            found_header += c;
        } else {
            if (regex_match(found_header, frame_header::header_regex)) {
                break;
            } else if (count == 2) {
                spdlog::debug("Found frame_header '{}' should be |L|", found_header);
                if(found_header != "|L|"){
                    return nullptr;
                }
            }

            char c = this->read_char_from_frame(fr);
            found_header += c;
            count++;
        }
    }

    spdlog::debug("Found header: {}", found_header);
    return new frame_header(found_header);
}

int video::end(int retu) {
    av_packet_unref(&packet);
    av_frame_free(&frame);
    for (unsigned int i = 0; i < input_format_context->nb_streams; i++) {
        avcodec_free_context(&stream_ctx[i].dec_ctx);
        if (output_format_context && output_format_context->nb_streams > i && output_format_context->streams[i] &&
            stream_ctx[i].enc_ctx)
            avcodec_free_context(&stream_ctx[i].enc_ctx);
        if (filter_ctx && filter_ctx[i].filter_graph)
            avfilter_graph_free(&filter_ctx[i].filter_graph);
    }
    av_free(filter_ctx);
    av_free(stream_ctx);
    avformat_close_input(&input_format_context);
    if (output_format_context && !(output_format_context->oformat->flags & AVFMT_NOFILE))
        avio_closep(&output_format_context->pb);
    avformat_free_context(output_format_context);

    if (retu < 0) {
        spdlog::error("Error occurred: {}", av_err2str(retu));
    }

    return retu ? 1 : 0;
}

/**
 * Opens the input file and sets up the stream context for use later
 */
int video::open_input_file() {
    int retu;
    //Input format set to null
    input_format_context = nullptr;

    //Open input file
    retu = avformat_open_input(&input_format_context, this->input_file_path.c_str(), nullptr, nullptr);
    if (retu < 0) {
        spdlog::error("Cannot open input file");
        return retu;
    }

    //Get the stream information for the video
    retu = avformat_find_stream_info(input_format_context, nullptr);
    if (retu < 0) {
        spdlog::error("Cannot find stream information");
        return retu;
    }

    //Allocate memory for the stream context
    stream_ctx = (StreamContext *) av_calloc(input_format_context->nb_streams, sizeof(*stream_ctx));
    if (!stream_ctx) {
        return AVERROR(ENOMEM);
    }

    //For every stream in the video, set them up. Be it video or audio.
    for (unsigned int iter = 0; iter < input_format_context->nb_streams; iter++) {
        //Get the stream
        AVStream *stream = input_format_context->streams[iter];
        //Find the decoder
        const AVCodec *dec = avcodec_find_decoder(stream->codecpar->codec_id);
        //Declare a codec context
        AVCodecContext *codec_ctx;
        if (!dec) {
            spdlog::error("Failed to find decoder for stream #{}", iter);
            return AVERROR_DECODER_NOT_FOUND;
        }

        //Allocate memory for the codec_ctx
        codec_ctx = avcodec_alloc_context3(dec);
        if (!codec_ctx) {
            spdlog::error("Failed to allocate the decoder context for stream #{}", iter);
            return AVERROR(ENOMEM);
        }

        //Generate the codec context from the streams parameters
        retu = avcodec_parameters_to_context(codec_ctx, stream->codecpar);
        if (retu < 0) {
            spdlog::error("Failed to copy decoder parameters to input decoder context for stream #{}", iter);
            return retu;
        }

        /* Reencode video & audio and remux subtitles etc. */
        if (codec_ctx->codec_type == AVMEDIA_TYPE_VIDEO || codec_ctx->codec_type == AVMEDIA_TYPE_AUDIO) {
            if (codec_ctx->codec_type == AVMEDIA_TYPE_VIDEO) {
                codec_ctx->framerate = av_guess_frame_rate(input_format_context, stream, nullptr);
            }
            /* Open decoder */
            retu = avcodec_open2(codec_ctx, dec, nullptr);
            if (retu < 0) {
                spdlog::error("Failed to open decoder for stream #{}", iter);
                return retu;
            }
        }
        //Set the decode context to be the codec_ctx creadted.
        stream_ctx[iter].dec_ctx = codec_ctx;
    }

    //Print out the important information regarding the input file
    av_dump_format(input_format_context, 0, this->input_file_path.c_str(), 0);
    return 0;
}

/**
 * Opens the output file and sets up empty streams to be written to.
 */
int video::open_output_file() {
    AVStream *out_stream;
    AVStream *in_stream;
    AVCodecContext *decoder_context;
    AVCodecContext *encoder_context;
    const AVCodec *encoder;
    int retu;
    unsigned int iter;

    //Allocate memory for the output format context
    output_format_context = nullptr;
    avformat_alloc_output_context2(&output_format_context, nullptr, nullptr, this->output_file_path.c_str());
    if (!output_format_context) {
        spdlog::error("Could not create output context");
        return AVERROR_UNKNOWN;
    }

    //For every stream inside the input_format_context, build an output stream inside the output_format_context
    for (iter = 0; iter < input_format_context->nb_streams; iter++) {
        out_stream = avformat_new_stream(output_format_context, nullptr);
        if (!out_stream) {
            spdlog::error("Failed allocating output stream");
            return AVERROR_UNKNOWN;
        }

        in_stream = input_format_context->streams[iter];
        decoder_context = stream_ctx[iter].dec_ctx;

        if (decoder_context->codec_type == AVMEDIA_TYPE_VIDEO || decoder_context->codec_type == AVMEDIA_TYPE_AUDIO) {
            encoder = avcodec_find_encoder(decoder_context->codec_id);

            if (!encoder) {
                spdlog::error("Necessary encoder not found");
                return AVERROR_INVALIDDATA;
            }
            encoder_context = avcodec_alloc_context3(encoder);
            if (!encoder_context) {
                spdlog::error("Failed to allocate the encoder context");
                return AVERROR(ENOMEM);
            }

            /* In this example, we transcode to same properties (picture size,
             * sample rate etc.). These properties can be changed for output
             * streams easily using filters */
            if (decoder_context->codec_type == AVMEDIA_TYPE_VIDEO) {
                encoder_context->height = decoder_context->height;
                encoder_context->width = decoder_context->width;
                encoder_context->sample_aspect_ratio = decoder_context->sample_aspect_ratio;
                encoder_context->pix_fmt = decoder_context->pix_fmt;
                /* video time_base can be set to whatever is handy and supported by encoder */
                // Check if framerate is valid before inverting
                if (decoder_context->framerate.num > 0 && decoder_context->framerate.den > 0) {
                    encoder_context->time_base = av_inv_q(decoder_context->framerate);
                } else {
                    // Fallback to input stream time_base if framerate is invalid
                    encoder_context->time_base = in_stream->time_base;
                }

                if (this->method == steg_method::robust) {
                    // the watermark is designed to survive a normal lossy encode, so don't write a huge lossless file
                    if (av_opt_set(encoder_context->priv_data, "crf", std::to_string(this->robust_crf).c_str(), 0) < 0) {
                        spdlog::warn("This encoder has no 'crf' option, so --crf {} was not applied", this->robust_crf);
                    }
                } else {
                    //THIS ENSURES NO COMPRESSION FOR H.264
                    av_opt_set(encoder_context->priv_data, "crf", "0", 0);
                }
            } else {
                encoder_context->sample_rate = decoder_context->sample_rate;
                av_channel_layout_copy(&encoder_context->ch_layout, &decoder_context->ch_layout);
                /* take first format from list of supported formats */
                if (!encoder->sample_fmts) {
                    spdlog::error("Encoder does not support any sample formats");
                    return AVERROR(EINVAL);
                }
                encoder_context->sample_fmt = encoder->sample_fmts[0];
                encoder_context->time_base = (AVRational) {1, encoder_context->sample_rate};
            }

            if (output_format_context->oformat->flags & AVFMT_GLOBALHEADER) {
                encoder_context->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
            }

            /* Third parameter can be used to pass settings to encoder */
            retu = avcodec_open2(encoder_context, encoder, nullptr);
            if (retu < 0) {
                spdlog::error("Cannot open video encoder for stream #{}", iter);
                return retu;
            }
            retu = avcodec_parameters_from_context(out_stream->codecpar, encoder_context);
            if (retu < 0) {
                spdlog::error("Failed to copy encoder parameters to output stream #{}", iter);
                return retu;
            }

            out_stream->time_base = encoder_context->time_base;
            stream_ctx[iter].enc_ctx = encoder_context;
        } else if (decoder_context->codec_type == AVMEDIA_TYPE_UNKNOWN) {
            spdlog::error("Elementary stream #{} is of unknown type, cannot proceed", iter);
            return AVERROR_INVALIDDATA;
        } else {
            /* if this stream must be remuxed */
            retu = avcodec_parameters_copy(out_stream->codecpar, in_stream->codecpar);
            if (retu < 0) {
                spdlog::error("Copying parameters for stream #{} failed", iter);
                return retu;
            }
            out_stream->time_base = in_stream->time_base;
        }
    }

    //Print out output file format data.
    av_dump_format(output_format_context, 0, this->output_file_path.c_str(), 1);

    if (!(output_format_context->oformat->flags & AVFMT_NOFILE)) {
        retu = avio_open(&output_format_context->pb, this->output_file_path.c_str(), AVIO_FLAG_WRITE);
        if (retu < 0) {
            spdlog::debug("Could not open output file '{}'", this->output_file_path.c_str());
            spdlog::debug("Using boost to create a directory");

            boost::filesystem::create_directory(output_file_path.parent_path());

            spdlog::debug("Retrying to open with FFmpeg: {}", output_file_path.c_str());
            retu = avio_open(&output_format_context->pb, this->output_file_path.c_str(), AVIO_FLAG_WRITE);
            if(retu < 0) {
                spdlog::error("Failed to create output file: {}", this->output_file_path.c_str());
                return retu;
            }
        }
    }

    /* init muxer, write output file frame_header */
    retu = avformat_write_header(output_format_context, nullptr);
    if (retu < 0) {
        spdlog::error("Error occurred when opening output file");
        return retu;
    }

    return 0;
}

int video::init_filter(FilteringContext *fctx, AVCodecContext *dec_ctx,
                       AVCodecContext *enc_ctx, const char *filter_spec) {
    char args[512];
    int retu = 0;
    const AVFilter *buffersrc = nullptr;
    const AVFilter *buffersink = nullptr;
    AVFilterContext *buffersrc_ctx = nullptr;
    AVFilterContext *buffersink_ctx = nullptr;
    AVFilterInOut *outputs = avfilter_inout_alloc();
    AVFilterInOut *inputs = avfilter_inout_alloc();
    AVFilterGraph *filter_graph = avfilter_graph_alloc();

    if (!outputs || !inputs || !filter_graph) {
        retu = AVERROR(ENOMEM);
        return retu;
    }

    if (dec_ctx->codec_type == AVMEDIA_TYPE_VIDEO) {
        buffersrc = avfilter_get_by_name("buffer");
        buffersink = avfilter_get_by_name("buffersink");
        if (!buffersrc || !buffersink) {
            spdlog::error("filtering source or sink element not found");
            retu = AVERROR_UNKNOWN;
            return retu;
        }

        // Use encoder's time_base instead of decoder's (which is often invalid/not set)
        AVRational time_base = enc_ctx->time_base;
        snprintf(args, sizeof(args),
                 "video_size=%dx%d:pix_fmt=%d:time_base=%d/%d:pixel_aspect=%d/%d",
                 dec_ctx->width, dec_ctx->height, dec_ctx->pix_fmt,
                 time_base.num, time_base.den,
                 dec_ctx->sample_aspect_ratio.num,
                 dec_ctx->sample_aspect_ratio.den);
        retu = avfilter_graph_create_filter(&buffersrc_ctx, buffersrc, "in",
                                            args, nullptr, filter_graph);
        if (retu < 0) {
            spdlog::error("Cannot create buffer source");
            return retu;
        }

        retu = avfilter_graph_create_filter(&buffersink_ctx, buffersink, "out",
                                            nullptr, nullptr, filter_graph);
        if (retu < 0) {
            spdlog::error("Cannot create buffer sink");
            return retu;
        }

        retu = av_opt_set_bin(buffersink_ctx, "pix_fmts",
                              (uint8_t *) &enc_ctx->pix_fmt, sizeof(enc_ctx->pix_fmt),
                              AV_OPT_SEARCH_CHILDREN);
        if (retu < 0) {
            spdlog::error("Cannot set output pixel format");
            return retu;
        }
    } else if (dec_ctx->codec_type == AVMEDIA_TYPE_AUDIO) {
        buffersrc = avfilter_get_by_name("abuffer");
        buffersink = avfilter_get_by_name("abuffersink");
        if (!buffersrc || !buffersink) {
            spdlog::error("filtering source or sink element not found\n");
            retu = AVERROR_UNKNOWN;
            return retu;
        }

        if (!av_channel_layout_check(&dec_ctx->ch_layout)) {
            av_channel_layout_default(&dec_ctx->ch_layout, dec_ctx->ch_layout.nb_channels);
        }

        char channel_layout_str[64];
        av_channel_layout_describe(&dec_ctx->ch_layout, channel_layout_str, sizeof(channel_layout_str));

        const char *sample_fmt_name = av_get_sample_fmt_name(dec_ctx->sample_fmt);
        if (!sample_fmt_name) {
            spdlog::error("Invalid sample format for audio decoder: {}", (int)dec_ctx->sample_fmt);
            return AVERROR(EINVAL);
        }

        snprintf(args, sizeof(args),
                 "time_base=%d/%d:sample_rate=%d:sample_fmt=%s:channel_layout=%s",
                 dec_ctx->time_base.num, dec_ctx->time_base.den, dec_ctx->sample_rate,
                 sample_fmt_name,
                 channel_layout_str);
        retu = avfilter_graph_create_filter(&buffersrc_ctx, buffersrc, "in",
                                            args, nullptr, filter_graph);
        if (retu < 0) {
            spdlog::error("Cannot create audio buffer source\n");
            return retu;
        }

        retu = avfilter_graph_create_filter(&buffersink_ctx, buffersink, "out",
                                            nullptr, nullptr, filter_graph);
        if (retu < 0) {
            spdlog::error("Cannot create audio buffer sink");
            return retu;
        }

        // For audio passthrough ("anull" filter), we don't need to set strict format constraints
        // The filter will pass through whatever format is in the source, and we'll let the
        // encoder handle any necessary conversion
        spdlog::debug("Audio buffersink created for passthrough (encoder expects: sample_rate={}, sample_fmt={}, channels={})",
                     enc_ctx->sample_rate,
                     av_get_sample_fmt_name(enc_ctx->sample_fmt),
                     enc_ctx->ch_layout.nb_channels);
    } else {
        retu = AVERROR_UNKNOWN;
        return retu;
    }

    /* Endpoints for the filter graph. */
    outputs->name = av_strdup("in");
    outputs->filter_ctx = buffersrc_ctx;
    outputs->pad_idx = 0;
    outputs->next = nullptr;

    inputs->name = av_strdup("out");
    inputs->filter_ctx = buffersink_ctx;
    inputs->pad_idx = 0;
    inputs->next = nullptr;

    if (!outputs->name || !inputs->name) {
        retu = AVERROR(ENOMEM);
        return retu;
    }

    if ((retu = avfilter_graph_parse_ptr(filter_graph, filter_spec, &inputs, &outputs, nullptr)) < 0) {
        return retu;
    }


    if ((retu = avfilter_graph_config(filter_graph, nullptr)) < 0) {
        return retu;
    }

    /* Fill FilteringContext */
    fctx->buffersrc_ctx = buffersrc_ctx;
    fctx->buffersink_ctx = buffersink_ctx;
    fctx->filter_graph = filter_graph;

    return retu;
}

int video::init_filters() {
    const char *filter_spec;
    unsigned int i;
    int retu;
    filter_ctx = (FilteringContext *) av_malloc_array(input_format_context->nb_streams, sizeof(*filter_ctx));

    if (!filter_ctx) {
        return AVERROR(ENOMEM);
    }

    for (i = 0; i < input_format_context->nb_streams; i++) {
        filter_ctx[i].buffersrc_ctx = nullptr;
        filter_ctx[i].buffersink_ctx = nullptr;
        filter_ctx[i].filter_graph = nullptr;
        if (!(input_format_context->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO
              || input_format_context->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO))
            continue;


        if (input_format_context->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
            filter_spec = "null"; /* passthrough (dummy) filter for video */
        } else {
            filter_spec = "anull"; /* passthrough (dummy) filter for audio */
        }
        retu = init_filter(&filter_ctx[i], stream_ctx[i].dec_ctx,
                           stream_ctx[i].enc_ctx, filter_spec);
        if (retu) {
            return retu;
        }
    }
    return 0;
}

int video::encode_write_frame(AVFrame *filt_frame, unsigned int stream_index, int *got_frame) {
    int retu;
    AVPacket *enc_pkt = nullptr;
    AVCodecContext *enc_ctx = stream_ctx[stream_index].enc_ctx;
    int packet_count = 0;

    if (filt_frame && this->wm_embedder && enc_ctx->codec_type == AVMEDIA_TYPE_VIDEO) {
        // Robust method: every video frame carries part of the watermark.
        const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(static_cast<AVPixelFormat>(filt_frame->format));
        if (!desc || (desc->flags & (AV_PIX_FMT_FLAG_BITSTREAM | AV_PIX_FMT_FLAG_HWACCEL | AV_PIX_FMT_FLAG_PAL)) ||
            desc->comp[0].depth != 8 || desc->comp[0].plane != 0 || desc->comp[0].step != 1) {
            spdlog::error("The robust method needs an 8-bit planar YUV or grey video (this one is {})",
                          desc ? desc->name : "unknown");
            av_frame_free(&filt_frame);
            return AVERROR_INVALIDDATA;
        }
        // the frame may share its buffer with the decoder's reference pictures: never modify those in place
        retu = av_frame_make_writable(filt_frame);
        if (retu < 0) {
            spdlog::error("Could not make the frame writable: {}", av_err2str(retu));
            av_frame_free(&filt_frame);
            return retu;
        }
        try {
            this->wm_embedder->embed_frame(filt_frame->data[0], filt_frame->linesize[0], filt_frame->width,
                                           filt_frame->height);
        } catch (const std::exception &e) {
            spdlog::error("Cannot embed the watermark: {}", e.what());
            av_frame_free(&filt_frame);
            return AVERROR_INVALIDDATA;
        }
    }

    // Perform steganography on I-frames if headers are available (only when not flushing)
    // Use filt_frame->pict_type instead of frame->pict_type for correct I-frame detection
    if (filt_frame && !this->headers->empty() && filt_frame->pict_type == AV_PICTURE_TYPE_I) {
        auto r = this->perform_steg_frame(filt_frame);
    }

    if (filt_frame) {
        spdlog::trace("Starting to encode output frame");
    } else {
        spdlog::trace("Flushing encoder for stream {}", stream_index);
    }

    /* Send frame to encoder (nullptr signals flush) */
    retu = avcodec_send_frame(enc_ctx, filt_frame);
    if (filt_frame) {
        av_frame_free(&filt_frame);
    }

    if (retu < 0 && retu != AVERROR_EOF) {
        spdlog::error("Error sending frame to encoder: {}", av_err2str(retu));
        return retu;
    }

    /* Receive all available packets from encoder */
    while (retu >= 0) {
        enc_pkt = av_packet_alloc();
        if (!enc_pkt) {
            spdlog::error("Could not allocate packet");
            return AVERROR(ENOMEM);
        }

        retu = avcodec_receive_packet(enc_ctx, enc_pkt);

        if (retu == AVERROR(EAGAIN) || retu == AVERROR_EOF) {
            av_packet_free(&enc_pkt);
            break;
        } else if (retu < 0) {
            spdlog::error("Error receiving packet from encoder: {}", av_err2str(retu));
            av_packet_free(&enc_pkt);
            return retu;
        }

        spdlog::trace("Received encoded packet");
        packet_count++;

        /* Prepare packet for muxing */
        enc_pkt->stream_index = stream_index;
        av_packet_rescale_ts(enc_pkt,
                            enc_ctx->time_base,
                            output_format_context->streams[stream_index]->time_base);

        /* Mux encoded frame */
        retu = av_interleaved_write_frame(output_format_context, enc_pkt);
        av_packet_free(&enc_pkt);

        if (retu < 0) {
            spdlog::error("Error writing packet: {}", av_err2str(retu));
            return retu;
        }
    }

    spdlog::trace("Finished encoding output frame ({} packets)", packet_count);

    // Set got_frame to indicate whether we produced any packets
    if (got_frame) {
        *got_frame = (packet_count > 0) ? 1 : 0;
    }

    return 0;
}

int video::filter_encode_write_frame(AVFrame *fr, unsigned int stream_index) {
    int retu;
    AVFrame *filt_frame;

    /* push the decoded fr into the filtergraph */
    retu = av_buffersrc_add_frame_flags(filter_ctx[stream_index].buffersrc_ctx,
                                        fr, 0);
    if (retu < 0) {
        spdlog::error("Error while feeding the filtergraph");
        return retu;
    }

    /* pull filtered frames from the filtergraph */
    while (true) {
        filt_frame = av_frame_alloc();
        if (!filt_frame) {
            retu = AVERROR(ENOMEM);
            break;
        }
        retu = av_buffersink_get_frame(filter_ctx[stream_index].buffersink_ctx,
                                       filt_frame);
        if (retu < 0) {
            /* if no more frames for output - returns AVERROR(EAGAIN)
             * if flushed and no more frames for output - returns AVERROR_EOF
             * rewrite retcode to 0 to show it as normal procedure completion
             */
            if (retu == AVERROR(EAGAIN) || retu == AVERROR_EOF) {
                retu = 0;
            }
            av_frame_free(&filt_frame);
            break;
        }

        // Preserve pict_type from decoder for proper I-frame encoding
        // (Required for steganography LSB data integrity - do not reset to NONE)
        retu = encode_write_frame(filt_frame, stream_index, nullptr);
        if (retu < 0) {
            spdlog::error("Error encoding write frame: {}", av_err2str(retu));
            break;
        }
    }

    return retu;
}

int video::flush_encoder(unsigned int stream_index) {
    int retu;
    int got_frame;

    if (!(stream_ctx[stream_index].enc_ctx->codec->capabilities & AV_CODEC_CAP_DELAY)) {
        return 0;
    }

    while (true) {
        spdlog::trace("Flushing stream #{} encoder", stream_index);
        retu = encode_write_frame(nullptr, stream_index, &got_frame);
        if (retu < 0) {
            break;
        }
        if (!got_frame) {
            return 0;
        }
    }
    return retu;
}

int video::write_subtitle_file() {
    av_log_set_level(AV_LOG_QUIET);
    int retu;
    enum AVMediaType type;
    unsigned int stream_index;
    unsigned int i;

    if (this->method == steg_method::robust) {
        // payload = [1 byte: name length][file name][file contents]
        const boost::filesystem::path sub_path = this->subtitle_file->get_path();
        std::ifstream in(sub_path.string(), std::ios::binary);
        if (!in) {
            spdlog::error("Cannot read subtitle file {}", sub_path.string());
            return -1;
        }
        std::vector<uint8_t> payload;
        std::string name = sub_path.filename().string().substr(0, 255);
        payload.push_back(static_cast<uint8_t>(name.size()));
        payload.insert(payload.end(), name.begin(), name.end());
        payload.insert(payload.end(), std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        try {
            this->wm_embedder = std::make_unique<wm::embedder>(payload, this->wm_params);
        } catch (const std::exception &e) {
            spdlog::error("Cannot embed this subtitle with the robust method: {}", e.what());
            return -1;
        }
        spdlog::info("Robust method: {} bytes -> {} coded bytes, one repetition every {} frames",
                     payload.size(), this->wm_embedder->stream_bytes(), this->wm_embedder->cycle_frames());
    }

    retu = open_input_file();
    if (retu < 0) {
        spdlog::error("Cannot open input file");
        return retu;
    }

    if (this->wm_embedder) {
        // refuse to write a watermark that can never be read back: the video must hold at least one full cycle
        const int vs = av_find_best_stream(input_format_context, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
        if (vs >= 0) {
            const AVStream *st = input_format_context->streams[vs];
            const AVRational fps = st->avg_frame_rate.num > 0 ? st->avg_frame_rate : st->r_frame_rate;
            int64_t frames = st->nb_frames;
            if (frames <= 0 && fps.num > 0 && st->duration > 0 && st->duration != AV_NOPTS_VALUE) {
                frames = av_rescale_q(st->duration, st->time_base, av_inv_q(fps));
            }
            if (frames <= 0 && fps.num > 0 && input_format_context->duration > 0) {
                frames = av_rescale(input_format_context->duration, fps.num, static_cast<int64_t>(fps.den) * AV_TIME_BASE);
            }
            const int64_t needed = static_cast<int64_t>(this->wm_embedder->cycle_frames());
            if (frames > 0 && frames < needed) {
                spdlog::error("This video is too short for the robust method: it has about {} frames but this subtitle "
                              "needs at least {} ({:.1f} s at {:.2f} fps). Use a longer video, a smaller subtitle, "
                              "or the lsb method.",
                              frames, needed, fps.num > 0 ? needed * fps.den / static_cast<double>(fps.num) : 0.0,
                              fps.den > 0 ? fps.num / static_cast<double>(fps.den) : 0.0);
                end(0);   // release everything quietly; the error above is the useful message
                return -1;
            }
        }
    }

    retu = open_output_file();

    if (retu < 0) {
        spdlog::error("Cannot open output file: {}", av_err2str(retu));
        return retu;
    }

    retu = init_filters();
    if (retu < 0) {
        spdlog::error("Couldn't init filters");
        return retu;
    }

    bool first = true;
    /* read all packets */
    while (true) {
        if ((retu = av_read_frame(input_format_context, &packet)) < 0) {
            break;
        }

        stream_index = static_cast<unsigned int>(packet.stream_index);
        type = input_format_context->streams[packet.stream_index]->codecpar->codec_type;
        spdlog::trace("Demuxer gave frame of stream_index {}", stream_index);

        if (filter_ctx[stream_index].filter_graph) {
            spdlog::trace("Going to re-encode & filter the frame");

            av_packet_rescale_ts(&packet,
                                 input_format_context->streams[stream_index]->time_base,
                                 stream_ctx[stream_index].dec_ctx->time_base);

            /* Send packet to decoder */
            retu = avcodec_send_packet(stream_ctx[stream_index].dec_ctx, &packet);
            if (retu < 0) {
                spdlog::error("Error sending packet to decoder: {}", av_err2str(retu));
                break;
            }

            /* Receive all available frames from decoder */
            while (retu >= 0) {
                frame = av_frame_alloc();
                if (!frame) {
                    retu = AVERROR(ENOMEM);
                    break;
                }

                retu = avcodec_receive_frame(stream_ctx[stream_index].dec_ctx, frame);

                if (retu == AVERROR(EAGAIN) || retu == AVERROR_EOF) {
                    av_frame_free(&frame);
                    break;
                } else if (retu < 0) {
                    av_frame_free(&frame);
                    spdlog::error("Error receiving frame from decoder: {}", av_err2str(retu));
                    break;
                }

                /* Process the decoded frame */
                // Use best_effort_timestamp if available, otherwise generate PTS from frame number
                if (frame->best_effort_timestamp != AV_NOPTS_VALUE) {
                    frame->pts = frame->best_effort_timestamp;
                } else {
                    // Generate PTS based on frame number for streams without timestamps
                    // Use a per-stream frame counter stored in stream_ctx
                    frame->pts = stream_ctx[stream_index].frame_count++;
                }
                if (first) {
                    if (this->method == steg_method::lsb) {
                        this->generate_frame_headers(frame);
                    }
                    first = false;
                }

                retu = filter_encode_write_frame(frame, stream_index);
                av_frame_free(&frame);

                if (retu < 0) {
                    spdlog::error("Error occurred during write: {}", av_err2str(retu));
                    return end(retu);
                }
            }

            /* Reset retu if we exited due to EAGAIN (normal) */
            if (retu == AVERROR(EAGAIN)) {
                retu = 0;
            }

            if (retu < 0 && retu != AVERROR_EOF) {
                break;
            }
        } else {
            /* remux this frame without reencoding */
            av_packet_rescale_ts(&packet,
                                 this->input_format_context->streams[stream_index]->time_base,
                                 this->output_format_context->streams[stream_index]->time_base);

            retu = av_interleaved_write_frame(this->output_format_context, &packet);
            if (retu < 0) {
                spdlog::error("Error occurred during write: {}", av_err2str(retu));
                return end(retu);
            }
        }
        av_packet_unref(&packet);
    }

    /* flush filters and encoders */
    for (i = 0; i < input_format_context->nb_streams; i++) {
        /* flush filter */
        if (!filter_ctx[i].filter_graph)
            continue;
        retu = filter_encode_write_frame(nullptr, i);
        if (retu < 0) {
            spdlog::error("Flushing filter failed");
            return end(retu);
        }

        /* flush encoder */
        retu = flush_encoder(i);
        if (retu < 0) {
            spdlog::error("Flushing encoder failed");
            return end(retu);
        }
    }

    av_write_trailer(output_format_context);

    return end(retu);
}

int video::read_subtitle_file() {
    if (!checked_header) {
        spdlog::error("Must call has_steg_file() first");
        return -234;
    }

    spdlog::debug("Reading from the file properly and outputing here: {}", this->subtitle_file->get_path().c_str());
    this->init_read();

    while (this->no_of_frames > 0 && av_read_frame(format, pkt) >= 0) {
        if (pkt->stream_index == video_stream) {
            ret = avcodec_send_packet(context, pkt);

            if (ret < 0) {
                spdlog::error("Error sending a packet to the decoder.");
                return -1;
            }

            while (ret >= 0) {
                ret = avcodec_receive_frame(context, picture);
                if (picture->pict_type != AV_PICTURE_TYPE_I) {
                    break;
                }
                spdlog::debug("pict type = {}", av_get_picture_type_char(picture->pict_type));
                if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) {
                    spdlog::error("Failed to receive frame from packet");
                    break;
                }
                if (ret >= 0) {
                    this->read_x = 0;
                    this->read_y = 0;
                    spdlog::debug("Finding a frame_header from frame: {}, {}", this->read_x, this->read_y);
                    frame_header *h = read_steg_header(picture);
                    if (h != nullptr) {
                        auto no_of_chars = (h->char_data / this->no_of_bits_in_char) / block_size;
                        spdlog::debug("No of chars: {}", no_of_chars);
                        for (; no_of_chars > 0; --no_of_chars) {
                            char c = this->read_char_from_frame(picture);
                            if (c == '\n') {
                                this->subtitle_file->write_line(character_vector);
                                spdlog::trace("No of chars: {}", no_of_chars);
                                character_vector.clear();
                            } else {
                                spdlog::trace("'{}'", c);
                                character_vector.push_back(c);
                            }
                        }
                        spdlog::debug("Finished with frame: {}, {}, {}", no_of_chars, this->read_x, this->read_y);
                        --this->no_of_frames;
                    }
                    av_frame_unref(frame);
                }
            }
        }
        av_packet_unref(pkt);
    }
    this->subtitle_file->write_line(character_vector);
    fclose(f);

    av_parser_close(parser);
    avcodec_free_context(&context);
    av_frame_free(&picture);
    av_packet_free(&pkt);

    return 0;
}

bool video::has_steg_file() {
    this->init_read();
    spdlog::debug("Reset read positions to 0");
    this->read_x = 0;
    this->read_y = 0;

    bool has_header = false;
    while (av_read_frame(format, pkt) >= 0) {
        if (pkt->stream_index == video_stream) {
            ret = avcodec_send_packet(context, pkt);

            if (ret < 0) {
                spdlog::error("Error sending a packet to the decoder.");
                exit(-1);
            }

            while (ret >= 0) {
                ret = avcodec_receive_frame(context, picture);
                if (picture->pict_type != AV_PICTURE_TYPE_I) {
                    break;
                }
                spdlog::trace("pict type = {}", av_get_picture_type_char(picture->pict_type));
                if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) {
                    spdlog::debug("Failed to receive frame from packet: {}", av_err2str(ret));
                    break;
                }
                if (ret >= 0) {
                    spdlog::debug("Finding a frame_header from frame: {}, {}", this->read_x, this->read_y);
                    frame_header *h = this->read_steg_header(picture);
                    if (h != nullptr) {
                        spdlog::debug("Setting frame_header: {}", h->to_string());
                        spdlog::debug("Checking if subtitle file exists");
                        if(this->subtitle_file == nullptr) {
                            boost::filesystem::path output_sub = this->input_file_path.parent_path();
                            output_sub /= boost::filesystem::path(h->filename);
                            spdlog::debug("New path for subtitle file: {}", output_sub.c_str());
                            this->subtitle_file = new subtitle(output_sub, RW::WRITE);
                        }

                        this->no_of_frames = (int) h->total_frames;
                        spdlog::debug("Has header = true");
                        has_header = true;
                    } else {
                        this->no_of_frames = 0;
                        has_header = false;
                    }
                    av_frame_unref(frame);
                    goto end;
                }
            }
        }
        av_packet_unref(pkt);
    }
    end:
    fclose(f);

    av_parser_close(parser);
    avcodec_free_context(&context);
    av_frame_free(&picture);
    av_packet_free(&pkt);

    this->checked_header = true;
    return has_header;
}

int video::init_read() {
    spdlog::debug("Allocating packet on startup");
    pkt = av_packet_alloc();

    if (!pkt) {
        spdlog::error("Packet not allocated");
        return -1;
    }

    context = nullptr;
    format = avformat_alloc_context();
    spdlog::debug("Opening input '{}' in libav", this->input_file_path.generic_string());
    ret = avformat_open_input(&format, this->input_file_path.c_str(), nullptr, nullptr);

    if (ret != 0) {
        spdlog::error("Couldn't open video file: {} {}", input_file_path.generic_string(), av_err2str(ret));
        return -1;
    }

    spdlog::debug("Finding stream information about the file");
    ret = avformat_find_stream_info(format, nullptr);

    if (ret < 0) {
        spdlog::error("Wasn't able to generate stream information for file: {} ", input_file_path.generic_string());
        return -1;
    }

    video_stream = -1337;

    for (unsigned int i = 0; i < format->nb_streams; i++) {
        auto codecType = format->streams[i]->codecpar->codec_type;

        if (codecType == AVMEDIA_TYPE_VIDEO) {
            video_stream = i;
            break;
        }
    }

    if (video_stream == -1337) {
        spdlog::error("This file doesn't contain a video stream: ", input_file_path.generic_string());
        return -1;
    }

    spdlog::debug("Finding the decoder for the video file");
    codec = avcodec_find_decoder(format->streams[video_stream]->codecpar->codec_id);
    spdlog::debug("Initialising a parser with the codec: {}", codec->name);
    parser = av_parser_init(codec->id);

    if (!parser) {
        spdlog::error("Parser doesn't exist for {}", static_cast<int>(codec->id));
        return -1;
    }

    spdlog::debug("Allocating memory for the video codex context");
    context = avcodec_alloc_context3(codec);
    if (!context) {
        spdlog::error("Could not allocate video codec context");
        return -1;
    }

    spdlog::debug("Convert parameters to context");
    ret = avcodec_parameters_to_context(context, format->streams[video_stream]->codecpar);

    if (ret < 0) {
        spdlog::error("Failed to copy codec params to codec context");
        return -1;
    }

    spdlog::debug("Open the codec");
    ret = avcodec_open2(context, codec, nullptr);
    if (ret < 0) {
        spdlog::error("Could not open codec");
        return -1;
    }

    spdlog::debug("Open the input file: '{}'", input_file_path.generic_string());
    f = fopen(input_file_path.c_str(), "rb");

    if (!f) {
        spdlog::error("Could not open file: ", input_file_path.generic_string());
        return -1;
    }

    spdlog::debug("Allocate memory for the frames");
    picture = av_frame_alloc();

    if (!picture) {
        spdlog::error("Could not allocate video frame");
        exit(-1);
    }

    return 0;
}

namespace {
    // Write a whole file. With `exclusive` the file is created atomically and the call fails with err == "exists"
    // if something is already there (no check-then-open race); otherwise an existing file is truncated.
    bool write_whole_file(const std::string &path, const uint8_t *data, size_t n, bool exclusive, std::string &err) {
        const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC | (exclusive ? O_EXCL : O_TRUNC), 0644);
        if (fd < 0) {
            err = (exclusive && errno == EEXIST) ? "exists" : std::strerror(errno);
            return false;
        }
        // With O_EXCL we created this file ourselves, so on failure remove the partial result: left behind, it would
        // make the next run report "already exists" for a file that is incomplete.
        auto abandon = [&]() {
            if (exclusive) ::unlink(path.c_str());
        };
        size_t off = 0;
        while (off < n) {
            const ssize_t w = ::write(fd, data + off, n - off);
            if (w < 0) {
                if (errno == EINTR) continue;
                err = std::strerror(errno);
                ::close(fd);
                abandon();
                return false;
            }
            off += static_cast<size_t>(w);
        }
        if (::close(fd) != 0) {   // close can report a deferred write error
            err = std::strerror(errno);
            abandon();
            return false;
        }
        return true;
    }
}

int video::read_subtitle_robust() {
    AVFormatContext *fmt = nullptr;
    AVCodecContext *dec_ctx = nullptr;
    AVPacket *rpkt = av_packet_alloc();
    AVFrame *rframe = av_frame_alloc();
    int retu = 0;
    int stream_idx = -1;

    auto cleanup = [&]() {
        av_packet_free(&rpkt);
        av_frame_free(&rframe);
        avcodec_free_context(&dec_ctx);
        avformat_close_input(&fmt);
    };

    retu = avformat_open_input(&fmt, this->input_file_path.c_str(), nullptr, nullptr);
    if (retu < 0) {
        spdlog::error("Cannot open {}: {}", this->input_file_path.string(), av_err2str(retu));
        cleanup();
        return retu;
    }
    retu = avformat_find_stream_info(fmt, nullptr);
    if (retu < 0) {
        spdlog::error("Cannot read stream info: {}", av_err2str(retu));
        cleanup();
        return retu;
    }
    const AVCodec *codec = nullptr;
    stream_idx = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, &codec, 0);
    if (stream_idx < 0 || !codec) {
        spdlog::error("No video stream found");
        cleanup();
        return -1;
    }
    dec_ctx = avcodec_alloc_context3(codec);
    avcodec_parameters_to_context(dec_ctx, fmt->streams[stream_idx]->codecpar);
    retu = avcodec_open2(dec_ctx, codec, nullptr);
    if (retu < 0) {
        spdlog::error("Cannot open the decoder: {}", av_err2str(retu));
        cleanup();
        return retu;
    }

    wm::decoder decoder(this->wm_params);
    int64_t frames = 0;
    bool bad_format = false;

    auto feed = [&](AVFrame *f) {
        const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(static_cast<AVPixelFormat>(f->format));
        if (!desc || (desc->flags & (AV_PIX_FMT_FLAG_BITSTREAM | AV_PIX_FMT_FLAG_HWACCEL | AV_PIX_FMT_FLAG_PAL)) ||
            desc->comp[0].depth != 8 || desc->comp[0].plane != 0 || desc->comp[0].step != 1) {
            bad_format = true;
            return;
        }
        decoder.add_frame(f->data[0], f->linesize[0], f->width, f->height);
        ++frames;
    };

    // read, decode, feed; a null packet at the end drains the decoder
    bool draining = false;
    while (!bad_format) {
        if (!draining) {
            retu = av_read_frame(fmt, rpkt);
            if (retu == AVERROR_EOF) {
                draining = true;
                avcodec_send_packet(dec_ctx, nullptr);
            } else if (retu < 0) {
                spdlog::error("Error reading the video (truncated or unreadable file?): {}", av_err2str(retu));
                cleanup();
                return retu;
            } else if (rpkt->stream_index != stream_idx) {
                av_packet_unref(rpkt);
                continue;
            } else {
                retu = avcodec_send_packet(dec_ctx, rpkt);
                av_packet_unref(rpkt);
                if (retu < 0) {
                    spdlog::error("Error sending a packet to the decoder: {}", av_err2str(retu));
                    break;
                }
            }
        }
        while (true) {
            int r = avcodec_receive_frame(dec_ctx, rframe);
            if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) break;
            if (r < 0) {
                spdlog::error("Error decoding a frame: {}", av_err2str(r));
                bad_format = true;
                break;
            }
            try {
                feed(rframe);
            } catch (const std::exception &e) {
                spdlog::error("{}", e.what());
                bad_format = true;
            }
            av_frame_unref(rframe);
            if (frames % 500 == 0) spdlog::debug("Decoded {} frames (locked: {})", frames, decoder.locked());
        }
        if (draining) break;
    }
    cleanup();

    if (bad_format) {
        spdlog::error("The robust method needs an 8-bit planar YUV or grey video");
        return -1;
    }

    wm::decode_result result = decoder.finish();
    spdlog::debug("Robust decode: {} frames, phase offset {}, lock ratio {:.2f}, best sync {:.2f}, {} candidates, "
                  "min copies {}, RS corrected {} bytes, erased {}",
                  result.frames, result.frame_offset, result.lock_ratio, result.best_sync, result.candidates,
                  result.min_copies, result.rs_corrected, result.rs_erased);
    if (!result.ok) {
        spdlog::error("No robust subtitle recovered: {}", result.reason);
        return -2;
    }

    const std::vector<uint8_t> &payload = result.payload;
    if (payload.empty() || payload.size() < static_cast<size_t>(1 + payload[0])) {
        spdlog::error("Recovered data is not a lodge subtitle payload");
        return -3;
    }
    std::string name(payload.begin() + 1, payload.begin() + 1 + payload[0]);
    boost::filesystem::path out_path;
    const bool derived = (this->subtitle_file == nullptr);
    if (!derived) {
        out_path = this->subtitle_file->get_path();
    } else {
        // never let the embedded name escape the video's directory
        out_path = this->input_file_path.parent_path() / boost::filesystem::path(name).filename();
    }
    std::string err;
    const uint8_t *content = payload.data() + 1 + payload[0];
    const size_t content_len = payload.size() - 1 - payload[0];
    // a name taken from the video is never allowed to replace an existing file; an explicit -o is the user's choice
    if (!write_whole_file(out_path.string(), content, content_len, derived, err)) {
        if (derived && err == "exists") {
            spdlog::error("{} already exists and would be overwritten; pass -o to choose an output file",
                          out_path.string());
            return -5;
        }
        spdlog::error("Cannot write {}: {}", out_path.string(), err);
        return -4;
    }
    if (derived) {
        // the file now exists, so a read-mode object (which never truncates) can describe it to the caller
        this->subtitle_file = new subtitle(out_path, RW::READ);
    }
    return 0;
}
