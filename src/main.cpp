#include "monitor.hpp"

#include <ftxui/component/component.hpp>
#include <ftxui/component/event.hpp>
#include <ftxui/component/screen_interactive.hpp>
#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/color.hpp>

#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>

using namespace ftxui;

// ── format helpers ──────────────────────────────────────────────
static std::string sfmt(const char* fmt, ...) {
    char buf[256];
    va_list a; va_start(a, fmt);
    vsnprintf(buf, sizeof(buf), fmt, a);
    va_end(a);
    return buf;
}

static std::string fmt_bps(float bps) {
    if (bps >= 1e9f) return sfmt("%6.2f GB/s", bps/1e9f);
    if (bps >= 1e6f) return sfmt("%6.2f MB/s", bps/1e6f);
    if (bps >= 1e3f) return sfmt("%6.2f KB/s", bps/1e3f);
    return sfmt("%6.0f  B/s", bps);
}

static std::string fmt_kb(uint64_t kb) {
    if (kb >= 1024*1024) return sfmt("%.2f GB", kb/1048576.0);
    if (kb >= 1024)      return sfmt("%.1f MB", kb/1024.0);
    return sfmt("%llu KB", (unsigned long long)kb);
}

// ── theme ────────────────────────────────────────────────────────
struct Theme {
    bool dark;
    Color bg, fg, dim;
    Color cpu_col, mem_col, gpu_col;
    Color net_rx, net_tx;
    Color hi, mid, lo;        // gauge usage tiers
    Color title;
};

static Color usage_color(float r, const Theme& t) {
    if (r > 0.85f) return t.hi;
    if (r > 0.50f) return t.mid;
    return t.lo;
}

static Theme make_dark() {
    return {
        /*dark*/true,
        Color::Black, Color::White, Color::GrayDark,
        /*cpu*/Color::CyanLight, /*mem*/Color::GreenLight, /*gpu*/Color::MagentaLight,
        /*rx*/Color::CyanLight,  /*tx*/Color::YellowLight,
        /*hi*/Color::RedLight, /*mid*/Color::YellowLight, /*lo*/Color::GreenLight,
        /*title*/Color::White,
    };
}

static Theme make_light() {
    return {
        /*dark*/false,
        Color::White, Color::Black, Color::GrayDark,
        /*cpu*/Color::Blue, /*mem*/Color::Green, /*gpu*/Color::Magenta,
        /*rx*/Color::Blue,  /*tx*/Color::Yellow,
        /*hi*/Color::Red, /*mid*/Color::Yellow, /*lo*/Color::Green,
        /*title*/Color::Black,
    };
}

// ── gauge row builders ───────────────────────────────────────────

// Single gauge row:   LABEL  [██████░░░░░░░░░]  VALUE_STR
static Element gauge_row(const std::string& label, float ratio,
                          const std::string& val,  Color bar_col,
                          const Theme& t,
                          int label_w = 8, int val_w = 18) {
    return hbox({
        text(label)     | color(t.fg)   | size(WIDTH, EQUAL, label_w),
        gauge(ratio)    | color(bar_col) | flex,
        text(" " + val) | color(t.fg)   | size(WIDTH, EQUAL, val_w),
    });
}

// Compact core pair for 2-column CPU layout
static Element core_pair(int left_i, float left_u,
                          int right_i, float right_u,
                          bool has_right, const Theme& t) {
    auto make_half = [&](int idx, float u) {
        Color c = usage_color(u, t);
        return hbox({
            text(sfmt("%-7s", sfmt("Core%2d", idx).c_str())) | color(t.dim),
            gauge(u) | color(c) | flex,
            text(sfmt(" %5.1f%%", u*100)) | color(t.fg) | size(WIDTH, EQUAL, 8),
        }) | flex;
    };

    if (has_right)
        return hbox({ make_half(left_i, left_u), text(" "), make_half(right_i, right_u) });
    else
        return hbox({ make_half(left_i, left_u), filler() });
}

