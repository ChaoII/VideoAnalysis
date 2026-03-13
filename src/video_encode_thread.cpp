#include "video_encode_thread.h"

extern "C" {
#include <libswscale/swscale.h>
#include <libavutil/time.h>
}

VideoEncode::VideoEncode(const EncodeParameter& parameter, FrameQueue* queue)
    : parameter_(parameter), queue_(queue) {
    // 注册所有编解码器和格式
    avformat_network_init();

    // 初始化硬件设备
    if (parameter_.hw_accel.find("nvenc") != std::string::npos ||
        parameter_.hw_accel.find("cuda") != std::string::npos) {
        int ret = init_hw_device();
        if (ret < 0) {
            std::cerr << "[Encode] Failed to initialize hardware device, falling back to software" << std::endl;
        }
    }
}

VideoEncode::~VideoEncode() {
    stop();

    if (video_codec_context_) {
        avcodec_free_context(&video_codec_context_);
    }
    if (output_format_context_) {
        if (output_format_context_->pb) {
            avio_closep(&output_format_context_->pb);
        }
        avformat_free_context(output_format_context_);
    }
    if (parameter_.hw_device_ctx) {
        av_buffer_unref(&parameter_.hw_device_ctx);
    }
}

int VideoEncode::init_hw_device() {
    int ret = av_hwdevice_ctx_create(&parameter_.hw_device_ctx,
                                     AV_HWDEVICE_TYPE_CUDA,
                                     nullptr, nullptr, 0);
    if (ret < 0) {
        std::cerr << "[Encode] Failed to create CUDA device context: " + get_av_error(ret) << std::endl;
        // 尝试其他硬件设备类型
        ret = av_hwdevice_ctx_create(&parameter_.hw_device_ctx,
                                     AV_HWDEVICE_TYPE_D3D11VA,
                                     nullptr, nullptr, 0);
        if (ret < 0) {
            std::cerr << "[Encode] Failed to create D3D11VA device context: " + get_av_error(ret) << std::endl;
        }
    }
    return ret;
}

int VideoEncode::set_encoder(const AVCodec** encoder) const {
    if (parameter_.hw_accel == "none") {
        *encoder = avcodec_find_encoder(AV_CODEC_ID_H264);
    }
    else if (parameter_.hw_accel == "h264_nvenc" ||
        parameter_.hw_accel == "nvenc" ||
        parameter_.hw_accel == "cuda") {
        *encoder = avcodec_find_encoder_by_name("h264_nvenc");
        if (!*encoder) {
            *encoder = avcodec_find_encoder_by_name("nvenc_h264");
        }
        if (!*encoder) {
            std::cerr << "[Encode] h264_nvenc not found, trying software encoder" << std::endl;
            *encoder = avcodec_find_encoder(AV_CODEC_ID_H264);
        }
    }
    else if (parameter_.hw_accel == "h264_qsv") {
        *encoder = avcodec_find_encoder_by_name("h264_qsv");
    }
    else if (parameter_.hw_accel == "h264_videotoolbox") {
        *encoder = avcodec_find_encoder_by_name("h264_videotoolbox");
    }
    else {
        *encoder = avcodec_find_encoder_by_name(parameter_.hw_accel.c_str());
    }

    if (!*encoder) {
        std::cerr << "[Encode] Can't find encoder: " + parameter_.hw_accel << std::endl;
        return -1;
    }

    std::cout << "[Encode] Using encoder: " + std::string((*encoder)->long_name) << std::endl;
    std::cout << "[Encode] Target bitrate: " << parameter_.bit_rate << " bps (" << (parameter_.bit_rate / 1000000.0) << " Mbps)" << std::endl;
    return 0;
}

