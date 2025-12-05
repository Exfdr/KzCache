#pragma once

namespace KzCache {

template <typename Key, typename Value>
class CachePolicy 
{
public:
    virtual ~CachePolicy() = default;

    //引用传出，避免返回值的拷贝
    virtual bool get(const Key& key, Value& value) = 0;

    //重载 put：处理左值 (拷贝)
    virtual void put(const Key& key, const Value& value) = 0;
    
    //重载 put：处理右值 (移动)
    virtual void put(const Key& key, Value&& value) = 0;

    virtual void clear() = 0;
};

} // namespace KzCache