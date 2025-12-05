实现了LRU及LRU-K，LFU(使用频率封顶策略优化)，ARC(标准(应该)理论实现)，以及hash分片(使用BitMaxer避免数据倾斜)
benchmark.cpp是测试代码，自测的话性能还不错
