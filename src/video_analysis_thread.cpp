//
// Created by AC on 2024/6/6.
//

#include "video_analysis_thread.h"
#include <modeldeploy/runtime/runtime.h>

#include <libavutil/frame.h>
#include <libavutil/imgutils.h>


using namespace modeldeploy;

VideoAnalysis::VideoAnalysis(const std::string& model_path, const bool use_gpu, const int num_threads)
    : runtime_(nullptr), preprocessor_(nullptr), postprocessor_(nullptr) {
    RuntimeOption option;
    option.set_model_path(model_path);
    option.use_ort_backend();
    option.set_cpu_thread_num(num_threads);
    if (use_gpu) option.use_gpu();
    runtime_ = new Runtime();
    runtime_->init(option);

    // 预创建预处理器和后处理器（缓存以提高性能）
    preprocessor_ = new detection::UltralyticsPreprocessor();
    preprocessor_->use_cuda_preproc();
    preprocessor_->set_size(size_);
    postprocessor_ = new detection::UltralyticsPostprocessor();
    // 预获取输入信息（缓存以避免重复查询）
    input_infos_ = runtime_->get_input_infos();

    // 初始化统计时间
    stats_start_time_ = std::chrono::steady_clock::now();
}

VideoAnalysis::~VideoAnalysis() {
    stop();
    delete runtime_;
    delete preprocessor_;
    delete postprocessor_;
}


ImageData VideoAnalysis::predict(AVFrame* image, std::vector<std::vector<vision::DetectionResult>>* results) {
    uint8_t* y_data = image->data[0];
    uint8_t* uv_data = image->data[1];
    LetterBoxRecord letter_box_record{};
    std::vector<Tensor> input_tensors(1);

    // 使用缓存的预处理器
    preprocessor_->run(y_data, uv_data,
                       {image->width, image->height},
                       image->linesize[0],
                       image->linesize[1],
                       &input_tensors[0], &letter_box_record);

    // 使用缓存的输入信息
    std::vector<Tensor> outputs;
    input_tensors[0].set_name(input_infos_[0].name);
    runtime_->infer(input_tensors, &outputs);
    // 使用缓存的后处理器
    postprocessor_->run(outputs, results, {letter_box_record});
    return {};
}

void VideoAnalysis::start(FrameQueue* frame_queue) {
    if (stop_signal_ == false) {
        return;
    }

    frame_queue_ = frame_queue;
    stop_signal_ = false;
    analysis_thread_ = std::thread(&VideoAnalysis::analysis_loop, this);
}

void VideoAnalysis::stop() {
    if (stop_signal_ == true) {
        return;
    }

    stop_signal_ = true;

    if (frame_queue_) {
        frame_queue_->stop();
    }

    if (analysis_thread_.joinable()) {
        analysis_thread_.join();
    }
}

void VideoAnalysis::analysis_loop() {
    while (!stop_signal_) {
        if (!frame_queue_) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }

        AVFrame* frame = frame_queue_->pop();
        if (!frame) {
            if (stop_signal_) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }

        std::vector<std::vector<DetectionResult>> results;
        predict(frame, &results);
        frames_processed_++;

        {
            std::lock_guard<std::mutex> lock(result_mutex_);
            latest_results_ = std::move(results);
        }

        if (result_callback_) {
            result_callback_(frame, latest_results_);
        }

        av_frame_free(&frame);
    }
}

void VideoAnalysis::set_result_callback(ResultCallback callback) {
    result_callback_ = std::move(callback);
}

void VideoAnalysis::set_size(const std::vector<int>& size) {
    size_ = size;
    preprocessor_->set_size(size_);
}


void VideoAnalysis::get_latest_result(std::vector<std::vector<vision::DetectionResult>>* results) {
    std::lock_guard<std::mutex> lock(result_mutex_);
    *results = latest_results_;
}

VideoAnalysis::AnalysisStats VideoAnalysis::get_stats() const {
    auto now = std::chrono::steady_clock::now();
    auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(now - stats_start_time_).count();
    double fps = elapsed > 0 ? static_cast<double>(frames_processed_) / elapsed : 0.0;

    AnalysisStats stats;
    stats.frames_processed = frames_processed_.load();
    stats.fps = fps;
    stats.queue_size = frame_queue_ ? frame_queue_->size() : 0;
    return stats;
}

void VideoAnalysis::reset_stats() {
    frames_processed_ = 0;
    stats_start_time_ = std::chrono::steady_clock::now();
}

size_t VideoAnalysis::get_queue_size() const {
    return frame_queue_ ? frame_queue_->size() : 0;
}