// ── full UI ──────────────────────────────────────────────────────
static Element build_ui(const Monitor& m, const Theme& t) {
    Elements root;

    // ── header ──────────────────────────────────────────────────
    root.push_back(
        hbox({
            text("  System Monitor") | bold | color(t.title),
            filler(),
            text("[t] Theme  [q] Quit  ") | color(t.dim),
        })
    );
    root.push_back(separator());

    // ── CPU ─────────────────────────────────────────────────────
    {
        Elements ce;
        ce.push_back(text("  CPU") | bold | color(t.title));
        ce.push_back(
            gauge_row("  Total ", m.cpu.total,
                sfmt("%5.1f%%", m.cpu.total*100),
                usage_color(m.cpu.total, t), t)
        );

        int n = (int)m.cpu.cores.size();
        int cols = n > 4 ? 2 : 1;
        int per_col = (n + cols - 1) / cols;

        if (cols == 1) {
            for (int i = 0; i < n; ++i) {
                Color c = usage_color(m.cpu.cores[i], t);
                ce.push_back(
                    gauge_row(sfmt("  Core%2d", i), m.cpu.cores[i],
                        sfmt("%5.1f%%", m.cpu.cores[i]*100), c, t)
                );
            }
        } else {
            for (int i = 0; i < per_col; ++i) {
                int j = i + per_col;
                ce.push_back(core_pair(i, m.cpu.cores[i],
                                       j, j < n ? m.cpu.cores[j] : 0.f,
                                       j < n, t));
            }
        }
        root.push_back(vbox(ce) | border);
    }

    // ── Memory ──────────────────────────────────────────────────
    {
        std::string info = fmt_kb(m.mem.used) + " / " + fmt_kb(m.mem.total)
                         + sfmt("  %5.1f%%", m.mem.ratio*100);
        root.push_back(
            vbox({
                text("  Memory") | bold | color(t.title),
                gauge_row("  RAM   ", m.mem.ratio, info,
                    usage_color(m.mem.ratio, t), t, 8, 28),
            }) | border
        );
    }

    // ── GPU ─────────────────────────────────────────────────────
    if (m.gpu.present) {
        std::string vram = sfmt("%llu / %llu MiB  %5.1f%%",
            (unsigned long long)m.gpu.mem_used,
            (unsigned long long)m.gpu.mem_total,
            m.gpu.mem_ratio * 100);
        root.push_back(
            vbox({
                hbox({
                    text("  GPU") | bold | color(t.title),
                    text("  " + m.gpu.name) | color(t.dim),
                    filler(),
                    text(sfmt("%.0f°C  ", m.gpu.temp)) | color(t.fg),
                }),
                gauge_row("  Core  ", m.gpu.usage,
                    sfmt("%5.1f%%", m.gpu.usage*100),
                    usage_color(m.gpu.usage, t), t),
                gauge_row("  VRAM  ", m.gpu.mem_ratio, vram,
                    usage_color(m.gpu.mem_ratio, t), t, 8, 30),
            }) | border
        );
    }

    // ── Network ─────────────────────────────────────────────────
    {
        float peak = std::max(m.net.peak_bps, 1.f);
        float rx_r = std::clamp(m.net.rx_bps / peak, 0.f, 1.f);
        float tx_r = std::clamp(m.net.tx_bps / peak, 0.f, 1.f);
        root.push_back(
            vbox({
                text("  Network") | bold | color(t.title),
                gauge_row("  ↓ Recv", rx_r, fmt_bps(m.net.rx_bps), t.net_rx, t),
                gauge_row("  ↑ Send", tx_r, fmt_bps(m.net.tx_bps), t.net_tx, t),
            }) | border
        );
    }

    auto content = vbox(root) | flex;
    return t.dark ? (content | bgcolor(Color::Black)) : content;
}

// ── main ─────────────────────────────────────────────────────────
int main() {
    Monitor        monitor;
    std::mutex     mtx;
    std::atomic    running{true};
    bool           dark = false;

    auto screen = ScreenInteractive::Fullscreen();

    auto renderer = Renderer([&] {
        std::lock_guard lock(mtx);
        return build_ui(monitor, dark ? make_dark() : make_light());
    });

    auto root = CatchEvent(renderer, [&](Event e) -> bool {
        if (e == Event::Character('q') || e == Event::Character('Q')) {
            running = false;
            screen.ExitLoopClosure()();
            return true;
        }
        if (e == Event::Character('t') || e == Event::Character('T')) {
            dark = !dark;
            return true;
        }
        return false;
    });

    std::thread worker([&] {
        while (running) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1000));
            if (!running) break;
            { std::lock_guard lock(mtx); monitor.update(); }
            screen.PostEvent(Event::Custom);
        }
    });

    screen.Loop(root);
    running = false;
    worker.join();
}
