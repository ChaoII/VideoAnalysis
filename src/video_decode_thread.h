//
// Created by AC on 2024/5/15.
//

#pragma once

#include "safequeue.h"

#include "src/ai_utils.h"

extern "C" {
#include <libavutil/imgutils.h>
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
}


enum class DecodeMode {
    File,
    Network
};

// 丢帧策略
enum class DropFrameStrategy {
    None,       // 不丢帧，等待
    DropOldest, // 丢最老的帧
    DropLatest  // 丢最新的帧
};


class DECL_VP VideoDecode {
public:
    void decode();

    explicit VideoDecode(const char* media_file_path, const char* hw_accel_device, FrameQueue* queue);

    ~VideoDecode();

    bool init_and_open_decoder();

    void start();

    void stop();

    // 性能统计接口
    struct DecodeStats {
        uint64_t frames_decoded;
        uint64_t frames_dropped;
        double fps;
        size_t queue_size;
    };
    DecodeStats get_stats() const;
    void reset_stats();

    // 设置丢帧策略
    void set_drop_strategy(DropFrameStrategy strategy);
    void set_max_queue_size(size_t size);

private:
    bool check_and_set_hw_accel();

    void init_ffmpeg_variables();

    int hw_decoder_init(AVCodecContext* ctx, AVHWDeviceType type);

    static AVPixelFormat get_hw_format(AVCodecContext* ctx, const AVPixelFormat* pix_fmts);

    // 帧率控制
    void control_frame_rate(int64_t frame_pts, AVRational time_base);

private:
    std::atomic<bool> running_ = false;
    FrameQueue* frame_queue_ = nullptr;
    std::thread decode_thread_;

    DecodeMode decode_mode_ = DecodeMode::File;
    bool exit_flag_ = false;
    bool is_hw_accel_ = false;
    int video_stream_index_ = -1;
    std::string hw_accel_device_;
    std::string media_file_path_;
    AVDictionary* options_ = nullptr;
    AVHWDeviceType hw_device_type_ = AV_HWDEVICE_TYPE_NONE;
    AVFormatContext* input_format_context_ = nullptr;
    AVCodec* video_codec_ = nullptr;
    AVCodecContext* video_codec_context_ = nullptr;
    AVPacket* packet_ = nullptr;
    AVFrame* frame_ = nullptr;
    inline static AVPixelFormat hw_pix_fmt_ = AV_PIX_FMT_NONE;
    AVBufferRef* hw_device_ctx_ = nullptr;

    // 帧率控制相关
    AVRational src_time_base_ = {1, 25};  // 源视频时基
    int src_frame_rate_ = 25;              // 源视频帧率
    std::chrono::steady_clock::time_point last_frame_time_;
    std::mutex time_mutex_;

    // 性能统计
    std::atomic<uint64_t> frames_decoded_{0};
    std::atomic<uint64_t> frames_dropped_{0};
    std::chrono::steady_clock::time_point stats_start_time_;

    // 丢帧策略
    DropFrameStrategy drop_strategy_ = DropFrameStrategy::DropOldest;
    size_t max_queue_size_ = 30;
};