void VideoEncode::initial_av_options(AVDictionary** options) {
    // 默认参数
    av_dict_set(options, "preset", "fast", 0);

    // 根据编码器设置特定参数
    if (parameter_.hw_accel.find("nvenc") != std::string::npos) {
        // NVIDIA NVENC 编码器参数 - 优化为极低延迟模式
        av_dict_set(options, "preset", "fast", 0);
        av_dict_set(options, "tune", "ull", 0);
        av_dict_set(options, "rc", "cbr", 0);
        av_dict_set(options, "zerolatency", "1", 0);
        av_dict_set(options, "delay", "0", 0);
        av_dict_set(options, "forced-idr", "1", 0);
        av_dict_set(options, "gpu", "0", 0);
        av_dict_set(options, "bf", "0", 0);
        av_dict_set(options, "refs", "1", 0);
        av_dict_set(options, "scenecut", "0", 0);
        av_dict_set(options, "lookahead", "0", 0);
        av_dict_set(options, "strict_gop", "1", 0);
    }
    else if (parameter_.hw_accel.find("qsv") != std::string::npos) {
        // Intel QSV 编码器参数
        av_dict_set(options, "preset", "fast", 0);
        av_dict_set(options, "tune", "low_power", 0);
    }
    else if (parameter_.hw_accel.find("videotoolbox") != std::string::npos) {
        // Apple VideoToolbox 编码器参数
        av_dict_set(options, "profile", "baseline", 0);
        av_dict_set(options, "realtime", "true", 0);
    }
    else {
        // 软件编码器参数
        av_dict_set(options, "crf", "23", 0);
        av_dict_set(options, "preset", "ultrafast", 0);
    }

    // 根据输出类型设置参数
    if (is_network_media(parameter_.out_url)) {
        // 网络流参数
        const std::string& url = parameter_.out_url;
        if (url.rfind("rtsp://", 0) == 0) {
            av_dict_set(options, "rtsp_transport", "tcp", 0);
        }
        else if (url.rfind("rtmp://", 0) == 0 || url.rfind("rtmps://", 0) == 0) {
            av_dict_set(options, "rtmp_transport", "tcp", 0);
        }
        av_dict_set(options, "max_delay", "500000", 0);
    }
    else {
        // 文件输出参数
        av_dict_set(options, "movflags", "+faststart", 0);
        av_dict_set(options, "flush_packets", "1", 0);
    }
}

