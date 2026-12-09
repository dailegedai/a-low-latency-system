#pragma once

#include "LightEpoch.h"
#include "NextPowerOfTwo.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <thread>
#include <utility>
#include <vector>


namespace llengine {

template <typename T>
class QueueStealer;  // thief：只读 top/array

// =====================================================================
// 内部共享状态
// =====================================================================

template <typename T>
class QueueShared {
public:
    explicit QueueShared(size_t capacity)
        : array_(new Array(llengine::nextPowerOfTwoChecked(capacity)))
    {
    }

    ~QueueShared()
    {
        // 所有未消费元素最终都在最新 Array；Array 析构负责销毁内联对象。
        delete array_.load(std::memory_order_relaxed);
    }

    QueueShared(const QueueShared&) = delete;
    QueueShared& operator=(const QueueShared&) = delete;

    struct Cell {
        // T 直接构造在槽内，避免每次 push 做一次堆分配。data 指向自己的
        // storage，继续承担“是否仍有未消费对象”的所有权/复用状态。
        alignas(T) std::byte storage[sizeof(T)];
        std::atomic<T*> data{nullptr};
        // index+1：存在未认领对象；0：无可认领对象（含已被 owner/thief
        // 认领、但仍在 move/析构中的对象）。
        std::atomic<uint64_t> round{0};

        T* slot() noexcept
        {
            return std::launder(reinterpret_cast<T*>(storage));
        }
    };

    struct Array {
        explicit Array(size_t cap)
            : mask(cap - 1), cells(cap) {}

        ~Array()
        {
            for (auto& cell : cells) {
                T* p = cell.data.load(std::memory_order_relaxed);
                if (p != nullptr) {
                    p->~T();
                }
            }
        }

        const size_t mask;
        std::vector<Cell> cells;
    };

    alignas(64) std::atomic<int64_t> top{0};   // 序号（有符号）；thief CAS / owner 读
    std::atomic<Array*> array_;                 // 当前数组（grow 会替换）
    // active_ 在每次 steal 时都会写入；单独占一条缓存行，避免反复使
    // owner/thief 共同读取的 top/array_ 失效。
    alignas(64) LightEpoch epoch;               // per-deque quiescence gate（grow 用）
};

template <typename T>
class QueueWorker {  // owner：独占 push/pop/grow，持私有 bottom
public:
    explicit QueueWorker(size_t capacity)
        : shared_(std::make_shared<QueueShared<T>>(capacity)),
          shared_plain_(shared_.get()),
          current_(shared_plain_->array_.load(std::memory_order_relaxed)),
          bottom_(0)
    {
    }

    ~QueueWorker() = default;
    QueueWorker(const QueueWorker&) = delete;
    QueueWorker& operator=(const QueueWorker&) = delete;

    QueueStealer<T> make_stealer() const;  // 返回共享同一 SharedData 的 thief 视图

    // ---- owner 专用 ----
    bool push(const T& item);  // 尾插 LIFO；满时自动 grow
    bool push(T&& item);
    bool pop(T& item);         // 尾取 LIFO

    size_t size() const;       // 近似（top 异步）
    bool empty() const;
    size_t capacity() const;   // 当前 Array 容量（grow 后翻倍）

private:
    friend class QueueStealer<T>;

    template <typename U>
    bool tryPushFast(U&& item);
    template <typename U>
    [[gnu::noinline, gnu::cold]] bool pushSlow(U&& item);
    void grow();               // owner：容量满时扩容

    std::shared_ptr<QueueShared<T>> shared_;
    QueueShared<T>* shared_plain_; // 非拥有；仅避免 hot path 反复解 shared_ptr
    typename QueueShared<T>::Array* current_; // owner 私有；grow 时由 owner 更新
    int64_t bottom_{0};        // 普通有符号：owner 私有，非原子
};

template <typename T>
class QueueStealer {
public:
    explicit QueueStealer(std::shared_ptr<QueueShared<T>> shared)
        : shared_(std::move(shared))
    {
    }

    // ---- thief 专用 ----
    bool steal(T& item);  // 头取 FIFO；round 判空，不读 bottom
    // 在同一 epoch guard 内连续尝试最多 max 个 steal，返回实际数量。
    size_t stealBatch(T* items, size_t max);
    bool empty() const;   // round 判空（近似，仅供诊断）

private:
    bool stealLocked(T& item);

