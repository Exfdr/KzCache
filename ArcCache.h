#pragma once
#include <mutex>
#include <unordered_map>
#include <vector>
#include <memory>
#include <cmath>
#include <thread>
#include <functional>
#include <cassert>
#include <algorithm>
#include "CachePolicy.h"

namespace KzCache
{

enum class ArcRegion {
    T1,
    T2,
    B1,
    B2
};

template <typename Key, typename Value>
struct ArcNode
{
    Key key;
    Value value;
    ArcRegion region;
    ArcNode* prev = nullptr;
    ArcNode* next = nullptr;

    template <typename V>
    ArcNode(const Key& k, V&& v, ArcRegion r = ArcRegion::T1) 
        : key(k), value(std::forward<V>(v)), region(r) {} 
 
    void clearValue() {
        value = Value{};
    }
};

template <typename Key, typename Value>
class ArcList
{
public:
    using Node = ArcNode<Key, Value>;

    explicit ArcList() 
    {
        head_ = new Node(Key(), Value(), ArcRegion::T1); // Dummy
        tail_ = new Node(Key(), Value(), ArcRegion::T1); // Dummy
        head_->next = tail_;
        tail_->prev = head_;
    }

    ~ArcList() {
        delete head_;
        delete tail_;
    }

    bool isEmpty() const { return head_->next == tail_; }
    
    size_t size() const { return size_; }

    void addToHead(Node* node) {
        if (!node) return;
        node->next = head_->next;
        node->prev = head_;
        head_->next->prev = node;
        head_->next = node;
        size_++;
    }

    void remove(Node* node) {
        if (!node) return;
        node->next->prev = node->prev;
        node->prev->next = node->next;
        node->next = nullptr; // 安全置空
        node->prev = nullptr;
        size_--;
    }

    Node* pruneLeastRecent() {
        if (isEmpty()) return nullptr;
        Node* node = tail_->prev; // [Fix] tail_
        remove(node);
        return node;
    }

    void clear()
    {
        // 注意：这里只重置链表指针，节点内存由 Map 的 unique_ptr 释放
        size_ = 0;
        head_->next = tail_;
        tail_->prev = head_;
    }
    
private:
    size_t size_ = 0;
    Node* head_;
    Node* tail_;
};

template <typename Key, typename Value>
class ArcCache : public CachePolicy<Key, Value>
{
public:
    using Node = ArcNode<Key, Value>;
    using NodeMap = std::unordered_map<Key, std::unique_ptr<Node>>;

    explicit ArcCache(size_t capacity) 
        : capacity_(std::max(static_cast<size_t>(1), capacity))
        , p_(0) // 初始设为 0，让 ARC 自适应 (或 capacity/2 均可)
    {}

    void put(const Key& key, const Value& value) override { putInternal(key, value); }
    void put(const Key& key, Value&& value) override { putInternal(key, std::move(value)); }

    bool get(const Key& key, Value& value) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = nodeMap_.find(key);
        if (it != nodeMap_.end()) {
            Node* node = it->second.get();
            // 只有在 T1 或 T2 才算 Cache Hit
            if (node->region == ArcRegion::T1 || node->region == ArcRegion::T2) {
                value = node->value;
                moveNode(node, ArcRegion::T2); // 只要被访问，就去 T2
                return true;
            }
        }
        return false;
    }

    void clear() override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        nodeMap_.clear();
        listT1_.clear();
        listT2_.clear();
        listB1_.clear();
        listB2_.clear();
        p_ = 0;
    }

