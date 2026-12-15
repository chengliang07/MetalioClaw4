#pragma once

// 全局网络/音频并发闸。
//
// 背景：这颗 P4 内部 RAM 只有约 487KB，而三类"重"资源各自要 30~130KB：
//   - HTTPS 请求（一条 TLS 约 35KB）
//   - 播客音频流（TLS + 解码 + 播放缓冲）
//   - 语音会话（AEC/唤醒词/Opus，实测约 130KB）
// 它们若同时开，会把内部 RAM 打到见底，最先崩的是 esp-aes 的 DMA 描述符
// 分配，连锁到 MQTT 的 TLS 写不出去 → 全模块"发送失败" → 只能重启。
//
// 这里提供三件事：
//   1) Mutex()：同一时刻只允许一条 HTTPS 在建连（播客/英语/宠物共用一个）。
//   2) ScopedGate：带超时的 RAII 守卫。语音上传等长请求可能持闸很久，
//      普通请求可以用 TryAcquire(timeout_ms) 限时等闸，拿不到就回退
//      “网络忙，稍后再试”，不再被无限期排队（HTTP 超时不涵盖排队时间）。
//      旧调用方继续用 std::lock_guard<std::mutex> 锁 Mutex()，行为不变。
//   3) VoiceFlag()：语音会话优先，播放器在语音进行中直接拒绝开播。
//
// 用法（现有调用方仍可继续用 std::lock_guard 锁 Mutex()；
// 需要限时等闸的调用方改用 ScopedGate）：
//   api_gate::ScopedGate gate;
//   if (!gate.TryAcquire(3000)) {
//       error = "网络忙，请稍后再试";
//       return false;
//   }
//   // ... 持有闸门，离开作用域自动释放 ...

#include <atomic>
#include <cstdint>
#include <mutex>

#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

namespace api_gate {

// 所有 HTTPS 请求共用这一把锁。
inline std::mutex& Mutex() {
    static std::mutex mutex;
    return mutex;
}

inline std::atomic<bool>& VoiceFlag() {
    static std::atomic<bool> flag{false};
    return flag;
}

inline bool IsVoiceActive() {
    return VoiceFlag().load(std::memory_order_acquire);
}

// 语音会话开始/结束：由 Application 的状态切换调用。
inline void BeginVoice() {
    VoiceFlag().store(true, std::memory_order_release);
}

inline void EndVoice() {
    VoiceFlag().store(false, std::memory_order_release);
}

// 带超时的全局闸门守卫（非递归；同一线程不要嵌套持有）。
//
// 注意：Mutex() 仍是 std::mutex&，因为现有调用方都用
// std::lock_guard<std::mutex> / std::unique_lock<std::mutex> 直接锁它；
// 保持同一把锁才能让新旧两种写法互斥。std::mutex 本身不支持定时等待，
// 这里用 try_lock + 10ms 轮询实现，只用于建连前排队，不在持锁期间轮询。
class ScopedGate {
public:
    ScopedGate() = default;
    explicit ScopedGate(int timeout_ms) { TryAcquire(timeout_ms); }
    ~ScopedGate() { Release(); }

    ScopedGate(const ScopedGate&) = delete;
    ScopedGate& operator=(const ScopedGate&) = delete;

    // 在 timeout_ms 内尝试拿到闸门：
    //   timeout_ms < 0：一直等，等价于旧的阻塞加锁；
    //   timeout_ms == 0：只试一次，不等待；
    //   timeout_ms > 0：最多等 timeout_ms 毫秒。
    // 返回 true 表示已持有（析构自动释放）；重复调用会先释放旧锁再重试。
    bool TryAcquire(int timeout_ms) {
        Release();
        if (Mutex().try_lock()) {
            owns_lock_ = true;
            return true;
        }
        if (timeout_ms < 0) {
            Mutex().lock();
            owns_lock_ = true;
            return true;
        }
        if (timeout_ms == 0) {
            return false;
        }
        const int64_t deadline_us =
            esp_timer_get_time() + static_cast<int64_t>(timeout_ms) * 1000;
        while (true) {
            vTaskDelay(kPollIntervalTicks);
            if (Mutex().try_lock()) {
                owns_lock_ = true;
                return true;
            }
            if (esp_timer_get_time() >= deadline_us) {
                return false;
            }
        }
    }

    // 语义同 TryAcquire，提供 TryLock 别名。
    bool TryLock(int timeout_ms) { return TryAcquire(timeout_ms); }

    void Release() {
        if (owns_lock_) {
            Mutex().unlock();
            owns_lock_ = false;
        }
    }

    bool OwnsLock() const { return owns_lock_; }
    explicit operator bool() const { return owns_lock_; }

private:
    static constexpr TickType_t kPollIntervalTicks =
        pdMS_TO_TICKS(10) > 0 ? pdMS_TO_TICKS(10) : 1;
    bool owns_lock_ = false;
};

}  // namespace api_gate
