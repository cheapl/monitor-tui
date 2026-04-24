#include "monitor.hpp"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <iphlpapi.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

#ifdef _WIN32
#define popen _popen
#define pclose _pclose
#endif

// ── helpers ────────────────────────────────────────────────────
static std::string trim(std::string s) {
    auto f = s.find_first_not_of(" \t\r\n");
    auto l = s.find_last_not_of(" \t\r\n");
    return (f == std::string::npos) ? "" : s.substr(f, l - f + 1);
}

// ── ctor ────────────────────────────────────────────────────────
Monitor::Monitor() {
    prev_net_t_ = std::chrono::steady_clock::now();
    update_cpu();   // seed prev_cpu_
    update_net();   // seed prev_net_
    update_gpu();
}

void Monitor::update() {
    update_cpu();
    update_mem();
    update_gpu();
    update_net();
}

// ── CPU ─────────────────────────────────────────────────────────
void Monitor::update_cpu() {
#ifdef _WIN32
    using NtQuerySystemInformationFn = LONG (WINAPI *)(ULONG, PVOID, ULONG, PULONG);

    struct ProcessorPerformanceInfo {
        LARGE_INTEGER idle_time;
        LARGE_INTEGER kernel_time;
        LARGE_INTEGER user_time;
        LARGE_INTEGER dpc_time;
        LARGE_INTEGER interrupt_time;
        ULONG interrupt_count;
    };

    static auto query_system_information =
        reinterpret_cast<NtQuerySystemInformationFn>(
            reinterpret_cast<void*>(
                GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQuerySystemInformation")));

    if (!query_system_information)
        return;

    SYSTEM_INFO sys_info;
    GetSystemInfo(&sys_info);
    DWORD processor_count = std::max<DWORD>(sys_info.dwNumberOfProcessors, 1);

    std::vector<ProcessorPerformanceInfo> perf(processor_count);
    ULONG bytes = 0;
    constexpr ULONG system_processor_performance_information = 8;
    LONG status = query_system_information(
        system_processor_performance_information,
        perf.data(),
        static_cast<ULONG>(perf.size() * sizeof(ProcessorPerformanceInfo)),
        &bytes);
    if (status < 0 || bytes < sizeof(ProcessorPerformanceInfo))
        return;

    size_t count = bytes / sizeof(ProcessorPerformanceInfo);
    std::vector<CpuRaw> cur;
    cur.reserve(count + 1);

    CpuRaw total;
    for (size_t i = 0; i < count; ++i) {
        CpuRaw r;
        r.user = static_cast<uint64_t>(perf[i].user_time.QuadPart);
        r.sys = static_cast<uint64_t>(perf[i].kernel_time.QuadPart);
        r.idle = static_cast<uint64_t>(perf[i].idle_time.QuadPart);
        total.user += r.user;
        total.sys += r.sys;
        total.idle += r.idle;
        cur.push_back(r);
    }
    cur.insert(cur.begin(), total);

    if (!prev_cpu_.empty() && cur.size() == prev_cpu_.size()) {
        cpu.cores.clear();
        for (size_t i = 0; i < cur.size(); ++i) {
            auto& c = cur[i];
            auto& p = prev_cpu_[i];
            uint64_t total_delta = (c.user + c.sys) - (p.user + p.sys);
            uint64_t idle_delta = c.idle - p.idle;
            float u = total_delta > 0
                ? std::clamp(1.f - static_cast<float>(idle_delta) / total_delta, 0.f, 1.f)
                : 0.f;
            if (i == 0) cpu.total = u;
            else cpu.cores.push_back(u);
        }
    }
    prev_cpu_ = cur;
#else
    std::ifstream f("/proc/stat");
    if (!f) return;

    std::vector<CpuRaw> cur;
    std::string line;
    while (std::getline(f, line)) {
        if (line.rfind("cpu", 0) != 0) break;
        std::istringstream ss(line);
        std::string name;
        CpuRaw r;
        ss >> name >> r.user >> r.nice >> r.sys >> r.idle
           >> r.iowait >> r.irq >> r.softirq >> r.steal;
        cur.push_back(r);
    }

    if (!prev_cpu_.empty() && cur.size() == prev_cpu_.size()) {
        cpu.cores.clear();
        for (size_t i = 0; i < cur.size(); ++i) {
            auto &c = cur[i]; auto &p = prev_cpu_[i];
            uint64_t tot = (c.user+c.nice+c.sys+c.idle+c.iowait+c.irq+c.softirq+c.steal)
                         - (p.user+p.nice+p.sys+p.idle+p.iowait+p.irq+p.softirq+p.steal);
            uint64_t idl = (c.idle+c.iowait) - (p.idle+p.iowait);
            float u = tot > 0 ? std::clamp(1.f - (float)idl/tot, 0.f, 1.f) : 0.f;
            if (i == 0) cpu.total = u;
            else        cpu.cores.push_back(u);
        }
    }
    prev_cpu_ = cur;
#endif
}

// ── Memory ──────────────────────────────────────────────────────
void Monitor::update_mem() {
#ifdef _WIN32
    MEMORYSTATUSEX state;
    state.dwLength = sizeof(state);
    if (!GlobalMemoryStatusEx(&state))
        return;

    uint64_t total_kb = state.ullTotalPhys / 1024;
    uint64_t avail_kb = state.ullAvailPhys / 1024;
    if (total_kb > 0) {
        mem.total = total_kb;
        mem.used = total_kb - avail_kb;
        mem.ratio = static_cast<float>(mem.used) / static_cast<float>(total_kb);
    }
#else
    std::ifstream f("/proc/meminfo");
    if (!f) return;

    uint64_t total = 0, avail = 0;
    std::string line;
    while (std::getline(f, line)) {
        std::istringstream ss(line);
        std::string key; uint64_t val; std::string unit;
        ss >> key >> val >> unit;
        if (key == "MemTotal:")     total = val;
        else if (key == "MemAvailable:") avail = val;
    }
    if (total > 0) {
        mem.total = total;
        mem.used  = total - avail;
        mem.ratio = (float)mem.used / (float)total;
    }
#endif
}

// ── GPU (nvidia-smi) ────────────────────────────────────────────
void Monitor::update_gpu() {
#ifdef _WIN32
    constexpr const char* nvidia_smi =
        "nvidia-smi --query-gpu=name,utilization.gpu,memory.used,"
        "memory.total,temperature.gpu --format=csv,noheader,nounits 2>NUL";
#else
    constexpr const char* nvidia_smi =
        "nvidia-smi --query-gpu=name,utilization.gpu,memory.used,"
        "memory.total,temperature.gpu --format=csv,noheader,nounits 2>/dev/null";
#endif
    FILE* p = popen(
        nvidia_smi, "r");
    if (!p) { gpu.present = false; return; }

    char buf[512] = {};
    bool got = fgets(buf, sizeof(buf), p) != nullptr;
    pclose(p);
    if (!got || buf[0] == '\0') { gpu.present = false; return; }

    // Split by commas
    std::string gpu_line(buf);
    std::istringstream ss{gpu_line};
    std::vector<std::string> parts;
    std::string tok;
    while (std::getline(ss, tok, ','))
        parts.push_back(trim(tok));

    if (parts.size() < 5) { gpu.present = false; return; }

    try {
        size_t n = parts.size();
        float  util  = std::stof(parts[n-4]);
        auto   mused = (uint64_t)std::stoul(parts[n-3]);
        auto   mtot  = (uint64_t)std::stoul(parts[n-2]);
        float  temp  = std::stof(parts[n-1]);

        std::string gname = parts[0];
        for (size_t i = 1; i + 4 < n; ++i) gname += ", " + parts[i];

        gpu.present   = true;
        gpu.name      = gname;
        gpu.usage     = std::clamp(util / 100.f, 0.f, 1.f);
        gpu.mem_used  = mused;
        gpu.mem_total = mtot;
        gpu.mem_ratio = mtot > 0 ? std::clamp((float)mused/(float)mtot, 0.f, 1.f) : 0.f;
        gpu.temp      = temp;
    } catch (...) {
        gpu.present = false;
    }
}

// ── Network ─────────────────────────────────────────────────────
void Monitor::update_net() {
#ifdef _WIN32
    auto now = std::chrono::steady_clock::now();

    ULONG table_size = 0;
    if (GetIfTable(nullptr, &table_size, FALSE) != ERROR_INSUFFICIENT_BUFFER)
        return;

    std::vector<unsigned char> table_buffer(table_size);
    auto* table = reinterpret_cast<PMIB_IFTABLE>(table_buffer.data());
    if (GetIfTable(table, &table_size, FALSE) != NO_ERROR)
        return;

    std::map<std::string, NetRaw> cur;
    for (DWORD i = 0; i < table->dwNumEntries; ++i) {
        const MIB_IFROW& row = table->table[i];
        if (row.dwType == IF_TYPE_SOFTWARE_LOOPBACK ||
            row.dwOperStatus != IF_OPER_STATUS_OPERATIONAL)
            continue;

        cur[std::to_string(row.dwIndex)] = {
            static_cast<uint64_t>(row.dwInOctets),
            static_cast<uint64_t>(row.dwOutOctets),
        };
    }

    if (!first_net_) {
        float dt = std::chrono::duration<float>(now - prev_net_t_).count();
        if (dt > 0.f) {
            uint64_t drx = 0, dtx = 0;
            for (auto& [iface, raw] : cur) {
                auto it = prev_net_.find(iface);
                if (it != prev_net_.end()) {
                    drx += raw.rx >= it->second.rx ? raw.rx - it->second.rx : 0;
                    dtx += raw.tx >= it->second.tx ? raw.tx - it->second.tx : 0;
                }
            }
            net.rx_bps = static_cast<float>(drx) / dt;
            net.tx_bps = static_cast<float>(dtx) / dt;
            float hi = std::max(net.rx_bps, net.tx_bps);
            if (hi > net.peak_bps)
                net.peak_bps = hi;
            else
                net.peak_bps = std::max(net.peak_bps * 0.99f, 1024.f * 1024.f);
        }
    }

    first_net_ = false;
    prev_net_ = cur;
    prev_net_t_ = now;
#else
    std::ifstream f("/proc/net/dev");
    if (!f) return;

    auto now = std::chrono::steady_clock::now();

    std::map<std::string, NetRaw> cur;
    std::string line;
    std::getline(f, line); // skip 2 header lines
    std::getline(f, line);

    while (std::getline(f, line)) {
        std::istringstream ss(line);
        std::string iface;
        NetRaw r;
        uint64_t dummy;
        ss >> iface >> r.rx;
        for (int i = 0; i < 7; ++i) ss >> dummy;
        ss >> r.tx;
        if (!iface.empty() && iface.back() == ':') iface.pop_back();
        if (iface != "lo") cur[iface] = r;
    }

    if (!first_net_) {
        float dt = std::chrono::duration<float>(now - prev_net_t_).count();
        if (dt > 0.f) {
            uint64_t drx = 0, dtx = 0;
            for (auto& [iface, raw] : cur) {
                auto it = prev_net_.find(iface);
                if (it != prev_net_.end()) {
                    drx += raw.rx - it->second.rx;
                    dtx += raw.tx - it->second.tx;
                }
            }
            net.rx_bps = (float)drx / dt;
            net.tx_bps = (float)dtx / dt;
            float hi = std::max(net.rx_bps, net.tx_bps);
            if (hi > net.peak_bps)
                net.peak_bps = hi;
            else
                net.peak_bps = std::max(net.peak_bps * 0.99f, 1024.f * 1024.f);
        }
    }

    first_net_  = false;
    prev_net_   = cur;
    prev_net_t_ = now;
#endif
}