private:
    // ghostHitB2: 是否是因为命中 B2 而触发的 replace
    void replace(bool ghostHitB2) {
        size_t t1Size = listT1_.size();
        
        // 核心淘汰逻辑 (IBM ARC Paper)
        if (t1Size > 0 && 
           (t1Size > static_cast<size_t>(p_) || (ghostHitB2 && t1Size == static_cast<size_t>(p_)))) 
        {
            // 淘汰 T1 -> B1
            Node* node = listT1_.pruneLeastRecent();
            if (node) {
                node->region = ArcRegion::B1;
                node->clearValue();
                listB1_.addToHead(node);
            }
        }
        else {
            // 淘汰 T2 -> B2
            Node* node = listT2_.pruneLeastRecent();
            if (node) {
                node->region = ArcRegion::B2;
                node->clearValue();
                listB2_.addToHead(node);
            }
        }
    }

    void moveNode(Node* node, ArcRegion targetRegion) {
        // [Fix] 修复 switch 语法和逗号表达式
        switch (node->region) {
            case ArcRegion::T1: listT1_.remove(node); break;
            case ArcRegion::T2: listT2_.remove(node); break;
            case ArcRegion::B1: listB1_.remove(node); break;
            case ArcRegion::B2: listB2_.remove(node); break;
        }

        node->region = targetRegion;
        switch (targetRegion) { // [Fix] targetRegion
            case ArcRegion::T1: listT1_.addToHead(node); break;
            case ArcRegion::T2: listT2_.addToHead(node); break;
            case ArcRegion::B1: listB1_.addToHead(node); break;
            case ArcRegion::B2: listB2_.addToHead(node); break;
        }
    }

    void deleteLeastRecent(ArcList<Key, Value>& list) {
        Node* node = list.pruneLeastRecent(); // [Fix] . 操作符
        if (node) {
            nodeMap_.erase(node->key); // 彻底删除，释放内存
        }
    }

    template <typename V>
    void putInternal(const Key& key, V&& v) {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = nodeMap_.find(key);
        
        // --- Case 1: 全新数据 (Cold Miss) ---
        if (it == nodeMap_.end()) {
            size_t l1Size = listT1_.size() + listB1_.size();
            size_t l2Size = listT2_.size() + listB2_.size();

            // 1. 腾名录空间 (Ghost)
            if (l1Size == capacity_) {
                if (listT1_.size() < capacity_) {
                    deleteLeastRecent(listB1_);
                    replace(false); // 腾物理空间
                } else {
                    deleteLeastRecent(listT1_); // 特殊情况：T1 已满
                }
            }
            else if (l1Size < capacity_ && (l1Size + l2Size) >= capacity_) {
                if ((l1Size + l2Size) >= 2 * capacity_) {
                    deleteLeastRecent(listB2_);
                }
                replace(false); // 腾物理空间
            }

            // 2. 插入新数据 -> T1
            auto node = std::make_unique<Node>(key, std::forward<V>(v), ArcRegion::T1);
            Node* rawNode = node.get();
            listT1_.addToHead(rawNode);
            nodeMap_[key] = std::move(node);
            return;
        }

        // --- Case 2: 命中 ---
        Node* node = it->second.get();
        
        // 2.1 命中 T1 或 T2 (Cache Hit)
        if (node->region == ArcRegion::T1 || node->region == ArcRegion::T2) {
            node->value = std::forward<V>(v); // 更新值
            moveNode(node, ArcRegion::T2);
            return;
        }

        // 2.2 命中 B1 (Ghost Recency)
        if (node->region == ArcRegion::B1) {
            size_t b1Size = listB1_.size();
            size_t b2Size = listB2_.size();
            double delta = (b1Size >= b2Size) ? 1.0 : (double)b2Size / b1Size;
            p_ = std::min(static_cast<double>(capacity_), p_ + delta);
            
            replace(false); // 腾空间 (ghostHitB2 = false)
            
            // 复活: B1 -> T2
            node->value = std::forward<V>(v);
            moveNode(node, ArcRegion::T2);
            return;
        }

        // 2.3 命中 B2 (Ghost Frequency)
        if (node->region == ArcRegion::B2) {
            size_t b1Size = listB1_.size();
            size_t b2Size = listB2_.size();
            double delta = (b2Size >= b1Size) ? 1.0 : (double)b1Size / b2Size;
            p_ = std::max(0.0, p_ - delta);
            
            replace(true); // 腾空间 (ghostHitB2 = true)
            
            // 复活: B2 -> T2
            node->value = std::forward<V>(v);
            moveNode(node, ArcRegion::T2);
            return;
        }
    }

private:
    size_t capacity_;
    std::mutex mutex_;
    double p_;
    NodeMap nodeMap_;

    ArcList<Key, Value> listT1_;
    ArcList<Key, Value> listT2_;
    ArcList<Key, Value> listB1_;
    ArcList<Key, Value> listB2_;
};

} // namespace KzCache