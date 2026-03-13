//
// Created by AC on 2024/5/15.
//

#include "video_decode_thread.h"


VideoDecode::VideoDecode(const char* media_file_path, const char* hw_accel_device, FrameQueue* queue){
    media_file_path_ = media_file_path;
    hw_accel_device_ = hw_accel_device;
    if (is_network_media(media_file_path_)) {
        decode_mode_ = DecodeMode::Network;
    }
    frame_queue_ = queue;
    init_ffmpeg_variables();
    stats_start_time_ = std::chrono::steady_clock::now();
}


VideoDecode::~VideoDecode() {
    stop();
    av_frame_free(&frame_);
    av_packet_free(&packet_);

    if (video_codec_context_) {
        avcodec_free_context(&video_codec_context_);
    }

    if (input_format_context_) {
        avformat_close_input(&input_format_context_);
    }

    // 释放硬件设备上下文
    if (hw_device_ctx_) {
        av_buffer_unref(&hw_device_ctx_);
    }

    if (options_) {
        av_dict_free(&options_);
    }
}

void VideoDecode::start() {
    if (!media_file_path_.empty()) {
        if (!init_and_open_decoder()) {
            std::cerr << "[Decode] Failed to open encoder" << std::endl;
            return;
        }
    }
    running_ = true;
    decode_thread_ = std::thread(&VideoDecode::decode, this);
}

void VideoDecode::stop() {
    running_ = false;
    exit_flag_ = true;
    frame_queue_->stop();

    if (decode_thread_.joinable()) {
        decode_thread_.join();
    }
}


int VideoDecode::hw_decoder_init(AVCodecContext* ctx, const enum AVHWDeviceType type) {
    int err = 0;
    if ((err = av_hwdevice_ctx_create(&hw_device_ctx_, type,
                                      nullptr, nullptr, 0)) < 0) {
        std::cerr << "Failed to create specified HW device." << std::endl;
        return err;
    }
    ctx->hw_device_ctx = av_buffer_ref(hw_device_ctx_);
    return 0;
}

void VideoDecode::init_ffmpeg_variables() {
    if (decode_mode_ == DecodeMode::Network) {
        av_dict_set(&options_, "buffer_size", "1024000", 0);
        av_dict_set(&options_, "max_delay", "500", 0);
        av_dict_set(&options_, "rtsp_transport", "tcp", 0);
        //如果没有设置 stimeout，那么流地址错误，av_read_frame会阻塞（时间单位是微妙）
        av_dict_set(&options_, "stimeout", "2000000", 0);
    }

    input_format_context_ = avformat_alloc_context();
    packet_ = av_packet_alloc();
    frame_ = av_frame_alloc();
}

AVPixelFormat VideoDecode::get_hw_format(AVCodecContext* ctx,
                                         const AVPixelFormat* pix_fmts) {
    const AVPixelFormat* p;
    for (p = pix_fmts; *p != -1; p++) {
        if (*p == hw_pix_fmt_)
            return *p;
    }
    std::cerr << "[Decode] Failed to get HW surface format." << std::endl;
    return AV_PIX_FMT_NONE;
}


bool VideoDecode::check_and_set_hw_accel() {
    //获取支持该decoder的hw配置型
    hw_device_type_ = av_hwdevice_find_type_by_name(hw_accel_device_.c_str());
    if (hw_device_type_ == AV_HWDEVICE_TYPE_NONE) {
        std::cerr << "[Decode] Device type [" << hw_accel_device_ << "] is not supported." << std::endl;
        std::cerr << "[Decode] Available device types: ";
        hw_device_type_ = av_hwdevice_iterate_types(AV_HWDEVICE_TYPE_NONE);
        while (hw_device_type_ != AV_HWDEVICE_TYPE_NONE) {
            std::cerr << av_hwdevice_get_type_name(hw_device_type_) << " ";
            hw_device_type_ = av_hwdevice_iterate_types(hw_device_type_);
        }
        std::cerr << std::endl;
        return false;
    }
    bool found_config = false;
    for (int i = 0;; i++) {
        const AVCodecHWConfig* config = avcodec_get_hw_config(video_codec_, i);
        if (!config) {
            break;
        }
        if (config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX &&
            config->device_type == hw_device_type_) {
            hw_pix_fmt_ = config->pix_fmt;
            found_config = true;
            break;
        }
    }
    if (!found_config) {
        std::cerr << "[Decode] decode [" << video_codec_->name << "] does not support device type "
            << av_hwdevice_get_type_name(hw_device_type_) << std::endl;
        return false;
    }

    video_codec_context_->opaque = this;
    video_codec_context_->get_format = get_hw_format;
    if (hw_decoder_init(video_codec_context_, hw_device_type_) < 0) {
        // 初始化失败，清理回调设置，避免后续混淆
        video_codec_context_->get_format = nullptr;
        video_codec_context_->opaque = nullptr;
        return false;
    }
    return true;
}


