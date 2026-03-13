//
// Created by AC on 2024/6/6.
//

#pragma once
#include "src/ai_utils.h"

#include <thread>
#include <atomic>
#include <functional>
#include <vector>
#include <chrono>
#include <mutex>
#include "safequeue.h"
#include "modeldeploy/vision.h"

struct AVFrame;


class DECL_VP VideoAnalysis {
public:
    explicit VideoAnalysis(const std::string& model_path, bool use_gpu = false, int num_threads = 1);

    ~VideoAnalysis();

    ImageData predict(AVFrame* image, std::vector<std::vector<DetectionResult>>* results);

    // 启动分析线程，从指定队列获取帧进行分析
    void start(FrameQueue* frame_queue);

    // 停止分析线程
    void stop();

    // 设置分析结果回调
    using ResultCallback = std::function<void(
        AVFrame*, const std::vector<std::vector<modeldeploy::vision::DetectionResult>>&)>;
    void set_result_callback(ResultCallback callback);

    void set_size(const std::vector<int>& size);

    // 获取分析结果（如果需要外部获取）
    void get_latest_result(std::vector<std::vector<modeldeploy::vision::DetectionResult>>* results);

    bool is_running() const { return !stop_signal_; }

    // 性能统计
    struct AnalysisStats {
        uint64_t frames_processed;
        double fps;
        size_t queue_size;
    };
    AnalysisStats get_stats() const;
    void reset_stats();

    // 获取队列大小
    size_t get_queue_size() const;

private:
    void analysis_loop();

    modeldeploy::Runtime* runtime_;
    std::atomic<bool> stop_signal_{true};
    std::thread analysis_thread_;
    FrameQueue* frame_queue_ = nullptr;
    ResultCallback result_callback_;
    std::vector<int> size_{640, 640};
    // 最新的分析结果（线程安全）
    std::mutex result_mutex_;
    std::vector<std::vector<DetectionResult>> latest_results_;

    // 输入信息缓存
    std::vector<modeldeploy::TensorInfo> input_infos_;

    detection::UltralyticsPreprocessor* preprocessor_;

    detection::UltralyticsPostprocessor* postprocessor_;

    // 性能统计
    std::atomic<uint64_t> frames_processed_{0};
    std::chrono::steady_clock::time_point stats_start_time_;
};