int VideoEncode::open_codec() {
    // 查找编码器
    const AVCodec* encoder = nullptr;
    int ret = set_encoder(&encoder);
    if (ret != 0) {
        std::cerr << "[Encode] Failed to set encoder" << std::endl;
        return AVERROR(ENOMEM);
    }

    // 创建编码器上下文
    video_codec_context_ = avcodec_alloc_context3(encoder);
    if (!video_codec_context_) {
        std::cerr << "[Encode] Failed to allocate codec context" << std::endl;
        return AVERROR(ENOMEM);
    }

    // 配置编码器参数
    video_codec_context_->codec_id = encoder->id;
    video_codec_context_->codec_type = AVMEDIA_TYPE_VIDEO;
    video_codec_context_->bit_rate = parameter_.bit_rate;
    video_codec_context_->width = parameter_.width;
    video_codec_context_->height = parameter_.height;
    video_codec_context_->time_base = {1, parameter_.frame_rate};
    video_codec_context_->framerate = {parameter_.frame_rate, 1};
    video_codec_context_->gop_size = parameter_.gop_size;        // 设置GOP大小，GOP是帧间预测的帧，值越大，质量越好，体积越大。
    video_codec_context_->max_b_frames = parameter_.max_b_frame; // 设置最大B帧数，B帧是帧间预测的帧, 值越大，质量越好，体积越大。
    video_codec_context_->thread_count = parameter_.ffmpeg_thread_nums;
    video_codec_context_->qmin = parameter_.q_min;              // 设置最小量化参数，量化参数越小，质量越好，体积越大。
    video_codec_context_->qmax = parameter_.q_max;              // 设置最大量化参数，量化参数越大，质量越差，体积越小。
    video_codec_context_->flags |= AV_CODEC_FLAG_GLOBAL_HEADER; // 使用全局头，全局头在每个NALU的开始位置，包含NALU的类型、长度等信息。

    // 设置像素格式
    if (parameter_.hw_accel.find("nvenc") != std::string::npos && parameter_.hw_device_ctx) {
        // 查找支持CUDA格式的像素格式
        const AVPixelFormat* p = encoder->pix_fmts;
        AVPixelFormat selected_format = AV_PIX_FMT_NV12;

        if (p) {
            for (; *p != AV_PIX_FMT_NONE; p++) {
                if (*p == AV_PIX_FMT_CUDA) {
                    selected_format = AV_PIX_FMT_CUDA;
                    use_hw_frames_ = true;
                    std::cout << "[Encode] Using CUDA hardware encoding" << std::endl;
                    break;
                }
                else if (*p == AV_PIX_FMT_NV12) {
                    selected_format = AV_PIX_FMT_NV12;
                    break;
                }
                else if (*p == AV_PIX_FMT_YUV420P) {
                    selected_format = AV_PIX_FMT_YUV420P;
                    break;
                }
            }
        }
        video_codec_context_->pix_fmt = selected_format;
        pix_format_ = selected_format;

        // 创建硬件帧上下文
        if (use_hw_frames_ && parameter_.hw_device_ctx) {
            video_codec_context_->hw_frames_ctx = av_hwframe_ctx_alloc(parameter_.hw_device_ctx);
            if (!video_codec_context_->hw_frames_ctx) {
                std::cerr << "[Encode] Failed to create hardware frames context" << std::endl;
                use_hw_frames_ = false;
            }
            else {
                auto* hw_frames_ctx = (AVHWFramesContext*)video_codec_context_->hw_frames_ctx->data;
                hw_frames_ctx->format = AV_PIX_FMT_CUDA;    // 设置硬件帧格式为CUDA
                hw_frames_ctx->sw_format = AV_PIX_FMT_NV12; // 设置软件帧格式为NV12
                hw_frames_ctx->width = parameter_.width;    // 设置硬件帧宽度
                hw_frames_ctx->height = parameter_.height;  // 设置硬件帧高度
                hw_frames_ctx->initial_pool_size = 20;      // 设置硬件帧池大小

                if (av_hwframe_ctx_init(video_codec_context_->hw_frames_ctx) < 0) {
                    std::cerr << "[Encode] Failed to initialize hardware frames context" << std::endl;
                    av_buffer_unref(&video_codec_context_->hw_frames_ctx);
                    use_hw_frames_ = false;
                }
            }
        }
    }
    else {
        // 软件编码
        video_codec_context_->pix_fmt = AV_PIX_FMT_YUV420P;
        pix_format_ = AV_PIX_FMT_YUV420P;
    }

    // 设置编码器选项
    AVDictionary* options = nullptr;
    initial_av_options(&options);

    // 打开编码器
    ret = avcodec_open2(video_codec_context_, encoder, &options);
    if (options) {
        av_dict_free(&options);
    }
    if (ret < 0) {
        std::cerr << "[Encode] Failed to open codec: " + get_av_error(ret) << std::endl;
        return ret;
    }
    const char* format_name = nullptr;

    if (parameter_.out_url.find("rtsp://") == 0) {
        format_name = "rtsp"; // 显式指定格式为 rtsp
        std::cout << "[Encode] Forcing output format to 'rtsp' for URL: " << parameter_.out_url << std::endl;
        // RTSP 推流默认开启帧率控制
        if (parameter_.enable_frame_rate_control) {
            std::cout << "[Encode] Frame rate control enabled for RTSP streaming" << std::endl;
        }
    }
    // 如果有其他没有后缀的协议，也可以在这里添加，例如 rtmp
    else if (parameter_.out_url.find("rtmp://") == 0) {
        format_name = "flv"; // RTMP 通常使用 flv 封装
        std::cout << "[Encode] Forcing output format to 'flv' for RTMP URL" << std::endl;
        // RTMP 推流默认开启帧率控制
        if (parameter_.enable_frame_rate_control) {
            std::cout << "[Encode] Frame rate control enabled for RTMP streaming" << std::endl;
        }
    }
    else {
        // 文件输出默认关闭帧率控制，以最快速度编码
        if (parameter_.enable_frame_rate_control) {
            parameter_.enable_frame_rate_control = false;
            std::cout << "[Encode] Frame rate control disabled for file output (faster encoding)" << std::endl;
        }
    }

    // 创建输出格式上下文
    ret = avformat_alloc_output_context2(&output_format_context_,
                                         nullptr,
                                         format_name,
                                         parameter_.out_url.c_str());
    if (ret < 0) {
        std::cerr << "[Encode] Failed to allocate output context: " + get_av_error(ret) << std::endl;
        return ret;
    }

    // --- 低延迟/抗卡顿：关闭mux预缓冲 ---
    if (is_network_media(parameter_.out_url)) {
        av_opt_set_double(output_format_context_, "muxdelay", 0.0, 0);
        av_opt_set_double(output_format_context_, "muxpreload", 0.0, 0);
    }

    // 尽快flush包，减少积压
    output_format_context_->flags |= AVFMT_FLAG_FLUSH_PACKETS;

    // 创建输出流
    out_av_stream_ = avformat_new_stream(output_format_context_, nullptr);
    if (!out_av_stream_) {
        std::cerr << "[Encode] Failed to create output stream" << std::endl;
        return AVERROR(ENOMEM);
    }

    // 复制编码器参数到流
    ret = avcodec_parameters_from_context(out_av_stream_->codecpar, video_codec_context_);
    if (ret < 0) {
        std::cerr << "[Encode] Failed to copy codec parameters: " + get_av_error(ret) << std::endl;
        return ret;
    }

    out_av_stream_->time_base = video_codec_context_->time_base;
    out_av_stream_->avg_frame_rate = video_codec_context_->framerate;

    // 打开输出文件
    if (!(output_format_context_->oformat->flags & AVFMT_NOFILE)) {
        AVDictionary* io_opts = nullptr;
        if (is_network_media(parameter_.out_url)) {
            const std::string& url = parameter_.out_url;
            if (url.rfind("rtsp://", 0) == 0) {
                av_dict_set(&io_opts, "rtsp_transport", "tcp", 0);
            }
            else if (url.rfind("rtmp://", 0) == 0 || url.rfind("rtmps://", 0) == 0) {
                av_dict_set(&io_opts, "rtmp_transport", "tcp", 0);
            }
            av_dict_set(&io_opts, "buffer_size", "2048000", 0);
            av_dict_set(&io_opts, "max_delay", "0", 0);
        }

        ret = avio_open2(&output_format_context_->pb, parameter_.out_url.c_str(), AVIO_FLAG_WRITE, nullptr, &io_opts);
        if (io_opts) {
            av_dict_free(&io_opts);
        }
        if (ret < 0) {
            std::cerr << "[Encode] Failed to open output file: " + parameter_.out_url + " error: " + get_av_error(ret)
                <<std::endl;
            return ret;
        }
    }


    // 写入文件头
    ret = avformat_write_header(output_format_context_, nullptr);
    if (ret < 0) {
        std::cerr << "[Encode] Failed to write header: " + get_av_error(ret) << std::endl;
        return ret;
    }

    std::cerr << "[Encode] Codec opened successfully: " + std::string(encoder->long_name) +
        " format: " + std::to_string(pix_format_) << std::endl;
    return 0;
}

