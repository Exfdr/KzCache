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

namespace KzCache
{

// ==========================================
// 1. LFU 节点定义
// ==========================================
template <typename Key, typename Value>
struct LfuNode
{
    int freq = 1; // 类型统一为 int，配合 MAX_FREQ
    Key key;
    Value value;
    LfuNode* prev = nullptr;
    LfuNode* next = nullptr;

    template <typename V>
    LfuNode(const Key& k, V&& v) : key(k), value(std::forward<V>(v)) {}
};

// ==========================================
// 2. 频率链表 (双向链表)
// ==========================================
template <typename Key, typename Value>
class FreqList
{
public:
    using Node = LfuNode<Key, Value>;

    explicit FreqList() 
    {
        head_ = new Node(Key(), Value());
        tail_ = new Node(Key(), Value());
        head_->next = tail_;
        tail_->prev = head_;
    }

    ~FreqList() 
    {
        delete head_;
        delete tail_;
    }

    bool isEmpty() const { return head_->next == tail_; }

    // 添加到头部
    void addToHead(Node* node) {
        if (!node) return;
        node->next = head_->next;
        node->prev = head_;
        head_->next->prev = node;
        head_->next = node;
    }

    void remove(Node* node) {
        if (!node) return;
        node->next->prev = node->prev;
        node->prev->next = node->next;
        // 因为绑定了NodeMap_上的清除操作，具体node置空逻辑在NodeMap_.clear()是unique_ptr的自动行为
    }

    // 获取尾部节点
    Node* getFirstNode() const { return tail_->prev; }

private:
    Node* head_;
    Node* tail_;
};

// ==========================================
// 3. LFU 缓存实现
// ==========================================
template <typename Key, typename Value>
class LfuCache : public CachePolicy<Key, Value>
{
public:
    using Node = LfuNode<Key, Value>;
    using NodeMap = std::unordered_map<Key, std::unique_ptr<Node>>;
    
    // 必须添加构造函数初始化 capacity_ 和 minFreq_
    explicit LfuCache(size_t capacity)
        : capacity_(std::max(capacity, static_cast<size_t>(1)))
        , minFreq_(1)
    {}

    bool get(const Key& key, Value& value) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        
        auto it = nodeMap_.find(key); 
        if (it != nodeMap_.end()) {
            value = it->second->value;
            updateNode(it->second.get());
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
        freqToFreqList_.clear();
        minFreq_ = 1;
    }

private:
    void updateNode(Node* node) {
        int oldFreq = node->freq;
        freqToFreqList_[oldFreq]->remove(node);
        
        // 如果旧频率链表空了，且恰好是最小频率，minFreq 也要上升
        if (freqToFreqList_[oldFreq]->isEmpty()) {
            freqToFreqList_.erase(oldFreq);
            if (oldFreq == minFreq_) minFreq_++;
        }

        // 频率封顶逻辑
        if (oldFreq < MAX_FREQ) node->freq++;

        addToFreqList(node);
    }

    void addToFreqList(Node* node) {
        if (freqToFreqList_.find(node->freq) == freqToFreqList_.end()) {
            freqToFreqList_[node->freq] = std::make_unique<FreqList<Key, Value>>();
        }
        freqToFreqList_[node->freq]->addToHead(node);
    }

    void removeLeastFreq() {
        auto it = freqToFreqList_.find(minFreq_); // 变量名统一 minFreq_
        if (it == freqToFreqList_.end() || it->second->isEmpty()) return;
        
        Node* node = it->second->getFirstNode();
        it->second->remove(node);
        
        nodeMap_.erase(node->key);
        
        if (it->second->isEmpty()) {
            freqToFreqList_.erase(minFreq_);
            // 这里不需要手动维护 minFreq_，因为必定是 put 触发的（紧接着 minFreq 会被置 1）
        }
    }

    template <typename V>
    void putInternal(const Key& key, V&& value) {
        std::lock_guard<std::mutex> lock(mutex_);
        
        auto it = nodeMap_.find(key);
        if (it != nodeMap_.end()) {
            it->second->value = std::forward<V>(value);
            updateNode(it->second.get());
            return;
        }

        if (nodeMap_.size() >= capacity_) {
            removeLeastFreq();
        }

        auto node = std::make_unique<Node>(key, std::forward<V>(value));
        Node* rawNode = node.get(); // 先获取裸指针
        nodeMap_[key] = std::move(node); // 移交所有权
        
        addToFreqList(rawNode); // 加入链表
        minFreq_ = 1; // 新节点插入，最小频率必然重置为 1
    }

private:
    static constexpr int MAX_FREQ = 32;
    int minFreq_;
    size_t capacity_;
    std::mutex mutex_;
    NodeMap nodeMap_;
    std::unordered_map<int, std::unique_ptr<FreqList<Key, Value>>> freqToFreqList_;
};

} // namespace KzCache