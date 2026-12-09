#include "../include/WorkStealingQueue.h"
#include "check.h"
#include "test_util.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <memory>
#include <thread>
#include <vector>

using llengine::QueueWorker;
using llengine::QueueStealer;
using llengine::QueueShared;

struct InlineOnlyValue {
    explicit InlineOnlyValue(int v = 0) : value(v) {}

    static void* operator new(std::size_t) = delete;
    static void operator delete(void*) = delete;

    int value;
};

struct TrackedValue {
    explicit TrackedValue(int v = 0) : value(v) { ++live; }
    TrackedValue(const TrackedValue& other) : value(other.value) { ++live; }
    TrackedValue(TrackedValue&& other) noexcept : value(other.value) { ++live; }
    ~TrackedValue() { --live; }
    TrackedValue& operator=(const TrackedValue& other)
    {
        value = other.value;
        return *this;
    }
    TrackedValue& operator=(TrackedValue&& other) noexcept
    {
        value = other.value;
        return *this;
    }

    static inline int live = 0;
    int value;
};

struct OwnerTargetProbe {
    struct Stats {
        static constexpr int TARGET = 3;

        Stats()
        {
            for (auto& count : moves) {
                count.store(0, std::memory_order_relaxed);
            }
        }

        std::atomic<int> moves[8];
        std::atomic<int> head_moves{0};
        std::atomic<int> target_entries{0};
        std::atomic<int> target_attempts_done{0};
        std::atomic<bool> stolen_by_thief{false};
        testutil::Gate release_target;
    };

    explicit OwnerTargetProbe(int v = -1, Stats* s = nullptr) : value(v), stats(s) {}
    OwnerTargetProbe(const OwnerTargetProbe&) = default;
    OwnerTargetProbe(OwnerTargetProbe&&) noexcept = default;
    OwnerTargetProbe& operator=(const OwnerTargetProbe&) = default;
    OwnerTargetProbe& operator=(OwnerTargetProbe&& other) noexcept
    {
        value = other.value;
        stats = other.stats;
        stats->moves[value].fetch_add(1, std::memory_order_relaxed);
        if (value < Stats::TARGET) {
            stats->head_moves.fetch_add(1, std::memory_order_release);
        } else if (value == Stats::TARGET) {
            stats->target_entries.fetch_add(1, std::memory_order_release);
            // owner 在旧实现中此时尚未认领 round；暂停 move 给 thief 留下
            // 完整的“抢走即将消费对象”窗口。
            stats->release_target.wait();
        }
        return *this;
    }

    int value;
    Stats* stats;
};

static uintptr_t cache_line_address(const void* address)
{
    return reinterpret_cast<uintptr_t>(address) & ~uintptr_t{63};
}

static bool test_cache_line_layout()
{
    QueueShared<int> shared(4);
    CHECK(cache_line_address(&shared.top) == cache_line_address(&shared.array_));
    CHECK(cache_line_address(&shared.top) != cache_line_address(&shared.epoch));
    return true;
}

// 期望和：t*PER + i 对所有 (t, i) 求和
static long expected_sum(int producers, int per_producer)
{
    long sum = 0;
    for (int t = 0; t < producers; ++t) {
        for (int i = 0; i < per_producer; ++i) {
            sum += static_cast<long>(t) * per_producer + i;
        }
    }
    return sum;
}

// owner 单线程 push/pop：LIFO
static bool test_owner_lifo()
{
    QueueWorker<int> wk(4);
    CHECK(wk.empty());
    CHECK(wk.push(1));
    CHECK(wk.push(2));
    CHECK(wk.push(3));

    int x = 0;
    CHECK(wk.pop(x) && x == 3); // LIFO
    CHECK(wk.pop(x) && x == 2);
    CHECK(wk.pop(x) && x == 1);
    CHECK(!wk.pop(x)); // 空
    CHECK(wk.size() == 0);

    return true;
}

// push 超过初始容量自动 grow：数据完整、LIFO 顺序保持、容量翻倍
static bool test_grow_overflow()
{
    QueueWorker<int> wk(2); // 极小容量，push 第 3 个即触发 grow

    // 连续 push 超过容量（自动扩容，恒成功）
    for (int i = 1; i <= 100; ++i) {
        CHECK(wk.push(i));
    }
    CHECK(wk.capacity() >= 128); // 2 → 4 → 8 → ... → 128（多次 grow）

    // 数据完整、LIFO 弹出（逆序）
    for (int i = 100; i >= 1; --i) {
        int x = 0;
        CHECK(wk.pop(x) && x == i);
    }
    CHECK(wk.empty());
    CHECK(wk.size() == 0);
    return true;
}