int VideoEncode::transfer_frame_to_encoder(AVFrame* src_frame, AVFrame** dst_frame) {
    int ret = 0;

    // 分配目标帧
    *dst_frame = av_frame_alloc();
    if (!*dst_frame) {
        std::cerr << "[Encode] Failed to allocate frame" << std::endl;
        return AVERROR(ENOMEM);
    }

    // 设置目标帧参数
    (*dst_frame)->width = video_codec_context_->width;
    (*dst_frame)->height = video_codec_context_->height;
    (*dst_frame)->format = video_codec_context_->pix_fmt;
    (*dst_frame)->pts = src_frame->pts;

    // 分配目标帧缓冲区
    ret = av_frame_get_buffer(*dst_frame, 0);
    if (ret < 0) {
        std::cerr << "[Encode] Failed to allocate target frame buffer: " + get_av_error(ret) << std::endl;
        av_frame_free(dst_frame);
        return ret;
    }

    // 处理CUDA帧
    if (src_frame->format == AV_PIX_FMT_CUDA) {
        // 创建临时系统内存帧
        AVFrame* temp_frame = av_frame_alloc();
        if (!temp_frame) {
            std::cerr << "[Encode] Failed to allocate temp frame" << std::endl;
            av_frame_free(dst_frame);
            return AVERROR(ENOMEM);
        }

        // CUDA帧通常对应NV12格式
        temp_frame->width = src_frame->width;
        temp_frame->height = src_frame->height;
        temp_frame->format = AV_PIX_FMT_NV12;

        ret = av_frame_get_buffer(temp_frame, 0);
        if (ret < 0) {
            std::cerr << "[Encode] Failed to allocate temp frame buffer: " + get_av_error(ret) << std::endl;
            av_frame_free(&temp_frame);
            av_frame_free(dst_frame);
            return ret;
        }

        // 从CUDA下载到系统内存
        ret = av_hwframe_transfer_data(temp_frame, src_frame, 0);
        if (ret < 0) {
            std::cerr << "[Encode] Failed to transfer CUDA frame: " + get_av_error(ret) << std::endl;
            av_frame_free(&temp_frame);
            av_frame_free(dst_frame);
            return ret;
        }

        // 如果格式已经是NV12，直接复制
        if (video_codec_context_->pix_fmt == AV_PIX_FMT_NV12) {
            ret = av_frame_copy(*dst_frame, temp_frame);
        }
        else {
            // 转换到目标格式
            SwsContext* sws_ctx = sws_getContext(
                temp_frame->width,
                temp_frame->height,
                AV_PIX_FMT_NV12,
                video_codec_context_->width,
                video_codec_context_->height,
                video_codec_context_->pix_fmt,
                SWS_BILINEAR, nullptr, nullptr, nullptr);

            if (!sws_ctx) {
                std::cerr << "[Encode] Failed to create SwsContext" << std::endl;
                av_frame_free(&temp_frame);
                av_frame_free(dst_frame);
                return AVERROR(EINVAL);
            }

            ret = sws_scale(sws_ctx,
                            temp_frame->data, temp_frame->linesize, 0, temp_frame->height,
                            (*dst_frame)->data, (*dst_frame)->linesize);

            sws_freeContext(sws_ctx);
        }

        av_frame_free(&temp_frame);
    }
    else {
        // 已经是系统内存帧
        SwsContext* sws_ctx = sws_getContext(
            src_frame->width, src_frame->height, (AVPixelFormat)src_frame->format,
            video_codec_context_->width, video_codec_context_->height, video_codec_context_->pix_fmt,
            SWS_BILINEAR, nullptr, nullptr, nullptr);

        if (!sws_ctx) {
            std::cerr << "[Encode] Failed to create SwsContext" << std::endl;
            av_frame_free(dst_frame);
            return AVERROR(EINVAL);
        }

        ret = sws_scale(sws_ctx,
                        src_frame->data, src_frame->linesize, 0, src_frame->height,
                        (*dst_frame)->data, (*dst_frame)->linesize);

        sws_freeContext(sws_ctx);
    }

    if (ret < 0) {
        std::cerr << "[Encode] Failed to process frame: " + get_av_error(ret) << std::endl;
        av_frame_free(dst_frame);
        return ret;
    }

    return 0;
}

