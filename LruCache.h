#pragma once
#include <mutex>
#include <unordered_map>
#include <vector>
#include <memory>
#include <cmath>
#include <thread>
#include <functional>
#include <cassert>
#include "CachePolicy.h"

namespace KzCache {

// =============================================================
// 1. 基础 LRU 实现 (作为基类和工具类)
// =============================================================
template <typename Key, typename Value>
struct LruNode 
{
    Key key;
    Value value;
    LruNode* prev = nullptr;
    LruNode* next = nullptr;

    template <typename V>
    LruNode(const Key& k, V&& v) : key(k), value(std::forward<V>(v)) {}
};

template <typename Key, typename Value>
class LruCache : public CachePolicy<Key, Value>
{
public:
    using Node = LruNode<Key, Value>;
    using NodeMap = std::unordered_map<Key, std::unique_ptr<Node>>;

    explicit LruCache(size_t capacity) 
        : capacity_(std::max(capacity, static_cast<size_t>(1))) 
    {
        head_ = new Node(Key(), Value());
        tail_ = new Node(Key(), Value());
        head_->next = tail_;
        tail_->prev = head_;
    }

    ~LruCache() override {
        delete head_;
        delete tail_;
    }

    // 获取当前大小 (供子类规划容量使用)
    size_t size() const { return nodeMap_.size(); }
    size_t capacity() const { return capacity_; }

    bool isEmpty() const { return tail_->prev == head_; };
    

    bool get(const Key& key, Value& value) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = nodeMap_.find(key);
        if (it != nodeMap_.end()) {
            moveToHead(it->second.get());
            value = it->second->value;
            return true;
        }
        return false;
    }

    void put(const Key& key, const Value& value) override { putInternal(key, value); }
    void put(const Key& key, Value&& value) override { putInternal(key, std::move(value)); }

    void clear() override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        nodeMap_.clear();
        head_->next = tail_;
        tail_->prev = head_;
    }

    // 移除并返回最老的 Key (供子类同步淘汰使用)
    // 返回 true 表示成功移除了一个元素，outKey 带回被移除的键
    bool prune(Key& outKey)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (isEmpty()) return false;
        
        Node* node = tail_->prev;
        if (node == head_) return false;
        
        outKey = node->key; // 记录被删除的 Key
        detachNode(node);
        nodeMap_.erase(node->key);
        return true;
    }

    void remove(const Key& key) 
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = nodeMap_.find(key);
        if (it != nodeMap_.end()) {
            detachNode(it->second.get());
            nodeMap_.erase(it);
        }
    } 

private:
    template <typename V>
    void putInternal(const Key& key, V&& value)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = nodeMap_.find(key);
        if (it != nodeMap_.end()) {
            it->second->value = std::forward<V>(value);
            moveToHead(it->second.get());
            return;
        }

        if (nodeMap_.size() >= capacity_) {
            removeLeastRecent();
        }

        auto node = std::make_unique<Node>(key, std::forward<V>(value));
        addToHead(node.get());
        nodeMap_[key] = std::move(node);
    }

    void detachNode(Node* node) {
        node->next->prev = node->prev;
        node->prev->next = node->next;
    }

    void addToHead(Node* node) {
        node->prev = head_;
        node->next = head_->next;
        head_->next->prev = node;
        head_->next = node;
    }
    
    void moveToHead(Node* node) {
        detachNode(node);
        addToHead(node);
    }

    void removeLeastRecent() {
        Node* node = tail_->prev;
        if (node == head_) return;
        detachNode(node);
        nodeMap_.erase(node->key); 
    }

private:
    size_t capacity_;
    NodeMap nodeMap_;
    std::mutex mutex_;
    Node* head_;
    Node* tail_;
};

// =============================================================
// 2. LRU-K 实现 (SLRU 策略：主缓存 + 试用期缓存)
// =============================================================
template <typename Key, typename Value>
class LruKCache : public LruCache<Key, Value>
{
public:
    // historyCapacity: 试用区容量
    // k: 晋升阈值
    LruKCache(size_t capacity, size_t historyCapacity, int k) 
        : LruCache<Key, Value>(capacity) // 主缓存 (保护区)
        , k_(k)
        , historyCapacity_(std::max(historyCapacity, static_cast<size_t>(1))) // 记录容量限制
        , historyList_(std::make_unique<LruCache<Key, size_t>>(historyCapacity)) // 计数器 LRU
    {}

