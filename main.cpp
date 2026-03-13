#include <iostream>
#include <csignal>
#include <thread>
#include <chrono>
#include <atomic>
#include <memory>
#include <iomanip>
#include "src/video_decode_thread.h"
#include "src/video_encode_thread.h"
#include "src/video_analysis_thread.h"


extern "C" {
#include "libavfilter/avfilter.h"
}

std::atomic<bool> g_running{true};

void signal_handler(int signal) {
    std::cout << "\n[Main] Received signal " << signal << ", shutting down..." << std::endl;
    g_running = false;
}

// 性能监控线程
class PerformanceMonitor {
public:
    PerformanceMonitor(VideoDecode* decode, VideoEncode* encode, VideoAnalysis* analysis = nullptr)
        : decode_(decode), encode_(encode), analysis_(analysis), running_(false) {
    }

    void start() {
        running_ = true;
        monitor_thread_ = std::thread(&PerformanceMonitor::monitor_loop, this);
    }

    void stop() {
        running_ = false;
        if (monitor_thread_.joinable()) {
            monitor_thread_.join();
        }
    }

private:
    void monitor_loop() {
        while (running_) {
            std::this_thread::sleep_for(std::chrono::seconds(2));

            std::cout << "\n========== Performance Stats ==========\n";

            if (decode_) {
                auto stats = decode_->get_stats();
                std::cout << "[Decode] FPS: " << std::fixed << std::setprecision(2) << stats.fps
                    << " | Decoded: " << stats.frames_decoded
                    << " | Dropped: " << stats.frames_dropped
                    << " | Queue: " << stats.queue_size << "\n";
            }

            std::cout << "[Encode] Queue: " << (encode_ ? encode_->get_queue_size() : 0) << "\n";

            if (analysis_) {
                auto stats = analysis_->get_stats();
                std::cout << "[Analysis] FPS: " << std::fixed << std::setprecision(2) << stats.fps
                    << " | Processed: " << stats.frames_processed
                    << " | Queue: " << stats.queue_size << "\n";
            }

            std::cout << "========================================\n";
        }
    }

    VideoDecode* decode_;
    VideoEncode* encode_;
    VideoAnalysis* analysis_;
    std::atomic<bool> running_;
    std::thread monitor_thread_;
};

void test_decode() {
    // 注册 Ctrl+C 信号处理
    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);

    FrameQueue queue(30);
    av_log_set_level(AV_LOG_INFO);
    VideoDecode decode("juren.mp4", "cuda", &queue);
    decode.start();
    EncodeParameter parameter;
    parameter.hw_accel = "h264_nvenc";
    parameter.out_url = "rtsp://127.0.0.1:554/live/test";
    // parameter.out_url = "output123.mp4";
    parameter.frame_rate = 25;
    parameter.gop_size = 15;
    VideoEncode encode(parameter, &queue);
    encode.start();

    // 启动性能监控
    PerformanceMonitor monitor(&decode, &encode, nullptr);
    monitor.start();

    // 等待退出信号
    while (g_running) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    monitor.stop();

    decode.stop();
    encode.stop();

    std::cout << "\n[Main] Test decode completed" << std::endl;
}

void test_analysis() {
    // 注册 Ctrl+C 信号处理
    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);

    FrameQueue queue(30);
    av_log_set_level(AV_LOG_INFO);
    VideoDecode decode("ch02_20251216073439_3_0_3350.mp4", "cuda", &queue);
    decode.start();

    VideoAnalysis analysis("zhgd_det_20251219.onnx", true);
    analysis.set_size({1280, 1280});
    analysis.start(&queue);

    // 启动性能监控（仅解码和分析）
    PerformanceMonitor monitor(&decode, nullptr, &analysis);
    monitor.start();

    // 等待退出信号
    while (g_running) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    monitor.stop();

    decode.stop();
    analysis.stop();

    std::cout << "\n[Main] Test analysis completed" << std::endl;
}

// 完整流水线：解码 -> AI分析 -> 编码推流
void test_full_pipeline() {
    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);

    FrameQueue decode_to_analysis_queue(20); // 解码->分析队列

    av_log_set_level(AV_LOG_INFO);

    // 解码线程
    VideoDecode decode("juren.mp4", "cuda", &decode_to_analysis_queue);
    decode.start();

    // AI分析线程 - 结果通过回调处理后转到编码队列
    VideoAnalysis analysis("zhgd_det_20251219.onnx", true);
    analysis.start(&decode_to_analysis_queue);

    // 编码线程 - 直接从解码队列取帧（跳过分析结果的队列传递）
    // 实际应用中，你可能需要两个队列，这里简化处理
    EncodeParameter parameter;
    parameter.hw_accel = "h264_nvenc";
    parameter.out_url = "rtsp://127.0.0.1:554/live/test";
    parameter.frame_rate = 25;
    parameter.gop_size = 15;
    VideoEncode encode(parameter, &decode_to_analysis_queue);
    encode.start();

    // 启动性能监控
    PerformanceMonitor monitor(&decode, &encode, &analysis);
    monitor.start();

    // 等待退出信号
    while (g_running) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    monitor.stop();

    decode.stop();
    analysis.stop();
    encode.stop();

    std::cout << "\n[Main] Full pipeline test completed" << std::endl;
}


int main() {
    // test_decode();

    test_analysis();

    // test_push();
    // test_push_c();
    return 0;
}
