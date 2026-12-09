#include "ui_theme.hpp"

#include <algorithm>
#include <cmath>

namespace ui_theme {

namespace {

inline Uint8 lerpU8(Uint8 a, Uint8 b, float t) {
    float v = static_cast<float>(a) + (static_cast<float>(b) - static_cast<float>(a)) * t;
    if (v < 0.0f) return 0;
    if (v > 255.0f) return 255;
    return static_cast<Uint8>(v + 0.5f);
}

inline SDL_Color withAlpha(SDL_Color c, Uint8 a) {
    c.a = a;
    return c;
}

} // namespace

void fillGradientV(SDL_Renderer* r, int x, int y, int w, int h, SDL_Color top, SDL_Color bottom) {
    if (w <= 0 || h <= 0) return;
    // Draw in 2px bands for ultra-low draw call overhead while staying silky smooth
    const int step = (h > 40) ? 2 : 1;
    for (int row = 0; row < h; row += step) {
        float t = static_cast<float>(row) / static_cast<float>(std::max(1, h - 1));
        SDL_SetRenderDrawColor(r,
                               lerpU8(top.r, bottom.r, t),
                               lerpU8(top.g, bottom.g, t),
                               lerpU8(top.b, bottom.b, t),
                               lerpU8(top.a, bottom.a, t));
        SDL_Rect strip{x, y + row, w, std::min(step, h - row)};
        SDL_RenderFillRect(r, &strip);
    }
}

void fillGradientH(SDL_Renderer* r, int x, int y, int w, int h, SDL_Color left, SDL_Color right) {
    if (w <= 0 || h <= 0) return;
    const int step = (w > 64) ? 4 : 2;
    for (int col = 0; col < w; col += step) {
        float t = static_cast<float>(col) / static_cast<float>(std::max(1, w - 1));
        SDL_SetRenderDrawColor(r,
                               lerpU8(left.r, right.r, t),
                               lerpU8(left.g, right.g, t),
                               lerpU8(left.b, right.b, t),
                               lerpU8(left.a, right.a, t));
        SDL_Rect strip{x + col, y, std::min(step, w - col), h};
        SDL_RenderFillRect(r, &strip);
    }
}

void fillCircle(SDL_Renderer* r, int cx, int cy, int radius, SDL_Color c) {
    if (radius <= 0) return;
    SDL_SetRenderDrawColor(r, c.r, c.g, c.b, c.a);
    for (int dy = -radius; dy <= radius; ++dy) {
        int dx = static_cast<int>(std::sqrt(static_cast<double>(radius * radius - dy * dy)) + 0.5);
        SDL_RenderDrawLine(r, cx - dx, cy + dy, cx + dx, cy + dy);
    }
}

void drawCircleOutline(SDL_Renderer* r, int cx, int cy, int radius, SDL_Color c, int thickness) {
    if (radius <= 0 || thickness <= 0) return;
    SDL_SetRenderDrawColor(r, c.r, c.g, c.b, c.a);
    int innerR = std::max(0, radius - thickness);
    int outerSq = radius * radius;
    int innerSq = innerR * innerR;
    for (int dy = -radius; dy <= radius; ++dy) {
        int dySq = dy * dy;
        int outerX = static_cast<int>(std::sqrt(static_cast<double>(std::max(0, outerSq - dySq))) + 0.5);
        if (dySq >= innerSq) {
            SDL_RenderDrawLine(r, cx - outerX, cy + dy, cx + outerX, cy + dy);
        } else {
            int innerX = static_cast<int>(std::sqrt(static_cast<double>(innerSq - dySq)) + 0.5);
            SDL_RenderDrawLine(r, cx - outerX, cy + dy, cx - innerX, cy + dy);
            SDL_RenderDrawLine(r, cx + innerX, cy + dy, cx + outerX, cy + dy);
        }
    }
}

void fillRoundedRect(SDL_Renderer* r, int x, int y, int w, int h, int radius, SDL_Color c) {
    if (w <= 0 || h <= 0) return;
    int rad = std::min(radius, std::min(w / 2, h / 2));
    SDL_SetRenderDrawColor(r, c.r, c.g, c.b, c.a);
    if (rad <= 1) {
        SDL_Rect full{x, y, w, h};
        SDL_RenderFillRect(r, &full);
        return;
    }

    // Center vertical band
    SDL_Rect mid{x, y + rad, w, h - 2 * rad};
    if (mid.h > 0) SDL_RenderFillRect(r, &mid);

    // Top and bottom rounded caps scanline by scanline
    for (int i = 0; i < rad; ++i) {
        int dy = rad - 1 - i;
        int dx = static_cast<int>(std::sqrt(static_cast<double>(rad * rad - dy * dy)) + 0.5);
        int inset = rad - dx;
        int lx = x + inset;
        int rx = x + w - 1 - inset;
        SDL_RenderDrawLine(r, lx, y + i, rx, y + i);
        SDL_RenderDrawLine(r, lx, y + h - 1 - i, rx, y + h - 1 - i);
    }
}

void drawRoundedOutline(SDL_Renderer* r, int x, int y, int w, int h, int radius, SDL_Color c, int thickness) {
    if (w <= 0 || h <= 0 || thickness <= 0) return;
    int rad = std::min(radius, std::min(w / 2, h / 2));
    SDL_SetRenderDrawColor(r, c.r, c.g, c.b, c.a);

    for (int t = 0; t < thickness; ++t) {
        int bx = x + t;
        int by = y + t;
        int bw = w - 2 * t;
        int bh = h - 2 * t;
        int brad = std::max(0, rad - t);
        if (bw <= 1 || bh <= 1) break;

        // Straight edges
        SDL_RenderDrawLine(r, bx + brad, by, bx + bw - 1 - brad, by);
        SDL_RenderDrawLine(r, bx + brad, by + bh - 1, bx + bw - 1 - brad, by + bh - 1);
        SDL_RenderDrawLine(r, bx, by + brad, bx, by + bh - 1 - brad);
        SDL_RenderDrawLine(r, bx + bw - 1, by + brad, bx + bw - 1, by + bh - 1 - brad);

        // 4 corner arcs
        for (int i = 0; i < brad; ++i) {
            int dy = brad - i;
            int dx = static_cast<int>(std::sqrt(static_cast<double>(brad * brad - dy * dy)) + 0.5);
            int inset = brad - dx;
            SDL_RenderDrawPoint(r, bx + inset, by + i);
            SDL_RenderDrawPoint(r, bx + bw - 1 - inset, by + i);
            SDL_RenderDrawPoint(r, bx + inset, by + bh - 1 - i);
            SDL_RenderDrawPoint(r, bx + bw - 1 - inset, by + bh - 1 - i);
            // Fill horizontal gap on steep parts
            SDL_RenderDrawPoint(r, bx + i, by + inset);
            SDL_RenderDrawPoint(r, bx + bw - 1 - i, by + inset);
            SDL_RenderDrawPoint(r, bx + i, by + bh - 1 - inset);
            SDL_RenderDrawPoint(r, bx + bw - 1 - i, by + bh - 1 - inset);
        }
    }
}

void drawElevatedCard(SDL_Renderer* r, int x, int y, int w, int h, int radius, bool selected, SDL_Color accent) {
    // Soft ambient drop shadow
    fillRoundedRect(r, x + 2, y + 4, w, h, radius, {0, 0, 0, 120});

    if (selected) {
        // Soft OLED outer neon glow (2 translucent layers)
        drawRoundedOutline(r, x - 3, y - 3, w + 6, h + 6, radius + 3, withAlpha(accent, 42), 2);
        drawRoundedOutline(r, x - 1, y - 1, w + 2, h + 2, radius + 1, withAlpha(accent, 95), 1);

        fillRoundedRect(r, x, y, w, h, radius, kSurfaceCardHi);
        // Subtle top inner sheen
        fillGradientH(r, x + radius, y + 1, w - 2 * radius, 2,
                      withAlpha(accent, 180), withAlpha(kAccentEmerald, 140));
        // Left vertical accent pillar
        fillRoundedRect(r, x + 5, y + 16, 4, h - 32, 2, accent);
        drawRoundedOutline(r, x, y, w, h, radius, accent, 2);
    } else {
        fillRoundedRect(r, x, y, w, h, radius, kSurfaceCard);
        // Subtle top highlight edge
        SDL_SetRenderDrawColor(r, 56, 76, 106, 75);
        SDL_RenderDrawLine(r, x + radius, y + 1, x + w - radius, y + 1);
        drawRoundedOutline(r, x, y, w, h, radius, kBorderSubtle, 1);
    }
}

void drawLensEmblem(SDL_Renderer* r, int cx, int cy, int radius, SDL_Color ringColor, bool liveDot, bool ptzArrows) {
    // Outer anodized housing
    fillCircle(r, cx, cy, radius, {12, 18, 30, 255});
    drawCircleOutline(r, cx, cy, radius, {48, 64, 88, 255}, 2);

    // Accent optical ring
    int r1 = radius * 78 / 100;
    fillCircle(r, cx, cy, r1, {8, 13, 22, 255});
    drawCircleOutline(r, cx, cy, r1, ringColor, 2);

    // Secondary emerald inner ring
    int r2 = radius * 56 / 100;
    fillCircle(r, cx, cy, r2, {6, 22, 34, 255});
    drawCircleOutline(r, cx, cy, r2, withAlpha(kAccentEmerald, 180), 1);

    // Sapphire glass core + optical glint
    int r3 = radius * 32 / 100;
    fillCircle(r, cx, cy, r3, {4, 8, 16, 255});
    if (radius >= 16) {
        fillCircle(r, cx - r3 / 2, cy - r3 / 2, std::max(2, radius / 9), {200, 244, 255, 220});
    }

    // Small red LIVE LED
    if (liveDot) {
        int dx = radius * 62 / 100;
        int dy = -radius * 62 / 100;
        fillCircle(r, cx + dx, cy + dy, std::max(3, radius / 7), withAlpha(kAccentRed, 90));
        fillCircle(r, cx + dx, cy + dy, std::max(2, radius / 10), kAccentRed);
    }

    // Tiny directional ticks around rim for PTZ cameras
    if (ptzArrows && radius >= 22) {
        SDL_SetRenderDrawColor(r, ringColor.r, ringColor.g, ringColor.b, 220);
        int d = radius + 4;
        SDL_Rect topTick{cx - 3, cy - d, 6, 2};
        SDL_Rect botTick{cx - 3, cy + d - 1, 6, 2};
        SDL_Rect lftTick{cx - d, cy - 3, 2, 6};
        SDL_Rect rgtTick{cx + d - 1, cy - 3, 2, 6};
        SDL_RenderFillRect(r, &topTick);
        SDL_RenderFillRect(r, &botTick);
        SDL_RenderFillRect(r, &lftTick);
        SDL_RenderFillRect(r, &rgtTick);
    }
}

void drawRadarSpinner(SDL_Renderer* r, int cx, int cy, int radius, int64_t timeMs, SDL_Color color) {
    drawCircleOutline(r, cx, cy, radius, withAlpha(color, 70), 1);
    drawCircleOutline(r, cx, cy, radius * 2 / 3, withAlpha(color, 55), 1);
    drawCircleOutline(r, cx, cy, radius / 3, withAlpha(color, 45), 1);

    double angle = (static_cast<double>(timeMs % 1600) / 1600.0) * 6.2831853;
    // Draw trailing sweep lines
    for (int trail = 0; trail < 6; ++trail) {
        double a = angle - trail * 0.14;
        int ex = cx + static_cast<int>(std::cos(a) * (radius - 1));
        int ey = cy + static_cast<int>(std::sin(a) * (radius - 1));
        Uint8 alpha = static_cast<Uint8>(std::max(30, 230 - trail * 36));
        SDL_SetRenderDrawColor(r, color.r, color.g, color.b, alpha);
        SDL_RenderDrawLine(r, cx, cy, ex, ey);
    }
    fillCircle(r, cx, cy, 3, color);
}

void drawWifiIcon(SDL_Renderer* r, int x, int y, bool connected) {
    SDL_Color col = connected ? kAccentEmerald : kAccentRed;
    SDL_SetRenderDrawColor(r, col.r, col.g, col.b, 255);
    // 4 ascending signal bars
    const int heights[4] = {4, 7, 10, 14};
    for (int i = 0; i < 4; ++i) {
        if (!connected && i > 0) {
            SDL_SetRenderDrawColor(r, 70, 82, 100, 180);
        }
        SDL_Rect bar{x + i * 5, y + 14 - heights[i], 3, heights[i]};
        SDL_RenderFillRect(r, &bar);
    }
}

void drawBatteryIcon(SDL_Renderer* r, int x, int y, int percent, bool charging) {
    int pct = std::max(0, std::min(100, percent));
    SDL_Color frameCol = charging ? kAccentEmerald : kTextSecondary;
    SDL_Color fillCol = charging ? kAccentEmerald : (pct <= 20 ? kAccentRed : (pct <= 40 ? kAccentAmber : kAccentEmerald));

    // Battery body 24x13 + terminal nub 2x5
    drawRoundedOutline(r, x, y + 1, 24, 13, 2, frameCol, 1);
    SDL_SetRenderDrawColor(r, frameCol.r, frameCol.g, frameCol.b, 255);
    SDL_Rect nub{x + 24, y + 5, 2, 5};
    SDL_RenderFillRect(r, &nub);

    int fillW = (20 * pct) / 100;
    if (fillW > 0) {
        SDL_SetRenderDrawColor(r, fillCol.r, fillCol.g, fillCol.b, 255);
        SDL_Rect fill{x + 2, y + 3, fillW, 9};
        SDL_RenderFillRect(r, &fill);
    }
}

int drawPillTag(SDL_Renderer* r,
                TTF_Font* fontSmall,
                const TextDrawFn& drawText,
                const TextMeasureFn& measureText,
                int x, int y,
                const std::string& text,
                SDL_Color bgColor,
                SDL_Color borderColor,
                SDL_Color textColor) {
    int tw = measureText(fontSmall, text);
    int pw = tw + 18;
    int ph = 22;
    fillRoundedRect(r, x, y, pw, ph, 11, bgColor);
    drawRoundedOutline(r, x, y, pw, ph, 11, borderColor, 1);
    drawText(fontSmall, text, x + 9, y + 2, textColor, tw + 4);
    return pw;
}

int drawJoyConHint(SDL_Renderer* r,
                   TTF_Font* fontSmall,
                   const TextDrawFn& drawText,
                   const TextMeasureFn& measureText,
                   int x, int y,
                   const std::string& btn,
                   const std::string& label,
                   SDL_Color btnColor,
                   SDL_Color textColor) {
    int bw = measureText(fontSmall, btn);
    bool isSingleChar = (btn.size() == 1);
    int pillW = isSingleChar ? 24 : std::max(28, bw + 14);
    int pillH = 24;

    if (isSingleChar) {
        fillCircle(r, x + 12, y + 12, 12, btnColor);
        drawText(fontSmall, btn, x + 12 - bw / 2, y + 3, {5, 8, 14, 255}, 0);
    } else {
        fillRoundedRect(r, x, y, pillW, pillH, 7, withAlpha(btnColor, 48));
        drawRoundedOutline(r, x, y, pillW, pillH, 7, btnColor, 1);
        drawText(fontSmall, btn, x + (pillW - bw) / 2, y + 3, btnColor, 0);
    }

    int lw = 0;
    if (!label.empty()) {
        drawText(fontSmall, label, x + pillW + 6, y + 3, textColor, 0);
        lw = measureText(fontSmall, label) + 6;
    }
    return pillW + lw;
}

} // namespace ui_theme