bool VideoDecode::init_and_open_decoder() {
    if (avformat_open_input(&input_format_context_, media_file_path_.c_str(), nullptr, &options_) != 0) {
        std::cout << "[Decode] cant not open video file" << std::endl;
        return false;
    }
    if (avformat_find_stream_info(input_format_context_, nullptr) < 0) {
        std::cerr << "[Decode] cant find input stream information." << std::endl;
        return false;
    }

    video_stream_index_ = av_find_best_stream(input_format_context_, AVMEDIA_TYPE_VIDEO, -1, -1,
                                              (const AVCodec**)&video_codec_, 0);

    if (video_stream_index_ < 0) {
        std::cerr << "[Decode] Cannot find a video stream in the input file" << std::endl;
        return false;
    }

    video_codec_context_ = avcodec_alloc_context3(video_codec_);

    if (!video_codec_context_) {
        std::cerr << "[Decode] alloc avcodec context failed" << std::endl;;
        return false;
    }

    const auto* video_stream = input_format_context_->streams[video_stream_index_];
    if (avcodec_parameters_to_context(video_codec_context_, video_stream->codecpar) < 0) {
        std::cerr << "[Decode] con not create videoCodecContext" << std::endl;
        return false;
    }

    // 尝试开启硬件加速
    is_hw_accel_ = check_and_set_hw_accel();
    if (is_hw_accel_) {
        std::cout << "[Decode] use hardware accelerate, hardware: [" << hw_accel_device_ << "]" << std::endl;
    }
    else {
        std::cout << "[Decode] use software decode" << std::endl;
    }

    // 获取源视频帧率 (复用上面定义的 video_stream)
    if (video_stream->avg_frame_rate.num > 0 && video_stream->avg_frame_rate.den > 0) {
        src_frame_rate_ = av_q2d(video_stream->avg_frame_rate);
        src_time_base_ = video_stream->time_base;
        std::cout << "[Decode] Source frame rate: " << src_frame_rate_ << " fps, time_base: "
            << src_time_base_.num << "/" << src_time_base_.den << std::endl;
    }

    if (avcodec_open2(video_codec_context_, video_codec_, &options_) < 0) {
        std::cerr << "[Decode] Failed to open codec for stream :" << video_stream_index_ << std::endl;;
        return false;
    }
    return true;
}

/**
 * @brief 核心解码循环
 */
