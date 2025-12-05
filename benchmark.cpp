#include <iostream>
#include <vector>
#include <thread>
#include <atomic>
#include <chrono>
#include <random>
#include <string>
#include <iomanip>
#include <algorithm>
#include <functional>

#include "ShardedCache.h"
#include "LruCache.h"
#include "LfuCache.h"
#include "ArcCache.h"

#ifdef _WIN32
    #include <windows.h>
#endif

using namespace KzCache;

// ==========================================
// 1. 辅助工具：Zipfian 分布生成器 (模拟真实热点)
// ==========================================
// 简单的近似实现：80% 的流量访问 20% 的热点 Key
class ScrambledZipfianGenerator {
public:
    ScrambledZipfianGenerator(uint64_t items) : items_(items) {}

    uint64_t next() {
        // 简单模拟：20% 的概率访问 [0, items * 0.2)
        // 80% 的概率访问 [0, items)
        // 这里为了简化代码，使用二段分布模拟
        std::bernoulli_distribution is_hot(0.8); // 80% 概率是热点
        if (is_hot(gen_)) {
            std::uniform_int_distribution<uint64_t> dist(0, items_ * 0.2);
            return dist(gen_);
        } else {
            std::uniform_int_distribution<uint64_t> dist(0, items_ - 1);
            return dist(gen_);
        }
    }

private:
    uint64_t items_;
    thread_local static std::mt19937 gen_;
};

// 静态成员定义
thread_local std::mt19937 ScrambledZipfianGenerator::gen_(std::random_device{}());

// ==========================================
// 2. 性能测试框架
// ==========================================
template<typename CacheType>
void runBenchmark(const std::string& name, CacheType& cache, 
                 int threadNum, int totalOps, int keySpace) 
{
    std::atomic<uint64_t> hitCount{0};
    std::vector<std::thread> threads;
    auto start = std::chrono::high_resolution_clock::now();

    for (int i = 0; i < threadNum; ++i) {
        threads.emplace_back([&, i]() {
            ScrambledZipfianGenerator zipf(keySpace);
            int opsPerThread = totalOps / threadNum;
            
            for (int j = 0; j < opsPerThread; ++j) {
                // 读写混合比例: 90% Get, 10% Put
                bool isGet = (j % 10 != 0);
                uint64_t key = zipf.next();

                if (isGet) {
                    std::string val;
                    if (cache.get(key, val)) {
                        hitCount.fetch_add(1, std::memory_order_relaxed);
                    }
                } else {
                    cache.put(key, "value_" + std::to_string(key));
                }
            }
        });
    }

    for (auto& t : threads) {
        t.join();
    }

    auto end = std::chrono::high_resolution_clock::now();
    std::chrono::duration<double> diff = end - start;
    
    double qps = totalOps / diff.count();
    double hitRate = (double)hitCount * 100.0 / (totalOps * 0.9); // 只计算 get 的命中率

    std::cout << "[" << std::left << std::setw(15) << name << "] "
              << "Threads: " << threadNum << " | "
              << "Time: " << std::fixed << std::setprecision(2) << diff.count() << "s | "
              << "QPS: " << std::setprecision(0) << qps << " op/s | "
              << "Hit Rate: " << std::setprecision(2) << hitRate << "%" 
              << std::endl;
}

// ==========================================
// 3. 扫描攻击测试 (Scan/Pollution Resistance)
// ==========================================
template<typename CacheType>
void runScanBenchmark(const std::string& name, CacheType& cache, 
                     int threadNum, int totalOps, int keySpace) 
{
    // 重置统计
    std::atomic<uint64_t> hotHitCount{0};
    std::atomic<uint64_t> hotOpsCount{0};
    
    // 定义热点范围：容量的 50% 作为核心热点，确保能完全装入缓存
    // 我们希望观察这部分数据是否会被挤出去
    const int HOT_CAPACITY = 10000 / 2; 

    // 1. 预热阶段 (Pre-warm)
    // 先把热点数据填满，保证测试开始时热点在缓存里
    std::cout << "  [Pre-warming " << HOT_CAPACITY << " hot keys...]" << std::endl;
    for (int i = 0; i < HOT_CAPACITY; ++i) {
        cache.put(i, "hot_data");
        // 多访问几次，确保在 LFU/LRU-K/ARC 中建立足够的频率/权重
        std::string value;
        cache.get(i, value); cache.get(i, value); 
    }

    auto start = std::chrono::high_resolution_clock::now();
    std::vector<std::thread> threads;

    // 2. 混合攻击阶段
    for (int i = 0; i < threadNum; ++i) {
        threads.emplace_back([&, i]() {
            int opsPerThread = totalOps / threadNum;
            
            // 20% 的线程做"保卫者"：只访问热点数据
            // 80% 的线程做"攻击者"：疯狂写入一次性垃圾数据
            bool isAttacker = (i % 5 != 0); 

            // 攻击者的起始 Key (避开热点区域)
            // 每个攻击者线程负责一段独立的 Key 空间，保证 Key 绝不重复(模拟全表扫描)
            uint64_t scanStartKey = HOT_CAPACITY + (uint64_t)i * opsPerThread;

            for (int j = 0; j < opsPerThread; ++j) {
                if (!isAttacker) {
                    // --- 正常用户行为 ---
                    // 反复读取热点范围内的 Key
                    uint64_t key = j % HOT_CAPACITY;
                    std::string val;
                    hotOpsCount.fetch_add(1, std::memory_order_relaxed);
                    if (cache.get(key, val)) {
                        hotHitCount.fetch_add(1, std::memory_order_relaxed);
                    }
                } else {
                    // --- 扫描攻击行为 ---
                    // 持续写入从未出现过的 Key
                    uint64_t key = scanStartKey + j;
                    cache.put(key, "scan_junk");
                }
            }
        });
    }

    for (auto& t : threads) {
        t.join();
    }

    auto end = std::chrono::high_resolution_clock::now();
    std::chrono::duration<double> diff = end - start;

    // 计算结果：我们只关心"热点数据"还剩多少没被挤出去
    double hotHitRate = (double)hotHitCount * 100.0 / hotOpsCount;
    double qps = totalOps / diff.count();

    std::cout << "[" << std::left << std::setw(15) << name << "] "
              << "Threads: " << threadNum << " | "
              << "Time: " << std::fixed << std::setprecision(2) << diff.count() << "s | "
              << "QPS: " << std::setprecision(0) << qps << " op/s | "
              << "Resilience: " << std::setprecision(2) << hotHitRate << "% (Hot Data Hit Rate)" 
              << std::endl;
}

