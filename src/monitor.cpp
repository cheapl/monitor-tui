#include "monitor.hpp"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>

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
}

// ── Memory ──────────────────────────────────────────────────────
void Monitor::update_mem() {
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
}

// ── GPU (nvidia-smi) ────────────────────────────────────────────
void Monitor::update_gpu() {
    FILE* p = popen(
        "nvidia-smi --query-gpu=name,utilization.gpu,memory.used,"
        "memory.total,temperature.gpu --format=csv,noheader,nounits 2>/dev/null", "r");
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
}
