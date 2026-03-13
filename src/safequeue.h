//
// Created by aichao on 2026/3/3.
//

#pragma once

// frame_queue.h

#include <queue>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <iostream>

extern "C" {
#include <libavutil/frame.h>
}

// 线程安全的AVFrame队列
class FrameQueue {
public:
    explicit FrameQueue(size_t max_size = 20)
        : max_size_(max_size), stopped_(false) {
    }

    ~FrameQueue() {
        stop();
        flush();
    }

    /**
     * @brief 推入帧 (生产者)
     * @param frame 输入帧。函数内部会克隆该帧，调用者可以继续使用该帧或 unref 它。
     * @return true 成功; false 队列已停止。
     */
    bool push(const AVFrame* frame) {
        if (!frame) return false;
        std::unique_lock<std::mutex> lock(mutex_);
        // 1. 背压：如果队列满了，等待直到有空位或被停止
        cond_.wait(lock, [this] {
            return queue_.size() < max_size_ || stopped_;
        });

        if (stopped_) {
            return false;
        }
        // 2. 克隆帧 (深拷贝数据)，确保线程安全
        AVFrame* cloned = av_frame_clone(frame);
        if (!cloned) {
            return false;
        }
        queue_.push(cloned);
        // 通知消费者
        cond_.notify_one();
        return true;
    }

    /**
     * @brief 弹出帧 (消费者)
     * @return true 成功获取帧; false 队列已停止且为空。
     *
     * @note 此函数会一直阻塞直到有数据或队列停止。
     */
    AVFrame* pop() {
        std::unique_lock<std::mutex> lock(mutex_);

        // 1. 等待：直到队列不为空 或 被停止
        cond_.wait(lock, [this] {
            return !queue_.empty() || stopped_;
        });

        // 2. 检查退出条件
        if (queue_.empty()) {
            // 队列空且被唤醒，说明是 stopped_ 触发的
            return nullptr;
        }

        // 3. 取出帧 (转移所有权)
        AVFrame* frame = queue_.front();
        queue_.pop();
        lock.unlock();

        // 通知可能的生产者 (如果有在等空间)
        cond_.notify_one();
        // 返回智能指针，自动管理内存
        return frame;
    }

    /**
     * @brief 停止队列，唤醒所有阻塞线程
     */
    void stop() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopped_ = true;
        }
        cond_.notify_all();
    }

    /**
     * @brief 清空队列并释放所有内存
     */
    void flush() {
        std::lock_guard<std::mutex> lock(mutex_);
        while (!queue_.empty()) {
            AVFrame* f = queue_.front();
            queue_.pop();
            av_frame_free(&f);
        }
    }

    size_t size() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return queue_.size();
    }

    // 获取队列可用的空闲槽位数
    size_t available() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return max_size_ > queue_.size() ? max_size_ - queue_.size() : 0;
    }

    // 获取队列最大容量
    size_t max_size() const { return max_size_; }

    // 检查队列是否为空
    bool is_empty() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return queue_.empty();
    }

    // 检查队列是否已满
    bool is_full() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return queue_.size() >= max_size_;
    }

    // 检查队列是否已停止
    bool is_stopped() const { return stopped_; }

    // 非阻塞尝试推送（带超时）
    bool try_push(const AVFrame* frame, int timeout_ms = 100) {
        if (!frame) return false;
        std::unique_lock<std::mutex> lock(mutex_);

        if (stopped_) {
            return false;
        }

        // 等待有空位
        if (cond_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
            [this] { return queue_.size() < max_size_ || stopped_; })) {
            if (stopped_) {
                return false;
            }

            AVFrame* cloned = av_frame_clone(frame);
            if (!cloned) {
                return false;
            }
            queue_.push(cloned);
            cond_.notify_one();
            return true;
        }

        // 超时
        return false;
    }

    // 非阻塞尝试弹出
    AVFrame* try_pop() {
        std::unique_lock<std::mutex> lock(mutex_);

        if (queue_.empty()) {
            return nullptr;
        }

        AVFrame* frame = queue_.front();
        queue_.pop();
        lock.unlock();
        cond_.notify_one();
        return frame;
    }

    // 等待并弹出（带超时）
    AVFrame* pop_timeout(int timeout_ms) {
        std::unique_lock<std::mutex> lock(mutex_);

        if (!cond_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
            [this] { return !queue_.empty() || stopped_; })) {
            return nullptr;
        }

        if (queue_.empty()) {
            return nullptr;
        }

        AVFrame* frame = queue_.front();
        queue_.pop();
        lock.unlock();
        cond_.notify_one();
        return frame;
    }

private:
    std::queue<AVFrame*> queue_;
    mutable std::mutex mutex_;
    std::condition_variable cond_;
    size_t max_size_;
    std::atomic<bool> stopped_;
};
