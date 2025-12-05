#pragma once
#include <vector>
#include <memory>
#include <mutex>
#include <functional>
#include <thread>
#include <cmath>
#include "CachePolicy.h"

namespace KzCache
{

template <typename Key, typename Value, typename PolicyType>
class ShardedCache : public CachePolicy<Key, Value>
{
public:
    // 定义工厂函数类型
    using ShardFactory = std::function<std::unique_ptr<PolicyType>(size_t sliceCapacity)>;

    explicit ShardedCache(size_t capacity, size_t sliceNum, ShardFactory factory)
        : sliceNum_(sliceNum > 0 ? sliceNum : std::thread::hardware_concurrency())
    {
        // 使用成员变量 sliceNum_，而不是参数 sliceNum
        // 防止除以 0，且确保使用计算后的正确分片数
        size_t sliceCapacity = std::ceil(static_cast<double>(capacity) / sliceNum_);
        
        // 循环次数必须使用 sliceNum_
        for (size_t i = 0; i < sliceNum_; ++i) {
            shards_.emplace_back(factory(sliceCapacity));
        }
    }

    bool get(const Key& key, Value& value) override { 
        return getShard(key)->get(key, value); 
    }
    
    void put(const Key& key, const Value& value) override { 
        getShard(key)->put(key, value); 
    }
    
    void put(const Key& key, Value&& value) override { 
        getShard(key)->put(key, std::move(value)); 
    }

    void clear() override
    {
        for (auto& shard : shards_) {
            shard->clear();
        }
    }

private:
    // 返回引用或指针都可以，这里用 PolicyType* 没问题
    PolicyType* getShard(const Key& key) {
        // 取模运算是安全的，因为构造函数保证了 sliceNum_ > 0
        return shards_[hash(key) % sliceNum_].get();
    }

    size_t hash(const Key& key) {
        std::hash<Key> h;
        size_t x = h(key);
        // BitMixer，能极大改善整数 Key 的分布
        x ^= x >> 16; 
        x *= 0x85ebca6b;
        x ^= x >> 13; 
        x *= 0xc2b2ae35;
        x ^= x >> 16;
        return x;
    }

private:
    size_t sliceNum_;
    std::vector<std::unique_ptr<PolicyType>> shards_;
};

} // namespace KzCache