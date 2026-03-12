#include <thread>
#include <atomic>
#include <memory>
#include <string>
#include <iostream>
#include <mutex>
#include "safequeue.h"
#include "src/ai_utils.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libavutil/hwcontext.h>
}


// 编码参数结构体
struct EncodeParameter {
    std::string hw_accel = "hevc_nvenc";    // 编码器名称
    std::string out_url = "output.mp4";     // 输出文件路径
    int bit_rate = 2000000; // 比特率，默认 2Mbps
    int width = 1920;       // 宽度
    int height = 1080;      // 高度
    int frame_rate = 24;    // 帧率
    int gop_size = 60;      // GOP大小
    int max_b_frame = 0;    // 最大B帧数
    int ffmpeg_thread_nums = 4; // FFmpeg线程数
    int q_max = 51;         // 最大量化参数
    int q_min = 0;          // 最小量化参数
    bool enable_frame_rate_control = true; // 是否启用帧率控制（推流时建议开启，文件输出可关闭）

    AVBufferRef* hw_device_ctx = nullptr; // 硬件设备上下文
};

class DECL_VP VideoEncode {
public:
    VideoEncode(const EncodeParameter& parameter, FrameQueue* queue);
    ~VideoEncode();

    int open_codec();
    int encode();
    void start();
    void stop();
    void set_hw_accel(const std::string& hw_accel_name);
    void set_resolution(int width, int height);
    void set_frame_rate(int frame_rate);
    void set_frame_rate_control(bool enable);

private:
    int init_hw_device();
    int set_encoder(const AVCodec** encoder) const;
    void initial_av_options(AVDictionary** options);
    void set_rtsp_dict_options(AVDictionary** dict);
    int transfer_frame_to_encoder(AVFrame* src_frame, AVFrame** dst_frame);
    // 帧率控制
    void control_encode_rate();

    static bool is_contain(const std::string& str, const std::string& substr) {
        return str.find(substr) != std::string::npos;
    }

    bool is_network_stream() const {
        const std::string& url = parameter_.out_url;
        return url.rfind("rtsp://", 0) == 0 ||
               url.rfind("rtmp://", 0) == 0 ||
               url.rfind("rtmps://", 0) == 0 ||
               url.rfind("http://", 0) == 0 ||
               url.rfind("https://", 0) == 0 ||
               url.rfind("srt://", 0) == 0 ||
               url.rfind("udp://", 0) == 0;
    }

private:
    EncodeParameter parameter_;
    FrameQueue* queue_;

    AVCodecContext* video_codec_context_ = nullptr;
    AVFormatContext* output_format_context_ = nullptr;
    AVStream* out_av_stream_ = nullptr;
    std::atomic<bool> stop_signal_{true};
    std::thread push_thread_;
    AVPixelFormat pix_format_ = AV_PIX_FMT_NV12;
    bool use_hw_frames_ = false;
};
