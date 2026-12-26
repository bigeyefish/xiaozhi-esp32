#ifndef WORKBENCH_PAGE_H_
#define WORKBENCH_PAGE_H_

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>

#include <esp_heap_caps.h>
#include <esp_lcd_panel_ops.h>
#include <esp_rom_sys.h>
#include <esp_timer.h>

#include "companion/companion_event_channel.h"

namespace potato_workbench {

struct RenderState {
    bool online = false;
    int volume = 0;
    int brightness = 0;
    WorkbenchSnapshot snapshot;
};

namespace detail {

constexpr int kWidth = 320;
constexpr int kHeight = 240;
constexpr int kStripHeight = 16;

// Convert 24-bit RGB to byte-swapped RGB565 (matching EmoteDisplay's swap=true ST7789 config).
constexpr uint16_t Rgb565(uint8_t r, uint8_t g, uint8_t b) {
    uint16_t c = static_cast<uint16_t>(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
    return static_cast<uint16_t>((c >> 8) | (c << 8));
}

constexpr uint16_t kBg = Rgb565(13, 17, 23);
constexpr uint16_t kTopBar = Rgb565(22, 27, 34);
constexpr uint16_t kCardBg = Rgb565(24, 31, 42);
constexpr uint16_t kCardBorder = Rgb565(48, 60, 78);
constexpr uint16_t kTextPrimary = Rgb565(240, 246, 252);
constexpr uint16_t kTextMuted = Rgb565(139, 148, 158);
constexpr uint16_t kGreen = Rgb565(63, 185, 80);
constexpr uint16_t kCyan = Rgb565(56, 189, 248);
constexpr uint16_t kAmber = Rgb565(245, 158, 11);
constexpr uint16_t kBarTrack = Rgb565(38, 48, 62);

// Compact 5x7 uppercase + digit + symbol font (5 columns, bit 0 = top row, bit 6 = bottom row).
inline void GetGlyph(char ch, uint8_t out[5]) {
    if (ch >= 'a' && ch <= 'z') {
        ch = static_cast<char>(ch - 'a' + 'A');
    }
    static constexpr uint8_t kBlank[5] = {0x00, 0x00, 0x00, 0x00, 0x00};
    static constexpr uint8_t kDigits[10][5] = {
        {0x3E, 0x51, 0x49, 0x45, 0x3E},  // 0
        {0x00, 0x42, 0x7F, 0x40, 0x00},  // 1
        {0x42, 0x61, 0x51, 0x49, 0x46},  // 2
        {0x21, 0x41, 0x45, 0x4B, 0x31},  // 3
        {0x18, 0x14, 0x12, 0x7F, 0x10},  // 4
        {0x27, 0x45, 0x45, 0x45, 0x39},  // 5
        {0x3C, 0x4A, 0x49, 0x49, 0x30},  // 6
        {0x01, 0x71, 0x09, 0x05, 0x03},  // 7
        {0x36, 0x49, 0x49, 0x49, 0x36},  // 8
        {0x06, 0x49, 0x49, 0x29, 0x1E},  // 9
    };
    static constexpr uint8_t kLetters[26][5] = {
        {0x7E, 0x11, 0x11, 0x11, 0x7E},  // A
        {0x7F, 0x49, 0x49, 0x49, 0x36},  // B
        {0x3E, 0x41, 0x41, 0x41, 0x22},  // C
        {0x7F, 0x41, 0x41, 0x22, 0x1C},  // D
        {0x7F, 0x49, 0x49, 0x49, 0x41},  // E
        {0x7F, 0x09, 0x09, 0x09, 0x01},  // F
        {0x3E, 0x41, 0x49, 0x49, 0x7A},  // G
        {0x7F, 0x08, 0x08, 0x08, 0x7F},  // H
        {0x00, 0x41, 0x7F, 0x41, 0x00},  // I
        {0x20, 0x40, 0x41, 0x3F, 0x01},  // J
        {0x7F, 0x08, 0x14, 0x22, 0x41},  // K
        {0x7F, 0x40, 0x40, 0x40, 0x40},  // L
        {0x7F, 0x02, 0x0C, 0x02, 0x7F},  // M
        {0x7F, 0x04, 0x08, 0x10, 0x7F},  // N
        {0x3E, 0x41, 0x41, 0x41, 0x3E},  // O
        {0x7F, 0x09, 0x09, 0x09, 0x06},  // P
        {0x3E, 0x41, 0x51, 0x21, 0x5E},  // Q
        {0x7F, 0x09, 0x19, 0x29, 0x46},  // R
        {0x46, 0x49, 0x49, 0x49, 0x31},  // S
        {0x01, 0x01, 0x7F, 0x01, 0x01},  // T
        {0x3F, 0x40, 0x40, 0x40, 0x3F},  // U
        {0x1F, 0x20, 0x40, 0x20, 0x1F},  // V
        {0x3F, 0x40, 0x38, 0x40, 0x3F},  // W
        {0x63, 0x14, 0x08, 0x14, 0x63},  // X
        {0x07, 0x08, 0x70, 0x08, 0x07},  // Y
        {0x61, 0x51, 0x49, 0x45, 0x43},  // Z
    };
    const uint8_t* src = kBlank;
    static constexpr uint8_t kColon[5] = {0x00, 0x36, 0x36, 0x00, 0x00};
    static constexpr uint8_t kDash[5] = {0x08, 0x08, 0x08, 0x08, 0x08};
    static constexpr uint8_t kDot[5] = {0x00, 0x60, 0x60, 0x00, 0x00};
    static constexpr uint8_t kSlash[5] = {0x20, 0x10, 0x08, 0x04, 0x02};
    static constexpr uint8_t kPercent[5] = {0x23, 0x13, 0x08, 0x64, 0x62};
    static constexpr uint8_t kLt[5] = {0x08, 0x14, 0x22, 0x41, 0x00};
    static constexpr uint8_t kGt[5] = {0x00, 0x41, 0x22, 0x14, 0x08};
    static constexpr uint8_t kHash[5] = {0x14, 0x7F, 0x14, 0x7F, 0x14};
    static constexpr uint8_t kUnderscore[5] = {0x40, 0x40, 0x40, 0x40, 0x40};
    static constexpr uint8_t kLParen[5] = {0x00, 0x1C, 0x22, 0x41, 0x00};
    static constexpr uint8_t kRParen[5] = {0x00, 0x41, 0x22, 0x1C, 0x00};

    if (ch >= '0' && ch <= '9') {
        src = kDigits[ch - '0'];
    } else if (ch >= 'A' && ch <= 'Z') {
        src = kLetters[ch - 'A'];
    } else if (ch == ':') {
        src = kColon;
    } else if (ch == '-') {
        src = kDash;
    } else if (ch == '.') {
        src = kDot;
    } else if (ch == '/') {
        src = kSlash;
    } else if (ch == '%') {
        src = kPercent;
    } else if (ch == '<') {
        src = kLt;
    } else if (ch == '>') {
        src = kGt;
    } else if (ch == '#') {
        src = kHash;
    } else if (ch == '_') {
        src = kUnderscore;
    } else if (ch == '(') {
        src = kLParen;
    } else if (ch == ')') {
        src = kRParen;
    }
    std::memcpy(out, src, 5);
}

class StripCanvas {
public:
    StripCanvas(uint16_t* buf, int y0, int h) : buf_(buf), y0_(y0), h_(h) {}

    void FillRect(int x, int y, int w, int h, uint16_t color) {
        int x1 = std::max(0, x);
        int x2 = std::min(kWidth, x + w);
        int y1 = std::max(y0_, y);
        int y2 = std::min(y0_ + h_, y + h);
        if (x1 >= x2 || y1 >= y2) {
            return;
        }
        for (int py = y1; py < y2; ++py) {
            uint16_t* row = buf_ + (py - y0_) * kWidth;
            for (int px = x1; px < x2; ++px) {
                row[px] = color;
            }
        }
    }

    void DrawRectBorder(int x, int y, int w, int h, uint16_t color) {
        FillRect(x, y, w, 1, color);
        FillRect(x, y + h - 1, w, 1, color);
        FillRect(x, y, 1, h, color);
        FillRect(x + w - 1, y, 1, h, color);
    }

    void DrawText(int x, int y, const char* text, int scale, uint16_t color) {
        if (!text || scale <= 0) {
            return;
        }
        int char_h = 7 * scale;
        if (y + char_h <= y0_ || y >= y0_ + h_) {
            return;
        }
        int cx = x;
        for (const char* p = text; *p != '\0'; ++p) {
            if (cx >= kWidth) {
                break;
            }
            uint8_t cols[5];
            GetGlyph(*p, cols);
            for (int col = 0; col < 5; ++col) {
                uint8_t bits = cols[col];
                if (bits == 0) {
                    continue;
                }
                for (int row = 0; row < 7; ++row) {
                    if (bits & (1U << row)) {
                        FillRect(cx + col * scale, y + row * scale, scale, scale, color);
                    }
                }
            }
            cx += 6 * scale;
        }
    }

    void DrawProgressBar(int x, int y, int w, int h, int pct, uint16_t fill_color) {
        pct = std::clamp(pct, 0, 100);
        FillRect(x, y, w, h, kBarTrack);
        int fill_w = (w * pct) / 100;
        if (fill_w > 0) {
            FillRect(x, y, fill_w, h, fill_color);
        }
    }

private:
    uint16_t* buf_;
    int y0_;
    int h_;
};

inline std::string SanitizeAscii(const std::string& raw, size_t max_len) {
    std::string out;
    out.reserve(std::min(raw.size(), max_len));
    for (unsigned char c : raw) {
        if (out.size() >= max_len) {
            break;
        }
        if (c >= 0x20 && c <= 0x7E) {
            out.push_back(static_cast<char>(c));
        } else if (out.empty() || out.back() != ' ') {
            out.push_back(' ');
        }
    }
    while (!out.empty() && out.back() == ' ') {
        out.pop_back();
    }
    return out;
}

}  // namespace detail

inline void Render(esp_lcd_panel_handle_t panel, const RenderState& st) {
    if (panel == nullptr) {
        return;
    }
    auto* strip = static_cast<uint16_t*>(
        heap_caps_malloc(detail::kWidth * detail::kStripHeight * sizeof(uint16_t),
                         MALLOC_CAP_DMA | MALLOC_CAP_8BIT));
    if (strip == nullptr) {
        strip = static_cast<uint16_t*>(
            heap_caps_malloc(detail::kWidth * detail::kStripHeight * sizeof(uint16_t),
                             MALLOC_CAP_8BIT));
    }
    if (strip == nullptr) {
        return;
    }

    // Format local clock from PC-synced epoch_ms + elapsed uptime.
    char time_buf[32] = "--:--:--";
    char date_buf[48] = "SYNCING CLOCK...";
    if (st.snapshot.valid && st.snapshot.epoch_ms > 0) {
        int64_t now_uptime = esp_timer_get_time() / 1000;
        int64_t delta_ms = std::max<int64_t>(0, now_uptime - st.snapshot.fetched_uptime_ms);
        time_t local_sec = static_cast<time_t>(
            (st.snapshot.epoch_ms + delta_ms) / 1000 +
            static_cast<int64_t>(st.snapshot.tz_offset_min) * 60);
        struct tm tm_val = {};
        gmtime_r(&local_sec, &tm_val);
        static constexpr const char* kWdays[7] = {"SUN", "MON", "TUE", "WED", "THU", "FRI", "SAT"};
        unsigned hr = static_cast<unsigned>(tm_val.tm_hour) % 24U;
        unsigned mn = static_cast<unsigned>(tm_val.tm_min) % 60U;
        unsigned sc = static_cast<unsigned>(tm_val.tm_sec) % 60U;
        unsigned yr = static_cast<unsigned>(tm_val.tm_year + 1900) % 10000U;
        unsigned mo = static_cast<unsigned>(tm_val.tm_mon + 1) % 100U;
        unsigned dy = static_cast<unsigned>(tm_val.tm_mday) % 100U;
        std::snprintf(time_buf, sizeof(time_buf), "%02u:%02u:%02u", hr, mn, sc);
        std::snprintf(date_buf, sizeof(date_buf), "%04u-%02u-%02u  %s",
                      yr, mo, dy, kWdays[static_cast<unsigned>(tm_val.tm_wday) % 7U]);
    }

    char jobs_line[64];
    std::snprintf(jobs_line, sizeof(jobs_line), "ACTIVE: %d   APPROVAL: %d",
                  std::clamp(st.snapshot.active_jobs, 0, 999),
                  std::clamp(st.snapshot.pending_approvals, 0, 999));

    std::string focus_line = "ALL CLEAR - IDLE";
    if (!st.snapshot.focus_label.empty()) {
        std::string lbl = detail::SanitizeAscii(st.snapshot.focus_label, 22);
        std::string status = detail::SanitizeAscii(st.snapshot.focus_status, 12);
        if (!lbl.empty()) {
            focus_line = "JOB: " + lbl;
            if (!status.empty()) {
                focus_line += " (" + status + ")";
            }
        } else if (st.snapshot.active_jobs > 0) {
            focus_line = "CODING AGENT RUNNING";
        }
    } else if (st.snapshot.pending_approvals > 0) {
        focus_line = "WAITING FOR APPROVAL";
    } else if (st.snapshot.active_jobs > 0) {
        focus_line = "CODING AGENT RUNNING";
    }

    uint16_t jobs_color = detail::kGreen;
    if (st.snapshot.pending_approvals > 0) {
        jobs_color = detail::kAmber;
    } else if (st.snapshot.active_jobs > 0) {
        jobs_color = detail::kCyan;
    }

    char vol_buf[16];
    char bri_buf[16];
    std::snprintf(vol_buf, sizeof(vol_buf), "%3d%%", std::clamp(st.volume, 0, 100));
    std::snprintf(bri_buf, sizeof(bri_buf), "%3d%%", std::clamp(st.brightness, 0, 100));

    for (int y0 = 0; y0 < detail::kHeight; y0 += detail::kStripHeight) {
        int h = std::min(detail::kStripHeight, detail::kHeight - y0);
        detail::StripCanvas cv(strip, y0, h);

        // Background
        cv.FillRect(0, 0, detail::kWidth, detail::kHeight, detail::kBg);

        // Top bar
        cv.FillRect(0, 0, detail::kWidth, 26, detail::kTopBar);
        cv.DrawText(12, 9, "POTATO WORKBENCH", 1, detail::kTextPrimary);
        cv.FillRect(244, 9, 8, 8, st.online ? detail::kGreen : detail::kAmber);
        cv.DrawText(258, 9, st.online ? "ONLINE" : "OFFLINE", 1,
                    st.online ? detail::kGreen : detail::kAmber);

        // Big digital clock (centered: 8 chars * 6 * 4 = 192px -> x = 64)
        cv.DrawText(64, 40, time_buf, 4, detail::kTextPrimary);
        cv.DrawText(82, 78, date_buf, 2, detail::kTextMuted);

        // Jobs card
        cv.FillRect(14, 104, 292, 58, detail::kCardBg);
        cv.DrawRectBorder(14, 104, 292, 58, detail::kCardBorder);
        cv.DrawText(24, 114, jobs_line, 2, jobs_color);
        cv.DrawText(24, 142, focus_line.c_str(), 1, detail::kTextPrimary);

        // Volume & Brightness bars
        cv.DrawText(16, 176, "VOL", 1, detail::kTextMuted);
        cv.DrawProgressBar(52, 175, 212, 10, st.volume, detail::kCyan);
        cv.DrawText(272, 176, vol_buf, 1, detail::kTextPrimary);

        cv.DrawText(16, 198, "BRI", 1, detail::kTextMuted);
        cv.DrawProgressBar(52, 197, 212, 10, st.brightness, detail::kAmber);
        cv.DrawText(272, 198, bri_buf, 1, detail::kTextPrimary);

        // Bottom hint
        cv.DrawText(66, 222, "< SWIPE TO RETURN TO EMOTE >", 1, detail::kTextMuted);

        esp_lcd_panel_draw_bitmap(panel, 0, y0, detail::kWidth, y0 + h, strip);
        // 10KB strip @ 80MHz SPI finishes in ~1.0ms; wait 1.5ms before reusing strip buffer.
        esp_rom_delay_us(1500);
    }

    heap_caps_free(strip);
}

}  // namespace potato_workbench

#endif  // WORKBENCH_PAGE_H_