    bool get(const Key& key, Value& value) override
{
    // 1. 先查主缓存 (VIP区)
    if (LruCache<Key, Value>::get(key, value)) {
        return true;
    }

    // 2. 查试用区 (历史记录)
    std::unique_lock<std::mutex> lock(historyMutex_);
    auto it = historyValues_.find(key);
    
    if (it != historyValues_.end()) {
        // 2.1 更新计数
        size_t count = 0;
        if (!historyList_->get(key, count)) { count = 0; }
        count++;
        historyList_->put(key, count);

        // 2.2 检查是否满足晋升条件 (>= K)
        if (count >= k_) {
            // 先把数据从 Map 里拿出来
            // 此时 Map 里的那个 Value 已经变为空了，但 Key 还在
            Value temp = std::move(it->second);
            
            // 清理试用区 (Key 和 空壳Value)
            historyValues_.erase(it);
            historyList_->remove(key);
            
            // 解锁
            // 因为接下来的操作涉及主缓存，那是另一把锁
            lock.unlock(); 

            // 赋值给用户
            // 这里必须发生一次拷贝，因为我们还需要一份副本存入主缓存。
            // 除非接口设计改为返回 shared_ptr，否则这次拷贝无法避免。
            value = temp;

            // 存入主缓存
            // 将 temp 再次 Move 进主缓存。由于上面发生了拷贝，temp 依然持有数据，可以安全 Move。
            // (注意：对于 string/vector，value = temp 是深拷贝。temp 依然有效)
            LruCache<Key, Value>::put(key, std::move(temp));
        } 
        else {
            // 还没达标，老老实实拷贝一份给用户，原数据留在试用区
            value = it->second;
        }
        return true;
    }
    return false;
}

    void put(const Key& key, const Value& value) override { putInternal(key, value); }
    void put(const Key& key, Value&& value) override { putInternal(key, std::move(value)); }

    void clear() override
    {
        LruCache<Key, Value>::clear();
        std::lock_guard<std::mutex> lock(historyMutex_);
        historyList_->clear();
        historyValues_.clear();
    }

private:
    template <typename V>
    void putInternal(const Key& key, V&& value)
    {
        // 1. 主缓存检查
        Value temp;
        if (LruCache<Key, Value>::get(key, temp)) {
            LruCache<Key, Value>::put(key, std::forward<V>(value));
            return;
        }

        std::unique_lock<std::mutex> lock(historyMutex_);

        // 2. 历史计数更新
        size_t count = 0;
        if (historyList_->get(key, count)) {
            count++;
        } else {
            count = 1;
        }
        
        // 注意：historyList_ 是一个 LRU。
        // 如果 put 操作导致 historyList_ 满了并淘汰了一个元素，
        // 我们必须同步删除 historyValues_ 里的数据，否则内存泄漏！
        // 检查容量并主动淘汰
        if (historyValues_.find(key) == historyValues_.end() && 
            historyValues_.size() >= historyCapacity_) 
        {
            // 试用区满了，必须淘汰一个最老的
            // 我们利用 historyList_ (LRU) 来决定淘汰谁
            Key evictedKey;
            if (historyList_->prune(evictedKey)) {
                historyValues_.erase(evictedKey);
            }
        }

        historyList_->put(key, count);

        // 3. 晋升判断
        if (count >= k_) {
            // 清理试用区
            historyValues_.erase(key);
            historyList_->remove(key);
            
            lock.unlock(); // 解锁

            // 放入主缓存
            LruCache<Key, Value>::put(key, std::forward<V>(value));
        } else {
            // 留在试用区
            historyValues_[key] = std::forward<V>(value);
        }
    }

private:
    size_t k_;
    size_t historyCapacity_; // 显式记录试用区容量
    std::unique_ptr<LruCache<Key, size_t>> historyList_;
    std::unordered_map<Key, Value> historyValues_;
    std::mutex historyMutex_;
};

// =============================================================
// 3. 分片 LRU (HashLruCache) - SLRU 配置版
// =============================================================
template <typename Key, typename Value>
class HashLruCache
{
public:
    // capacity: 总容量
    // splitRatio: 主缓存占比 (0.0 ~ 1.0)，例如 0.8 表示 80% 主缓存，20% 试用缓存
    HashLruCache(size_t capacity, size_t sliceNum, size_t k = 2, double splitRatio = 0.8)
        : sliceNum_(sliceNum > 0 ? sliceNum : std::thread::hardware_concurrency())
    {
        size_t totalSliceSize = std::ceil(capacity / static_cast<double>(sliceNum_));
        
        // 生产环境配置：切分内存
        size_t mainSize = static_cast<size_t>(totalSliceSize * splitRatio);
        size_t historySize = totalSliceSize - mainSize;

        // 保护一下，防止为 0
        if (mainSize == 0) mainSize = 1;
        if (historySize == 0) historySize = 1;

        for (size_t i = 0; i < sliceNum_; ++i) {
            shards_.emplace_back(std::make_unique<LruKCache<Key, Value>>(mainSize, historySize, k));
        }
    }

    bool get(const Key& key, Value& value)
    {
        return getShard(key)->get(key, value);
    }

    void put(const Key& key, const Value& value) { getShard(key)->put(key, value); }
    void put(const Key& key, Value&& value) { getShard(key)->put(key, std::move(value)); }

    void clear()
    {
        for (auto& shard : shards_) {
            shard->clear();
        }
    }

private:
    CachePolicy<Key, Value>* getShard(const Key& key)
    {
        return shards_[hash(key) % sliceNum_].get();
    }

    size_t hash(const Key& key)
    {
        std::hash<Key> h;
        size_t x = h(key);
        x ^= x >> 16; x *= 0x85ebca6b;
        x ^= x >> 13; x *= 0xc2b2ae35;
        x ^= x >> 16;
        return x;
    }

private:
    size_t sliceNum_;
    std::vector<std::unique_ptr<CachePolicy<Key, Value>>> shards_;
};

} // namespace KzCache