int VideoEncode::encode() {
    AVPacket* packet = av_packet_alloc();
    if (!packet) {
        std::cerr << "[Encode] Failed to allocate packet" << std::endl;
        return AVERROR(ENOMEM);
    }

    int64_t pts = 0;
    const int fps = parameter_.frame_rate;
    const auto start_wall = std::chrono::steady_clock::now();

    while (!stop_signal_) {
        // 从队列获取帧
        AVFrame* src_frame = queue_->pop();
        if (!src_frame) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }

        // 帧率控制：用墙钟匀速出帧，避免“突发写包”引发播放器周期性卡顿
        // 如果编码/推流跟不上（已经落后），不强行补睡眠，直接继续尽快发送
        if (parameter_.enable_frame_rate_control && fps > 0) {
            const auto due = start_wall + std::chrono::microseconds((pts * 1000000) / fps);
            const auto now = std::chrono::steady_clock::now();
            if (due > now) {
                std::this_thread::sleep_until(due);
            }
        }

        // 转换帧格式
        AVFrame* dst_frame = nullptr;
        int ret = transfer_frame_to_encoder(src_frame, &dst_frame);
        av_frame_free(&src_frame);

        if (ret < 0 || !dst_frame) {
            std::cerr << "[Encode] Failed to transfer frame to encoder" << std::endl;
            continue;
        }

        // 设置PTS：与编码器 time_base(1/fps) 对齐
        dst_frame->pts = pts++;
        dst_frame->pict_type = AV_PICTURE_TYPE_NONE;

        // 发送帧到编码器
        ret = avcodec_send_frame(video_codec_context_, dst_frame);
        av_frame_free(&dst_frame);

        if (ret < 0) {
            if (ret == AVERROR(EAGAIN)) {
                // 编码器需要更多包
            }
            else if (ret == AVERROR_EOF) {
                std::cerr << "[Encode] Encoder EOF" << std::endl;
                break;
            }
            else {
                std::cerr << "[Encode] Failed to send frame to encoder: " + get_av_error(ret) << std::endl;
                continue;
            }
        }

        // 立即接收编码后的包，不要等待
        while (true) {
            ret = avcodec_receive_packet(video_codec_context_, packet);
            if (ret == AVERROR(EAGAIN)) {
                // 没有更多包，跳出内循环继续获取下一帧
                break;
            }
            else if (ret == AVERROR_EOF) {
                std::cerr << "[Encode] Encoder EOF" << std::endl;
                break;
            }
            else if (ret < 0) {
                std::cerr << "[Encode] Error during encoding: " + get_av_error(ret) << std::endl;
                break;
            }

            // 设置包的时间戳
            av_packet_rescale_ts(packet, video_codec_context_->time_base, out_av_stream_->time_base);
            packet->stream_index = out_av_stream_->index;

            // 写包：RTSP 单路视频也建议用 interleaved，时间戳处理更稳
            ret = av_interleaved_write_frame(output_format_context_, packet);
            if (ret < 0) {
                std::cerr << "[Encode] Error writing packet: " + get_av_error(ret) << std::endl;
            }

            av_packet_unref(packet);
        }
    }

    // 刷新编码器
    avcodec_send_frame(video_codec_context_, nullptr);
    while (true) {
        int ret = avcodec_receive_packet(video_codec_context_, packet);
        if (ret == AVERROR_EOF) {
            break;
        }
        else if (ret < 0) {
            break;
        }

        av_packet_rescale_ts(packet, video_codec_context_->time_base, out_av_stream_->time_base);
        packet->stream_index = out_av_stream_->index;

        ret = av_interleaved_write_frame(output_format_context_, packet);
        if (ret < 0) {
            std::cerr << "[Encode] Error writing final packet: " + get_av_error(ret) << std::endl;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        av_packet_unref(packet);
    }

    // 写入文件尾
    av_write_trailer(output_format_context_);

    av_packet_free(&packet);
    std::cerr << "[Encode] Encode thread stopped" << std::endl;
    return 0;
}

void VideoEncode::start() {
    int ret = open_codec();
    if (ret < 0) {
        std::cerr << "[Encode] Failed to open codec, encoding not started" << std::endl;
        return;
    }
    stop_signal_ = false;
    push_thread_ = std::thread(&VideoEncode::encode, this);
    std::cerr << "[Encode] Encoding started" << std::endl;
}

void VideoEncode::stop() {
    if (!stop_signal_) {
        stop_signal_ = true;
        if (queue_) {
            queue_->stop();
        }
        if (push_thread_.joinable()) {
            push_thread_.join();
        }
        std::cerr << "[Encode] Encoding stopped" << std::endl;
    }
}

void VideoEncode::set_hw_accel(const std::string& hw_accel_name) {
    parameter_.hw_accel = hw_accel_name;
}

void VideoEncode::set_resolution(int width, int height) {
    parameter_.width = width;
    parameter_.height = height;
}

void VideoEncode::set_frame_rate(int frame_rate) {
    parameter_.frame_rate = frame_rate;
}

void VideoEncode::set_frame_rate_control(bool enable) {
    parameter_.enable_frame_rate_control = enable;
}

size_t VideoEncode::get_queue_size() const {
    return queue_ ? queue_->size() : 0;
}