int main() {
    #ifdef _WIN32
        // 设置控制台输出代码页为 UTF-8 (代码页 65001)
        SetConsoleOutputCP(65001);
    #endif
    // 测试参数配置
    const int CAPACITY = 10000;      // 缓存容量
    const int KEY_SPACE = 50000;     // Key 总空间 (是容量的5倍，测试淘汰能力)
    const int TOTAL_OPS = 2000000;   // 总操作数 (两百万)
    const int SLICE_NUM = 32;        // 分片数，建议物理核心的1~2倍
    const int K_VAL = 2;
    const int HISTORY_RATIO = 5;
    const int CPU_CORES = std::thread::hardware_concurrency();

    std::cout << "=== KamaCache Performance Benchmark ===" << std::endl;
    std::cout << "Capacity: " << CAPACITY << ", KeySpace: " << KEY_SPACE 
              << ", TotalOps: " << TOTAL_OPS << "\n" << std::endl;

    // ----------------------------------------------------
    // 1. 命中率对比测试 (ARC vs LRU vs LFU)
    // ----------------------------------------------------
    std::cout << ">>> Round 1: Hit Rate Comparison (Single Thread Zipfian)" << std::endl;
    
    using LruPolicy = LruCache<uint64_t, std::string>;
    using LruKPolicy = LruKCache<uint64_t, std::string>;
    using LfuPolicy = LfuCache<uint64_t, std::string>;
    using ArcPolicy = ArcCache<uint64_t, std::string>;
    // 初始化
    ShardedCache<uint64_t, std::string, LruPolicy> lru(CAPACITY, 1, 
        [](size_t sliceCapacity) {
            return std::make_unique<LruPolicy>(sliceCapacity);
        }
    );
    ShardedCache<uint64_t, std::string, LruKPolicy> lru_k(CAPACITY, 1, 
        [K_VAL, HISTORY_RATIO](size_t sliceCapacity) {
            size_t historyCapacity = sliceCapacity * HISTORY_RATIO;
            return std::make_unique<LruKPolicy>(sliceCapacity, historyCapacity, K_VAL);
        }
    );
    ShardedCache<uint64_t, std::string, LfuPolicy> lfu(CAPACITY, 1, 
        [](size_t sliceCapacity) {
            return std::make_unique<LfuPolicy>(sliceCapacity);
        }
    );
    ShardedCache<uint64_t, std::string, ArcPolicy> arc(CAPACITY, 1, 
        [](size_t sliceCapacity) {
            return std::make_unique<ArcPolicy>(sliceCapacity);
        }
    );

    runBenchmark("LRU (Base)", lru, 1, TOTAL_OPS, KEY_SPACE);
    runScanBenchmark("LRU (Base)", lru, 1, TOTAL_OPS, KEY_SPACE);
    puts("");
    runBenchmark("LRU (K)",  lru_k, 1, TOTAL_OPS, KEY_SPACE);
    runScanBenchmark("LRU (K)",  lru_k, 1, TOTAL_OPS, KEY_SPACE);
    puts("");
    runBenchmark("LFU (Opt)",  lfu, 1, TOTAL_OPS, KEY_SPACE);
    runScanBenchmark("LFU (Opt)",  lfu, 1, TOTAL_OPS, KEY_SPACE);
    puts("");
    runBenchmark("ARC (Pro)",  arc, 1, TOTAL_OPS, KEY_SPACE);
    runScanBenchmark("ARC (Pro)",  arc, 1, TOTAL_OPS, KEY_SPACE);
    puts("");
    
    std::cout << "\n----------------------------------------------------\n" << std::endl;

    // ----------------------------------------------------
    // 2. 高并发吞吐量测试 (Sharding vs No-Sharding)
    // ----------------------------------------------------
    std::cout << ">>> Round 2: Throughput/Sharding Test (Multi-Thread)" << std::endl;
    
    ShardedCache<uint64_t, std::string, LruPolicy> lru_single(CAPACITY, 1, 
        [](size_t sliceCapacity) {
            return std::make_unique<LruPolicy>(sliceCapacity);
        }
    );

    ShardedCache<uint64_t, std::string, LruPolicy> lru_sharded(CAPACITY, SLICE_NUM, 
        [](size_t sliceCapacity) {
            return std::make_unique<LruPolicy>(sliceCapacity);
        }
    );

    // 对比组 1: 单分片 (模拟加一把大锁的情况)
    ShardedCache<uint64_t, std::string, LruKPolicy> lru_k_single(CAPACITY, 1, 
        [K_VAL, HISTORY_RATIO](size_t sliceCapacity) {
            size_t historyCapacity = sliceCapacity * HISTORY_RATIO;
            return std::make_unique<LruKPolicy>(sliceCapacity, historyCapacity, K_VAL);
        }
    );
    // 对比组 2: 多分片 (模拟 16 分片)
    ShardedCache<uint64_t, std::string, LruKPolicy> lru_k_sharded(CAPACITY, SLICE_NUM, 
        [K_VAL, HISTORY_RATIO](size_t sliceCapacity) {
            size_t historyCapacity = sliceCapacity * HISTORY_RATIO;
            return std::make_unique<LruKPolicy>(sliceCapacity, historyCapacity, K_VAL);
        }
    );
    // 对比组 3: LFU 单分片
    ShardedCache<uint64_t, std::string, LfuPolicy> lfu_single(CAPACITY, 1, 
        [](size_t sliceCapacity) {
            return std::make_unique<LfuPolicy>(sliceCapacity);
        }
    );
    // 对比组 4: LFU 多分片
    ShardedCache<uint64_t, std::string, LfuPolicy> lfu_sharded(CAPACITY, SLICE_NUM, 
        [](size_t sliceCapacity) {
            return std::make_unique<LfuPolicy>(sliceCapacity);
        }
    );
    // 对比组 5: ARC 单分片
    ShardedCache<uint64_t, std::string, ArcPolicy> arc_single(CAPACITY, 1, 
        [](size_t sliceCapacity) {
            return std::make_unique<ArcPolicy>(sliceCapacity);
        }
    );
    // 对比组 6: ARC 多分片
    ShardedCache<uint64_t, std::string, ArcPolicy> arc_sharded(CAPACITY, SLICE_NUM, 
        [](size_t sliceCapacity) {
            return std::make_unique<ArcPolicy>(sliceCapacity);
        }
    );

    // 使用 CPU 核心数作为并发线程数
    int threads = std::max(4, CPU_CORES);

    runBenchmark("LRU-Shard",     lru_single,  threads, TOTAL_OPS, KEY_SPACE);
    runScanBenchmark("LRU-Shard",     lru_single,  threads, TOTAL_OPS, KEY_SPACE);
    puts("");
    runBenchmark("LRU-Shards",   lru_sharded, threads, TOTAL_OPS, KEY_SPACE);
    runScanBenchmark("LRU-Shards",   lru_sharded, threads, TOTAL_OPS, KEY_SPACE);
    puts("");
    runBenchmark("LRU-K-Shard",   lru_k_single,  threads, TOTAL_OPS, KEY_SPACE);
    runScanBenchmark("LRU-K-Shard",   lru_k_single,  threads, TOTAL_OPS, KEY_SPACE);
    puts("");
    runBenchmark("LRU-K-Shards", lru_k_sharded, threads, TOTAL_OPS, KEY_SPACE);
    runScanBenchmark("LRU-K-Shards", lru_k_sharded, threads, TOTAL_OPS, KEY_SPACE);
    puts("");
    runBenchmark("LFU-Shard",     lfu_single,  threads, TOTAL_OPS, KEY_SPACE);
    runScanBenchmark("LFU-Shard",     lfu_single,  threads, TOTAL_OPS, KEY_SPACE);
    puts("");
    runBenchmark("LFU-Shards",   lfu_sharded, threads, TOTAL_OPS, KEY_SPACE);
    runScanBenchmark("LFU-Shards",   lfu_sharded, threads, TOTAL_OPS, KEY_SPACE);
    puts("");
    runBenchmark("ARC-Shard",     arc_single,  threads, TOTAL_OPS, KEY_SPACE);
    runScanBenchmark("ARC-Shard",     arc_single,  threads, TOTAL_OPS, KEY_SPACE);
    puts("");
    runBenchmark("ARC-Shards",   arc_sharded, threads, TOTAL_OPS, KEY_SPACE);
    runScanBenchmark("ARC-Shards",   arc_sharded, threads, TOTAL_OPS, KEY_SPACE);
    puts("");

    return 0;
}