// grow 后继续 push/pop 环绕复用新容量：数据完整
static bool test_grow_wrap_around()
{
    QueueWorker<long> wk(4);
    // 多次 push/pop 交织，触发 grow 且环绕
    for (int round = 0; round < 200; ++round) {
        for (long i = 0; i < 10; ++i) {
            CHECK(wk.push(i));
        }
        for (long i = 0; i < 10; ++i) {
            long x = 0;
            CHECK(wk.pop(x)); // LIFO: 9..0，不校验值，只保证可弹出
        }
    }
    CHECK(wk.empty());
    return true;
}

// 元素直接构造在 Cell 内，不受 T::operator new 限制；grow 也必须搬动对象。
static bool test_inline_storage_without_heap()
{
    QueueWorker<InlineOnlyValue> wk(2);
    for (int i = 1; i <= 100; ++i) {
        CHECK(wk.push(InlineOnlyValue(i)));
    }

    for (int i = 100; i >= 1; --i) {
        InlineOnlyValue x;
        CHECK(wk.pop(x) && x.value == i);
    }
    CHECK(wk.empty());
    return true;
}

static bool test_inline_storage_lifetime()
{
    {
        QueueWorker<TrackedValue> wk(2);
        for (int i = 1; i <= 20; ++i) {
            CHECK(wk.push(TrackedValue(i)));
        }
        for (int i = 20; i >= 11; --i) {
            TrackedValue x;
            CHECK(wk.pop(x) && x.value == i);
        }
        // QueueShared 析构必须销毁剩余未消费对象。
        CHECK(TrackedValue::live == 10);
    }
    CHECK(TrackedValue::live == 0);
    return true;
}

static bool test_steal_batch()
{
    QueueWorker<int> wk(8);
    for (int i = 1; i <= 8; ++i) {
        CHECK(wk.push(i));
    }
    QueueStealer<int> stealer = wk.make_stealer();

    int values[8] = {};
    CHECK(stealer.stealBatch(values, 3) == 3);
    CHECK(values[0] == 1 && values[1] == 2 && values[2] == 3);

    CHECK(stealer.stealBatch(values, 8) == 5);
    for (int i = 0; i < 5; ++i) {
        CHECK(values[i] == i + 4);
    }
    CHECK(stealer.stealBatch(values, 1) == 0);
    return true;
}