    std::shared_ptr<QueueShared<T>> shared_;
};


// QueueWorker —— owner 实现
template <typename T>
template <typename U>
inline bool QueueWorker<T>::tryPushFast(U&& item)
{
    QueueShared<T>* s = shared_plain_;
    typename QueueShared<T>::Array* a = current_;
    int64_t b = bottom_;
    int64_t t = s->top.load(std::memory_order_acquire);

    if (b - t >= static_cast<int64_t>(a->mask) + 1) {
        return false;
    }

    // 有空间：写入逻辑位置 b 对应的物理槽。
    typename QueueShared<T>::Cell* cell =
        &a->cells[static_cast<uint64_t>(b) & a->mask];
    // 槽位环绕复用：上一轮对象必须已完成析构并置空 data。pop/steal 会在
    // 完成 move + 析构后才释放槽；此处等待该极短窗口。
    while (cell->data.load(std::memory_order_acquire) != nullptr) {
        std::this_thread::yield();
    }
    T* slot = cell->slot();
    ::new (static_cast<void*>(slot)) T(std::move_if_noexcept(item));
    cell->data.store(slot, std::memory_order_release);
    cell->round.store(static_cast<uint64_t>(b) + 1, std::memory_order_release);
    bottom_ = b + 1; // 普通写，owner 私有
    return true;
}

template <typename T>
template <typename U>
[[gnu::noinline, gnu::cold]] bool QueueWorker<T>::pushSlow(U&& item)
{
    do {
        grow();
    } while (!tryPushFast(item));
    return true;
}

template <typename T>
inline bool QueueWorker<T>::push(const T& item)
{
    if (tryPushFast(item)) {
        return true;
    }
    return pushSlow(item);
}

template <typename T>
inline bool QueueWorker<T>::push(T&& item)
{
    if (tryPushFast(std::move(item))) {
        return true;
    }
    return pushSlow(std::move(item));
}

template <typename T>
void QueueWorker<T>::grow()
{
    QueueShared<T>* s = shared_plain_;
    typename QueueShared<T>::Array* old_a = current_;
    size_t old_cap = old_a->mask + 1;
    size_t new_cap = old_cap * 2;

    // 1) 先分配新 Array（在 QuiesceWindow 外，避免持有窗口做慢分配）
    typename QueueShared<T>::Array* new_a =
        new typename QueueShared<T>::Array(new_cap);

    // 2) 进入本 deque 的独占搬移窗口：等所有偷本 deque 的 thief 退出
    LightEpoch::QuiesceWindow window(s->epoch);

    // 3) 窗口内 top 稳定（无 thief CAS），bottom 为 owner 私有。
    int64_t t = s->top.load(std::memory_order_acquire);
    int64_t b = bottom_;

    // 4) 把 [t, b) 的内联对象搬到新 Array。窗口内无 thief，可安全读取。
    //    先完成所有新对象构造，再销毁旧对象：若构造抛异常，旧 Array 保持
    //    完整；new_a 的析构会清理已经构造的新对象。
    try {
        for (int64_t i = t; i < b; ++i) {
            typename QueueShared<T>::Cell* oc =
                &old_a->cells[static_cast<uint64_t>(i) & old_a->mask];
            T* p = oc->data.load(std::memory_order_acquire);
            if (p == nullptr) {
                continue; // 该槽已被消费（窗口建立前 thief 偷走），跳过
            }
            typename QueueShared<T>::Cell* nc =
                &new_a->cells[static_cast<uint64_t>(i) & new_a->mask];
            T* slot = nc->slot();
            ::new (static_cast<void*>(slot))
                T(std::move_if_noexcept(*p));
            nc->data.store(slot, std::memory_order_relaxed);
            nc->round.store(static_cast<uint64_t>(i) + 1,
                            std::memory_order_release);
        }
    } catch (...) {
        delete new_a;
        throw;
    }

    // 所有源对象都已成功转移/复制，销毁旧对象并清空槽状态。
    for (int64_t i = t; i < b; ++i) {
        typename QueueShared<T>::Cell* oc =
            &old_a->cells[static_cast<uint64_t>(i) & old_a->mask];
        T* p = oc->data.load(std::memory_order_relaxed);
        if (p != nullptr) {
            p->~T();
            oc->data.store(nullptr, std::memory_order_relaxed);
        }
    }

    // 5) 发布新 Array（release store 使后续 thief 可见完整数据）
    s->array_.store(new_a, std::memory_order_release);
    current_ = new_a;

    // 6) 释放旧 Array 本体：其 [t,b) 槽已置空，<t 早空，无残留数据。
    delete old_a;
}

template <typename T>
bool QueueWorker<T>::pop(T& item)
{
    QueueShared<T>* s = shared_plain_;
    typename QueueShared<T>::Array* a = current_;

    int64_t b = bottom_;
    if (b == 0) {
        return false;
    }
    int64_t t = s->top.load(std::memory_order_acquire);

    if (b - 1 > t) {
        // 正常 LIFO 取尾（位置 b-1）；随后通过 round 与 thief 竞争所有权。
        typename QueueShared<T>::Cell* cell = &a->cells[static_cast<uint64_t>(b - 1) & a->mask];
        // b-1 > t 只说明读取 top 时目标不在队头，并不保留 b-1。必须先认领
        // round，防止 thief 把前面的元素偷完后继续偷走本次目标。
        uint64_t expected_round = static_cast<uint64_t>(b);
        if (!cell->round.compare_exchange_strong(expected_round, 0,
                                                 std::memory_order_acq_rel,
                                                 std::memory_order_relaxed)) {
            return false;
        }
        T* p = cell->data.load(std::memory_order_acquire);
        if (p == nullptr) {
            return false; // 防御（round 有效应保证 data 可见且非空）
        }
        bottom_ = b - 1;
        item = std::move(*p);
        p->~T();
        // 内联 storage 必须在 move + 析构后才可被环绕复用。
        cell->data.store(nullptr, std::memory_order_release);
        return true;
    }

    if (b - 1 < t) {
        return false; // 已被 thief 偷空
    }

    // b - 1 == t：只剩一个元素，owner 与 thief 竞争
    int64_t old = t;
    if (!s->top.compare_exchange_weak(old, t + 1, std::memory_order_acq_rel,
                                      std::memory_order_relaxed)) {
        return false; // thief 抢走
    }
    typename QueueShared<T>::Cell* cell = &a->cells[static_cast<uint64_t>(t) & a->mask];
    uint64_t expected_round = static_cast<uint64_t>(t) + 1;
    if (!cell->round.compare_exchange_strong(expected_round, 0,
                                             std::memory_order_acq_rel,
                                             std::memory_order_relaxed)) {
        return false;
    }
    T* p = cell->data.load(std::memory_order_acquire);
    bottom_ = t + 1;
    if (p == nullptr) {
        return false;
    }
    item = std::move(*p);
    p->~T();
    cell->data.store(nullptr, std::memory_order_release);
    return true;
}

template <typename T>
QueueStealer<T> QueueWorker<T>::make_stealer() const
{
    return QueueStealer<T>(shared_);
}

template <typename T>
size_t QueueWorker<T>::size() const
{
    QueueShared<T>* s = shared_plain_;
    int64_t b = bottom_;
    int64_t t = s->top.load(std::memory_order_acquire);
    return b > t ? static_cast<size_t>(b - t) : 0;
}

template <typename T>
bool QueueWorker<T>::empty() const
{
    return size() == 0;
}

template <typename T>
size_t QueueWorker<T>::capacity() const
{
    return current_->mask + 1;
}

// =====================================================================
// QueueStealer —— thief 实现（不读 bottom，round 判空）
// =====================================================================

template <typename T>
bool QueueStealer<T>::stealLocked(T& item)
{
    QueueShared<T>* s = shared_.get();

    int64_t t = s->top.load(std::memory_order_acquire);
    typename QueueShared<T>::Array* a = s->array_.load(std::memory_order_acquire);
    typename QueueShared<T>::Cell* cell = &a->cells[static_cast<uint64_t>(t) & a->mask];

    // round 判空 + 防 ABA：
    //   位置 t 有数据 ⟺ push(t) 已 release 写 round = t+1 且未被消费。
    //   若 round != t+1（未 push / 已消费 / 旧轮次残留）则视为空，返回 false。
    if (cell->round.load(std::memory_order_acquire) != static_cast<uint64_t>(t) + 1) {
        return false;
    }
    if (!s->top.compare_exchange_weak(t, t + 1, std::memory_order_acq_rel,
                                      std::memory_order_relaxed)) {
        return false; // 竞争失败
    }

    // 与 owner 的正常 pop 竞争真实所有权。top CAS 成功只代表本 thief
    // 在 thief 之间胜出；owner 可能已先认领目标，此时不能访问 p。
    uint64_t expected_round = static_cast<uint64_t>(t) + 1;
    if (!cell->round.compare_exchange_strong(expected_round, 0,
                                             std::memory_order_acq_rel,
                                             std::memory_order_relaxed)) {
        return false;
    }

    // 认领成功，独占位置 t。对象销毁前不能清 data：内联 storage 尚未
    // 释放时 owner 不能环绕复用它。
    T* p = cell->data.load(std::memory_order_acquire);
    if (p == nullptr) {
        return false; // 防御（round 有效应保证 data 可见且非空）
    }
    item = std::move(*p);
    p->~T();
    cell->data.store(nullptr, std::memory_order_release);
    return true;
}

template <typename T>
bool QueueStealer<T>::steal(T& item)
{
    // 进入目标 deque 的 epoch（per-deque gate）：grow 会以 QuiesceWindow 等本
    // deque 的所有 thief 退出后再搬移旧 Array；此处保证本 steal 不被搬移打断。
    LightEpoch::Guard epoch_guard(shared_->epoch);
    return stealLocked(item);
}

template <typename T>
size_t QueueStealer<T>::stealBatch(T* items, size_t max)
{
    if (max == 0) {
        return 0;
    }
    LightEpoch::Guard epoch_guard(shared_->epoch);
    size_t count = 0;
    while (count < max && stealLocked(items[count])) {
        ++count;
    }
    return count;
}

template <typename T>
bool QueueStealer<T>::empty() const
{
    LightEpoch::Guard epoch_guard(shared_->epoch); // 读 array/round 需防 grow 释放
    QueueShared<T>* s = shared_.get();
    int64_t t = s->top.load(std::memory_order_acquire);
    typename QueueShared<T>::Array* a = s->array_.load(std::memory_order_acquire);
    typename QueueShared<T>::Cell* cell = &a->cells[static_cast<uint64_t>(t) & a->mask];
    return cell->round.load(std::memory_order_acquire) != static_cast<uint64_t>(t) + 1;
}

} // namespace llengine