void VideoDecode::decode() {
    std::cout << "[Decode] Thread started." << std::endl;
    bool end_of_file = false;
    int ret;
    while (running_ && !exit_flag_) {
        // 1. 读取数据包
        ret = av_read_frame(input_format_context_, packet_);
        if (ret < 0) {
            if (ret == AVERROR_EOF) {
                end_of_file = true;
                break;
            }
            if (ret == AVERROR(EAGAIN)) {
                // 针对网络流：暂时没数据，休眠一下重试，而不是直接报错退出
                // 如果是本地文件，这行几乎不会执行
                av_packet_unref(packet_);
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
                continue;
            }

            // 网络错误或者真实错误
            std::cerr << "[Decode] Error reading frame: " << get_av_error(ret) << std::endl;
            if (decode_mode_ == DecodeMode::Network) {
                // 网络流不退出，尝试等待
                std::cerr << "[Decode] Network error, retrying..." << std::endl;
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                continue;
            }
            exit_flag_ = true;
            break;
        }
        // 2. 只处理视频流
        if (packet_->stream_index != video_stream_index_) {
            av_packet_unref(packet_);
            continue;
        }
        // 3. 发送包给解码器
        ret = avcodec_send_packet(video_codec_context_, packet_);
        if (ret == AVERROR(EAGAIN))
            continue;
        if (ret < 0) {
            std::cerr << "[Decode] send error: " << get_av_error(ret) << std::endl;
            continue; // 不直接退出
        }

        // 4. 循环接收帧 (一个包可能对应多帧)
        while (true) {
            ret = avcodec_receive_frame(video_codec_context_, frame_);
            if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) {
                // EAGAIN: 需要更多输入数据
                // EOF: 解码器内部缓冲已空
                break;
            }
            if (ret < 0) {
                std::cerr << "[Decode] Error during decoding: " << get_av_error(ret) << std::endl;
                break;
            }

            // --- 成功解码一帧 ---
            // frame_queue_ 的 push 会执行 av_frame_clone (深拷贝)
            // 所以这里 push 后，我们必须 unref 本地的 frame_，否则内存泄漏

            // 注意：对于本地文件，不在这里做帧率控制
            // 让编码端统一控制帧率，避免双重延迟
            // 如果是网络流，可以保持帧率控制

            if (frame_queue_->push(frame_)) {
                // push 成功：队列里已经有了克隆体
                frames_decoded_++;
                // 本地 frame_ 不再需要，重置它以便下一次 receive_frame 使用
                av_frame_unref(frame_);
            }
            else {
                // push 失败 (通常是因为队列 stopped)
                frames_dropped_++;
                std::cerr << "[Decode] Failed to push frame, stopping." << std::endl;
                av_frame_unref(frame_);
                exit_flag_ = true;
                break;
            }
        }
        if (exit_flag_) {
            av_packet_unref(packet_);
            break;
        }

        // 5. 清理当前 Packet (无论是否处理)
        av_packet_unref(packet_);
    }

    // === 刷新阶段 (Flush) ===
    // 如果正常到达 EOF，需要把解码器里剩余的帧掏出来
    if (end_of_file && decode_mode_ == DecodeMode::File) {
        std::cout << "[Decode] Flushing decoder..." << std::endl;
        avcodec_send_packet(video_codec_context_, nullptr);
        while (true) {
            ret = avcodec_receive_frame(video_codec_context_, frame_);

            if (ret < 0) {
                // AVERROR_EOF (-541478725) 是 flush 阶段的正常返回值，表示解码器已清空
                if (ret == AVERROR_EOF) {
                    std::cout << "[Decode] Flush complete, decoder is empty." << std::endl;
                }
                else {
                    std::cerr << "[Decode] Error during flushing: " << get_av_error(ret) << std::endl;
                }
                break;
            }

            // 推送剩余帧
            if (frame_queue_->push(frame_)) {
                frames_decoded_++;
                av_frame_unref(frame_);
            }
            else {
                av_frame_unref(frame_);
                break;
            }
        }
    }

    // 通知消费者队列已停止
    frame_queue_->stop();
    // 确保 packet 被清理
    av_packet_unref(packet_);
    std::cout << "[Decode] Decode Thread stopped." << std::endl;
}

VideoDecode::DecodeStats VideoDecode::get_stats() const {
    auto now = std::chrono::steady_clock::now();
    auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(now - stats_start_time_).count();
    double fps = elapsed > 0 ? static_cast<double>(frames_decoded_) / elapsed : 0.0;

    DecodeStats stats;
    stats.frames_decoded = frames_decoded_.load();
    stats.frames_dropped = frames_dropped_.load();
    stats.fps = fps;
    stats.queue_size = frame_queue_ ? frame_queue_->size() : 0;
    return stats;
}

void VideoDecode::reset_stats() {
    frames_decoded_ = 0;
    frames_dropped_ = 0;
    stats_start_time_ = std::chrono::steady_clock::now();
}

void VideoDecode::set_drop_strategy(DropFrameStrategy strategy) {
    drop_strategy_ = strategy;
}

void VideoDecode::set_max_queue_size(size_t size) {
    max_queue_size_ = size;
}