// 多 deque × 多 thief：先确定性触发 grow，再让 owner 继续 push，
// 同时由 thief 并发消费，校验容量增长和无丢无重。
static bool test_multithread_grow_steal()
{
    constexpr int OWNERS = 4;
    constexpr int THIEVES = 4;
    constexpr int PER = 5000;
    constexpr int INITIAL_CAPACITY = 4;
    constexpr int PREFILL = 8;
    constexpr long TOTAL = OWNERS * PER;

    std::vector<std::unique_ptr<QueueWorker<long>>> workers;
    for (int i = 0; i < OWNERS; ++i) {
        workers.push_back(
            std::make_unique<QueueWorker<long>>(INITIAL_CAPACITY));
    }

    std::atomic<int> ready{0};
    std::atomic<bool> start{false};
    std::atomic<int> prefilled{0};
    std::atomic<bool> stealing_enabled{false};
    std::atomic<long> popped{0};
    std::atomic<long> sum{0};
    auto seen = std::make_unique<std::atomic<int>[]>(TOTAL);

    std::vector<std::thread> threads;

    for (int t = 0; t < OWNERS; ++t) {
        threads.emplace_back([&, t]() {
            ready.fetch_add(1, std::memory_order_release);
            while (!start.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            for (int i = 0; i < PREFILL; ++i) {
                long v = static_cast<long>(t) * PER + i;
                workers[t]->push(v);
            }
            prefilled.fetch_add(1, std::memory_order_release);
            while (!stealing_enabled.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            for (int i = PREFILL; i < PER; ++i) {
                long v = static_cast<long>(t) * PER + i;
                workers[t]->push(v);
            }
        });
    }

    for (int c = 0; c < THIEVES; ++c) {
        threads.emplace_back([&, c]() {
            ready.fetch_add(1, std::memory_order_release);
            while (!start.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            while (!stealing_enabled.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            std::vector<QueueStealer<long>> stealers;
            for (int i = 0; i < OWNERS; ++i) {
                stealers.push_back(workers[i]->make_stealer());
            }
            long v;
            while (popped.load(std::memory_order_relaxed) < TOTAL) {
                for (size_t d = 0; d < stealers.size(); ++d) {
                    if (stealers[d].steal(v)) {
                        CHECK(v >= 0 && v < TOTAL);
                        seen[static_cast<size_t>(v)].fetch_add(
                            1, std::memory_order_relaxed);
                        sum.fetch_add(v, std::memory_order_relaxed);
                        popped.fetch_add(1, std::memory_order_relaxed);
                        break;
                    }
                }
                std::this_thread::yield();
            }
        });
    }

    CHECK(testutil::waitUntil([&] {
        return ready.load(std::memory_order_acquire) >= OWNERS + THIEVES;
    }));
    start.store(true, std::memory_order_release);

    CHECK(testutil::waitUntil([&] {
        return prefilled.load(std::memory_order_acquire) == OWNERS;
    }));
    for (auto& worker : workers) {
        CHECK(worker->capacity() > INITIAL_CAPACITY);
    }
    stealing_enabled.store(true, std::memory_order_release);

    for (auto& th : threads) {
        th.join();
    }

    CHECK(popped.load() == TOTAL);
    CHECK(sum.load() == expected_sum(OWNERS, PER));
    for (long i = 0; i < TOTAL; ++i) {
        CHECK(seen[static_cast<size_t>(i)].load(std::memory_order_relaxed) == 1);
    }
    for (auto& worker : workers) {
        CHECK(worker->capacity() > INITIAL_CAPACITY);
    }
    return true;
}

// owner 与 thief 竞争最后一个元素：只应一方取到
static bool test_last_element_race()
{
    for (int round = 0; round < 100; ++round) {
        QueueWorker<int> wk(4);
        auto st = wk.make_stealer();
        wk.push(42);

        std::atomic<int> taken{0};
        std::thread thief([&] {
            int x = 0;
            if (st.steal(x)) taken.fetch_add(1);
        });
        int x = 0;
        if (wk.pop(x)) taken.fetch_add(1);
        thief.join();

        CHECK(taken.load() == 1); // 恰好一方取到
    }
    return true;
}

// owner 已进入正常 LIFO 路径并开始 move b-1 时，thief 才偷完前面元素。
// owner 必须先 CAS 认领 round，使 thief 无法同时认领同一个目标。
static bool test_owner_target_claim_race()
{
    constexpr int ITEMS = 4;
    constexpr int ROUNDS = 100;

    for (int round = 0; round < ROUNDS; ++round) {
        OwnerTargetProbe::Stats stats;
        QueueWorker<OwnerTargetProbe> wk(8);
        for (int i = 0; i < ITEMS; ++i) {
            CHECK(wk.push(OwnerTargetProbe(i, &stats)));
        }

        QueueStealer<OwnerTargetProbe> thief1 = wk.make_stealer();
        QueueStealer<OwnerTargetProbe> thief2 = wk.make_stealer();
        std::atomic<int> ready{0};
        std::atomic<bool> thieves_start{false};
        std::atomic<bool> owner_popped{false};

        auto wait_thieves_start = [&] {
            ready.fetch_add(1, std::memory_order_release);
            while (!thieves_start.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
        };

        std::thread owner([&] {
            OwnerTargetProbe value;
            owner_popped.store(wk.pop(value), std::memory_order_release);
        });
        std::thread thief_a([&] {
            wait_thieves_start();
            while (stats.head_moves.load(std::memory_order_acquire) <
                   OwnerTargetProbe::Stats::TARGET) {
                OwnerTargetProbe value;
                if (!thief1.steal(value)) {
                    std::this_thread::yield();
                }
            }
            OwnerTargetProbe value;
            if (thief1.steal(value)) {
                stats.stolen_by_thief.store(true, std::memory_order_release);
            }
            stats.target_attempts_done.fetch_add(1, std::memory_order_release);
        });
        std::thread thief_b([&] {
            wait_thieves_start();
            while (stats.head_moves.load(std::memory_order_acquire) <
                   OwnerTargetProbe::Stats::TARGET) {
                OwnerTargetProbe value;
                if (!thief2.steal(value)) {
                    std::this_thread::yield();
                }
            }
            OwnerTargetProbe value;
            if (thief2.steal(value)) {
                stats.stolen_by_thief.store(true, std::memory_order_release);
            }
            stats.target_attempts_done.fetch_add(1, std::memory_order_release);
        });

        CHECK(testutil::waitUntil([&] {
            return ready.load(std::memory_order_acquire) == 2;
        }));
        CHECK(testutil::waitUntil([&] {
            return stats.target_entries.load(std::memory_order_acquire) == 1;
        }));
        thieves_start.store(true, std::memory_order_release);

        // 旧实现：thief 会进入目标 move 并阻塞，使 target_entries 变为 2。
        // 新实现：thief 的 round CAS 失败并返回，两次 attempt 都完成。
        CHECK(testutil::waitUntil([&] {
            return stats.target_entries.load(std::memory_order_acquire) >= 2 ||
                   stats.target_attempts_done.load(std::memory_order_acquire) == 2;
        }));
        stats.release_target.release();

        owner.join();
        thief_a.join();
        thief_b.join();

        CHECK(owner_popped.load(std::memory_order_acquire));
        CHECK(stats.head_moves.load(std::memory_order_acquire) ==
              OwnerTargetProbe::Stats::TARGET);
        CHECK(stats.target_entries.load(std::memory_order_acquire) == 1);
        CHECK(stats.moves[OwnerTargetProbe::Stats::TARGET].load(
                  std::memory_order_relaxed) == 1);
        CHECK(!stats.stolen_by_thief.load(std::memory_order_acquire));
    }
    return true;
}

// 多 deque × 多 thief：无丢无重（和校验）。
// 每 deque 一个 Worker（owner 只 push，满则自旋），多 thief 用各自 Stealer 并发 steal。
static bool test_multithread_steal()
{
    constexpr int OWNERS = 4;
    constexpr int THIEVES = 4;
    constexpr int PER = 10000;
    constexpr long TOTAL = OWNERS * PER;

    // Worker 不可拷贝，用 unique_ptr 持有（每 deque 一个）
    std::vector<std::unique_ptr<QueueWorker<long>>> workers;
    for (int i = 0; i < OWNERS; ++i) {
        workers.push_back(std::make_unique<QueueWorker<long>>(PER + 64));
    }

    std::atomic<int> ready{0};
    std::atomic<bool> start{false};
    std::atomic<long> popped{0};
    std::atomic<long> sum{0};
    auto seen = std::make_unique<std::atomic<int>[]>(TOTAL);

    std::vector<std::thread> threads;

    for (int t = 0; t < OWNERS; ++t) {
        threads.emplace_back([&, t]() {
            ready.fetch_add(1, std::memory_order_release);
            while (!start.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            for (int i = 0; i < PER; ++i) {
                long v = static_cast<long>(t) * PER + i;
                while (!workers[t]->push(v)) {
                    std::this_thread::yield(); // 满则重试
                }
            }
        });
    }

    for (int c = 0; c < THIEVES; ++c) {
        threads.emplace_back([&, c]() {
            ready.fetch_add(1, std::memory_order_release);
            while (!start.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            // 每个 thief 持有所有 deque 的 Stealer
            std::vector<QueueStealer<long>> stealers;
            for (int i = 0; i < OWNERS; ++i) {
                stealers.push_back(workers[i]->make_stealer());
            }
            long v;
            while (popped.load(std::memory_order_relaxed) < TOTAL) {
                for (size_t d = 0; d < stealers.size(); ++d) {
                    if (stealers[d].steal(v)) {
                        CHECK(v >= 0 && v < TOTAL);
                        seen[static_cast<size_t>(v)].fetch_add(
                            1, std::memory_order_relaxed);
                        sum.fetch_add(v, std::memory_order_relaxed);
                        popped.fetch_add(1, std::memory_order_relaxed);
                        break;
                    }
                }
                std::this_thread::yield();
            }
        });
    }

    CHECK(testutil::waitUntil([&] {
        return ready.load(std::memory_order_acquire) >= OWNERS + THIEVES;
    }));
    start.store(true, std::memory_order_release);

    for (auto& th : threads) {
        th.join();
    }

    CHECK(popped.load() == TOTAL);
    CHECK(sum.load() == expected_sum(OWNERS, PER));
    for (long i = 0; i < TOTAL; ++i) {
        CHECK(seen[static_cast<size_t>(i)].load(std::memory_order_relaxed) == 1);
    }
    return true;
}

// owner 本地取一部分 + thief 偷取其余：无丢无重（含槽位环绕）
static bool test_mixed_pop_steal()
{
    constexpr int OWNERS = 2;
    constexpr int PER = 20000;
    constexpr long TOTAL = OWNERS * PER;

    std::vector<std::unique_ptr<QueueWorker<long>>> workers;
    for (int i = 0; i < OWNERS; ++i) {
        workers.push_back(std::make_unique<QueueWorker<long>>(PER + 64));
    }

    std::atomic<int> ready{0};
    std::atomic<bool> start{false};
    std::atomic<long> popped{0};
    std::atomic<long> sum{0};
    auto seen = std::make_unique<std::atomic<int>[]>(TOTAL);

    std::vector<std::thread> threads;

    for (int t = 0; t < OWNERS; ++t) {
        threads.emplace_back([&, t]() {
            ready.fetch_add(1, std::memory_order_release);
            while (!start.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            for (int i = 0; i < PER; ++i) {
                long v = static_cast<long>(t) * PER + i;
                while (!workers[t]->push(v)) {
                    std::this_thread::yield();
                }
            }
            // owner 本地 LIFO 取一半
            long x;
            for (int i = 0; i < PER / 2; ++i) {
                if (workers[t]->pop(x)) {
                    CHECK(x >= 0 && x < TOTAL);
                    seen[static_cast<size_t>(x)].fetch_add(
                        1, std::memory_order_relaxed);
                    sum.fetch_add(x, std::memory_order_relaxed);
                    popped.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }

    std::thread thief([&] {
        ready.fetch_add(1, std::memory_order_release);
        while (!start.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        std::vector<QueueStealer<long>> stealers;
        for (int i = 0; i < OWNERS; ++i) {
            stealers.push_back(workers[i]->make_stealer());
        }
        long v;
        while (popped.load(std::memory_order_relaxed) < TOTAL) {
            for (size_t d = 0; d < stealers.size(); ++d) {
                if (stealers[d].steal(v)) {
                    CHECK(v >= 0 && v < TOTAL);
                    seen[static_cast<size_t>(v)].fetch_add(
                        1, std::memory_order_relaxed);
                    sum.fetch_add(v, std::memory_order_relaxed);
                    popped.fetch_add(1, std::memory_order_relaxed);
                    break;
                }
            }
            std::this_thread::yield();
        }
    });

    CHECK(testutil::waitUntil([&] {
        return ready.load(std::memory_order_acquire) >= OWNERS + 1;
    }));
    start.store(true, std::memory_order_release);

    for (auto& th : threads) {
        th.join();
    }
    thief.join();

    CHECK(popped.load() == TOTAL);
    CHECK(sum.load() == expected_sum(OWNERS, PER));
    for (long i = 0; i < TOTAL; ++i) {
        CHECK(seen[static_cast<size_t>(i)].load(std::memory_order_relaxed) == 1);
    }
    return true;
}

int main()
{
    std::cout << "========== Work Stealing Queue (V2) Test ==========\n";

    std::cout << "[layout] epoch does not share a line with top/array\n";
    test_cache_line_layout();
    std::cout << "  PASS\n";

    std::cout << "[owner] LIFO push/pop\n";
    test_owner_lifo(); // 内部 CHECK 失败即 exit
    std::cout << "  PASS\n";

    std::cout << "[grow] push over capacity auto-grows, data intact\n";
    test_grow_overflow();
    std::cout << "  PASS\n";

    std::cout << "[grow] push/pop interleave with wrap-around\n";
    test_grow_wrap_around();
    std::cout << "  PASS\n";

    std::cout << "[inline] element storage does not call T::operator new\n";
    test_inline_storage_without_heap();
    std::cout << "  PASS\n";

    std::cout << "[inline] element lifetime across grow/destruction\n";
    test_inline_storage_lifetime();
    std::cout << "  PASS\n";

    std::cout << "[batch] one epoch guard for multiple steals\n";
    test_steal_batch();
    std::cout << "  PASS\n";

    std::cout << "[race] last element owner-vs-thief\n";
    test_last_element_race();
    std::cout << "  PASS\n";

    std::cout << "[race] owner target vs thief round claim\n";
    test_owner_target_claim_race();
    std::cout << "  PASS\n";

    std::cout << "[MPMC] " << 4 << " workers x " << 4 << " thieves, no loss/dup\n";
    test_multithread_steal();
    std::cout << "  PASS\n";

    std::cout << "[mixed] owner pop + thief steal, no loss/dup (wrap-around)\n";
    test_mixed_pop_steal();
    std::cout << "  PASS\n";

    std::cout << "[grow+MPMC] " << 4 << " owners x " << 4 << " thieves, frequent grow\n";
    test_multithread_grow_steal();
    std::cout << "  PASS\n";

    std::cout << "\n========== ALL TESTS PASSED ==========\n";
    return 0;
}
