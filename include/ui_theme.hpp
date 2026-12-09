#pragma once

#include <SDL.h>
#include <SDL_ttf.h>
#include <functional>
#include <string>

namespace ui_theme {

// Obsidian Tactical OLED Palette
constexpr SDL_Color kBgVoid        = {0, 0, 0, 255};
constexpr SDL_Color kBgTop         = {7, 11, 20, 255};
constexpr SDL_Color kBgBottom      = {2, 4, 8, 255};
constexpr SDL_Color kSurfaceBar    = {10, 15, 25, 248};
constexpr SDL_Color kSurfaceCard   = {14, 21, 34, 255};
constexpr SDL_Color kSurfaceCardHi = {18, 33, 52, 255};
constexpr SDL_Color kSurfaceGlass  = {7, 11, 19, 212};
constexpr SDL_Color kSurfacePill   = {19, 28, 44, 255};
constexpr SDL_Color kBorderSubtle  = {33, 47, 70, 255};
constexpr SDL_Color kBorderGlass   = {52, 74, 106, 175};

constexpr SDL_Color kAccentCyan    = {0, 212, 255, 255};
constexpr SDL_Color kAccentEmerald = {16, 185, 129, 255};
constexpr SDL_Color kAccentAmber   = {245, 158, 11, 255};
constexpr SDL_Color kAccentIndigo  = {129, 140, 248, 255};
constexpr SDL_Color kAccentRed     = {244, 63, 94, 255};

constexpr SDL_Color kTextPrimary   = {244, 247, 252, 255};
constexpr SDL_Color kTextSecondary = {148, 163, 184, 255};
constexpr SDL_Color kTextDim       = {100, 116, 139, 255};

// Vertical & Horizontal smooth gradients
void fillGradientV(SDL_Renderer* r, int x, int y, int w, int h, SDL_Color top, SDL_Color bottom);
void fillGradientH(SDL_Renderer* r, int x, int y, int w, int h, SDL_Color left, SDL_Color right);

// Filled & Outlined circles and rounded rectangles (crisp geometry for OLED)
void fillCircle(SDL_Renderer* r, int cx, int cy, int radius, SDL_Color c);
void drawCircleOutline(SDL_Renderer* r, int cx, int cy, int radius, SDL_Color c, int thickness = 1);
void fillRoundedRect(SDL_Renderer* r, int x, int y, int w, int h, int radius, SDL_Color c);
void drawRoundedOutline(SDL_Renderer* r, int x, int y, int w, int h, int radius, SDL_Color c, int thickness = 1);

// Elevated camera card with soft drop shadow and optional glowing cyan highlight
void drawElevatedCard(SDL_Renderer* r, int x, int y, int w, int h, int radius, bool selected, SDL_Color accent = kAccentCyan);

// Brand camera lens emblem (used in header & camera card thumbnails)
void drawLensEmblem(SDL_Renderer* r, int cx, int cy, int radius, SDL_Color ringColor, bool liveDot, bool ptzArrows = false);

// Animated radar spinner during ONVIF discovery / authentication
void drawRadarSpinner(SDL_Renderer* r, int cx, int cy, int radius, int64_t timeMs, SDL_Color color = kAccentCyan);

// Graphic Wi-Fi signal bars & Nintendo Switch battery icon
void drawWifiIcon(SDL_Renderer* r, int x, int y, bool connected);
void drawBatteryIcon(SDL_Renderer* r, int x, int y, int percent, bool charging);

// Nintendo Switch styled circular/pill button glyph + label; returns total width drawn
using TextDrawFn = std::function<void(TTF_Font*, const std::string&, int, int, SDL_Color, int)>;
using TextMeasureFn = std::function<int(TTF_Font*, const std::string&)>;

int drawJoyConHint(SDL_Renderer* r,
                   TTF_Font* fontSmall,
                   const TextDrawFn& drawText,
                   const TextMeasureFn& measureText,
                   int x, int y,
                   const std::string& btn,
                   const std::string& label,
                   SDL_Color btnColor,
                   SDL_Color textColor = kTextPrimary);

int drawPillTag(SDL_Renderer* r,
                TTF_Font* fontSmall,
                const TextDrawFn& drawText,
                const TextMeasureFn& measureText,
                int x, int y,
                const std::string& text,
                SDL_Color bgColor,
                SDL_Color borderColor,
                SDL_Color textColor);

} // namespace ui_theme
