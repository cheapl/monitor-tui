#pragma once
#include <chrono>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

struct CpuInfo {
    float total = 0.f;
    std::vector<float> cores;
};

struct MemInfo {
    float ratio    = 0.f;
    uint64_t used  = 0;   // kB
    uint64_t total = 0;   // kB
};

struct GpuInfo {
    bool        present   = false;
    std::string name;
    float       usage     = 0.f;   // 0-1
    float       mem_ratio = 0.f;
    uint64_t    mem_used  = 0;     // MiB
    uint64_t    mem_total = 0;     // MiB
    float       temp      = 0.f;   // °C
};

struct NetInfo {
    float rx_bps   = 0.f;
    float tx_bps   = 0.f;
    float peak_bps = 1024.f * 1024.f;   // auto-scaling ceiling
};

// ---------------------------------------------------------------
class Monitor {
public:
    Monitor();
    void update();

    CpuInfo cpu;
    MemInfo mem;
    GpuInfo gpu;
    NetInfo net;

private:
    struct CpuRaw {
        uint64_t user=0, nice=0, sys=0, idle=0,
                 iowait=0, irq=0, softirq=0, steal=0;
    };
    std::vector<CpuRaw> prev_cpu_;

    struct NetRaw { uint64_t rx=0, tx=0; };
    std::map<std::string, NetRaw>          prev_net_;
    std::chrono::steady_clock::time_point  prev_net_t_;
    bool first_net_ = true;

    void update_cpu();
    void update_mem();
    void update_gpu();
    void update_net();
};
