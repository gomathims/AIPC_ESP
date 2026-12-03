#include "tft_display.h"

#include <Arduino.h>
#include <SPI.h>
#include <ESP8266WiFi.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ILI9341.h>
#include <Fonts/FreeSans9pt7b.h>
#include <math.h>
#include <time.h>

#include "meter_state.h"
#include "cumulative_energy.h"
#include "time_util.h"
#include "tft_images.h"     // logo (from data/images/logo.png) + AP icon (ap.png)
#include "preference_management.h"   // deviceName (mDNS name)

// ---- Pins ------------------------------------------------------------------
// SCK = GPIO14, MOSI = GPIO13, MISO = GPIO12 are fixed by the hardware SPI (HSPI).
#define TFT_CS   5      // GPIO5: chip select (no boot-strap restriction)
#define TFT_DC   4      // GPIO4: data/command (no boot-strap restriction)
#ifndef TFT_RST_PIN
#define TFT_RST_PIN -1  // not driven: panel RESET is tied to 3.3 V (10k) or ESP EN/RST
#endif

#define TFT_SPI_HZ       20000000UL   // 20 MHz: safe for jumper wires
#define TFT_REFRESH_MS   5000UL       // readings repainted every 5 s
#define TFT_POLL_MS      200UL        // relay/live state checked this often (changeover shown at once)
#define METER_STALE_MS   5000UL       // no STM frame for 5 s -> "NO DATA"

static Adafruit_ILI9341 tft(TFT_CS, TFT_DC, TFT_RST_PIN);

// ---- Colours ---------------------------------------------------------------
#define COL_BG      ILI9341_BLACK
#define COL_GRID    0x4208           // dark grey
#define COL_PANEL   0x10A2           // very dark grey tile background
#define COL_TEXT    ILI9341_WHITE
#define COL_DIM     0xAD55           // light grey
#define COL_OFF     0x6B4D           // unlit WiFi arc
#define COL_HDR_BG  0x1A6B           // dark teal
#define COL_R       ILI9341_RED
#define COL_Y       ILI9341_YELLOW
#define COL_B       0x3D9F           // light blue (pure blue is hard to read on black)
#define COL_INV     ILI9341_GREEN
#define COL_ALERT   0xF800
#define COL_LOGO    0x4C48           // logo green (73,138,69), same as images/logo.png

// ---- Layout (landscape 320 x 240) ------------------------------------------
//  Header       y   0..25   title, network icon, date/time
//  Phase tiles  y  28..171  three tiles L1 | L2 | L3 (input -> output, then A / W / kWh)
//  INV strip    y 175..217  inverter readings + STANDBY / FEEDING
//  Footer       y 222..239  battery, IP | WiFi/AP icon + scrolling network name | LIVE
#define SCR_W     320
#define HDR_H     26

#define TILE_Y    28
#define TILE_H    148
#define TILE_W    104
#define TILE_GAP  4
#define TBAR_H    18                 // coloured title bar of a tile
static const int16_t TILE_X[3] = { 2, 2 + TILE_W + TILE_GAP, 2 + 2 * (TILE_W + TILE_GAP) };

// Value rows inside a tile: y offset of the FreeSans baseline from TILE_Y.
// IN = this line's own input; OUT = what reaches this output (the feeding line's
// voltage / current during a changeover — the CTs sit on the input lines, so OUT A is
// the feeding line's total current, i.e. both outputs it is supplying).
enum { TR_IN = 0, TR_INA, TR_OUT, TR_OUTA, TR_W, TR_KWH, TR_N };
static const int16_t TROW_BASE[TR_N] = { 36, 54, 76, 94, 124, 142 };
static const char   *TROW_NAME[TR_N] = { "IN V", "IN A", "OUT V", "OUT A", "W", "kWh" };
#define TILE_VAL_PX (TILE_W - 6 - 38)   // value area: right of the row label to the tile edge
#define DIV1_Y    59                 // divider between IN and OUT
#define BADGE_Y   98                 // "from L2" badge under the OUT rows (size-1 text top)
#define DIV2_Y    109                // divider before W / kWh

#define INV_Y     179
#define INV_H     40
// INV strip fields: label x, value right edge. The strip border is at x = 317, so the
// last value ends at 311 to keep clear of it.
static const int16_t INVF_X[4]   = { 94, 152, 202, 250 };
static const int16_t INVF_R[4]   = { 146, 196, 244, 311 };
static const char   *INVF_NAME[4] = { "V", "A", "W", "kWh" };

#define FTR_Y     222

// Lines: index 0..2 = L1..L3, 3 = inverter (same as the meter channels).
static const char    *LINE_NAME[4]  = { "L1", "L2", "L3", "INV" };
static const uint16_t LINE_COLOR[4] = { COL_R, COL_Y, COL_B, COL_INV };

// ---- Last drawn state, so only changed parts are repainted (no flicker) -----
static char shownTile[3][TR_N][10];
static uint16_t shownOutCol[3];
static char shownBadge[3][12];
static char shownInv[4][10];
static char shownInvState[10];
static int8_t shownNet = -1;
static char shownTime[32], shownFooter[48], shownState[12];
static int32_t shownRs = -1;
static bool shownLive = false;
static unsigned long lastDrawMs = 0, lastPollMs = 0;
static bool displayOk = false;

static void readChannel(int ch, float &v, float &i, float &p) {
    switch (ch) {
        case 0:  v = voltL1; i = curL1; p = powL1; break;
        case 1:  v = voltL2; i = curL2; p = powL2; break;
        case 2:  v = voltL3; i = curL3; p = powL3; break;
        default: v = voltL4; i = curL4; p = powL4; break;
    }
}

// Which line is feeding output `ch` through a changeover relay (relayStatus bits,
// see meter_state.h). Returns -1 when the line's own main relay feeds it (normal).
static int8_t feedSource(int ch, uint16_t rs) {
    if (ch > 2) return -1;
    static const uint8_t MAIN_BIT[3] = { 0, 1, 2 };
    // {aux bit, source line} per output: xyAux = line x feeds output y.
    static const uint8_t AUX[3][2][2] = {
        { { 4, 1 }, { 8, 2 } },   // L1 output: yrAux (L2), brAux (L3)
        { { 3, 0 }, { 6, 2 } },   // L2 output: ryAux (L1), byAux (L3)
        { { 7, 0 }, { 5, 1 } },   // L3 output: rbAux (L1), ybAux (L2)
    };
    if (rs & (1u << MAIN_BIT[ch])) return -1;
    for (int k = 0; k < 2; k++)
        if (rs & (1u << AUX[ch][k][0])) return AUX[ch][k][1];
    if (rs & (1u << 9)) return 3;   // upsMain: inverter feeds all outputs
    return -1;
}

// Line actually supplying output `ch` (0..2): its own line, another line through a
// changeover relay, 3 = inverter, or -1 when nothing is feeding it (output dead).
static int8_t outSource(int ch, uint16_t rs) {
    if (rs & (1u << ch)) return ch;   // own main relay
    return feedSource(ch, rs);
}

// Pixel width of `txt` in FreeSans 9pt.
static uint16_t valueWidth(const char *txt) {
    tft.setFont(&FreeSans9pt7b);
    tft.setTextSize(1);
    int16_t x1, y1; uint16_t tw, th;
    tft.getTextBounds(txt, 0, 0, &x1, &y1, &tw, &th);
    tft.setFont();
    return tw;
}

// Format v so it fits in `availPx` pixels of FreeSans 9pt: fewer decimals first, then
// in thousands with a "k" suffix (e.g. "123.5k"), else "----". Never overflows a field.
static void fmtFitPx(char *out, size_t n, float v, int dec, int availPx) {
    for (int d = dec; d >= 0; d--) {
        snprintf(out, n, "%.*f", d, v);
        if (valueWidth(out) <= availPx) return;
    }
    for (int d = 1; d >= 0; d--) {
        snprintf(out, n, "%.*fk", d, v / 1000.0f);
        if (valueWidth(out) <= availPx) return;
    }
    snprintf(out, n, "----");
}

// Flicker-free value drawing: the cell (background + text) is rendered into an
// off-screen buffer and sent to the panel in one block write, so the old value is
// replaced directly and the cell never goes blank on screen.
#define VAL_CANVAS_W  64     // widest value field (tile 63 px, INV kWh 64 px)
#define VAL_CANVAS_H  18     // baseline at row 14, 4 px below for descenders
#define VAL_BASE_ROW  14
static GFXcanvas16 *valCanvas = nullptr;

// Right-align a FreeSans 9pt value so it ends at xRight, baseline at `base`.
// The cell covers [xLeft, xRight] x [base-14, base+3].
static void drawValue(int16_t xLeft, int16_t xRight, int16_t base, const char *txt,
                      uint16_t fg, uint16_t bg) {
    int16_t w = xRight - xLeft + 1;
    if (!valCanvas || w > VAL_CANVAS_W) {     // fallback: direct draw (may blink)
        tft.fillRect(xLeft, base - VAL_BASE_ROW, w, VAL_CANVAS_H, bg);
        tft.setFont(&FreeSans9pt7b);
        tft.setTextColor(fg);
        int16_t x1, y1; uint16_t tw, th;
        tft.getTextBounds(txt, 0, 0, &x1, &y1, &tw, &th);
        tft.setCursor(xRight - (int16_t)tw - x1, base);
        tft.print(txt);
        tft.setFont();
        return;
    }
    GFXcanvas16 &c = *valCanvas;
    c.fillScreen(bg);
    c.setFont(&FreeSans9pt7b);
    c.setTextSize(1);
    c.setTextWrap(false);
    int16_t x1, y1; uint16_t tw, th;
    c.getTextBounds(txt, 0, 0, &x1, &y1, &tw, &th);
    c.setTextColor(fg);
    c.setCursor(w - 1 - (int16_t)tw - x1, VAL_BASE_ROW);   // right edge = column w-1
    c.print(txt);

    // Push the left `w` columns of the canvas, row by row, in one address window.
    uint16_t *buf = c.getBuffer();
    tft.startWrite();
    tft.setAddrWindow(xLeft, base - VAL_BASE_ROW, w, VAL_CANVAS_H);
    for (int y = 0; y < VAL_CANVAS_H; y++) tft.writePixels(buf + y * VAL_CANVAS_W, w);
    tft.endWrite();
}

// Built-in-font text drawn with its own background colour, padded to a fixed width
// so it overwrites the previous text in place (no erase -> no blink).
// align > 0: right-aligned so it ends at x; otherwise starts at x.
static void drawTextFixed(int16_t x, int16_t y, const char *txt, int width, int align,
                          uint16_t fg, uint16_t bg) {
    char buf[48];
    if (width > (int)sizeof(buf) - 1) width = sizeof(buf) - 1;
    if (align > 0) snprintf(buf, sizeof(buf), "%*.*s", width, width, txt);
    else           snprintf(buf, sizeof(buf), "%-*.*s", width, width, txt);
    tft.setFont();
    tft.setTextSize(1);
    tft.setTextColor(fg, bg);
    tft.setCursor(align > 0 ? x - width * 6 : x, y);
    tft.print(buf);
}

// ---- Network icon (header): WiFi arcs by signal strength, or the AP antenna ----
static uint16_t blend565(uint16_t fg, uint16_t bg, uint8_t a) {
    uint16_t r = (((fg >> 11) & 31) * a + ((bg >> 11) & 31) * (255 - a)) / 255;
    uint16_t g = (((fg >> 5) & 63) * a + ((bg >> 5) & 63) * (255 - a)) / 255;
    uint16_t b = ((fg & 31) * a + (bg & 31) * (255 - a)) / 255;
    return (r << 11) | (g << 5) | b;
}

// Arc of radius r (2 px thick) around (cx, cy), angles in degrees (0 = right, 90 = up).
static void drawArc(int16_t cx, int16_t cy, int16_t r, int a0, int a1, uint16_t c) {
    for (int a = a0; a <= a1; a += 3) {
        float rad = a * (float)M_PI / 180.0f;
        for (int t = 0; t < 2; t++) {
            int16_t px = cx + (int16_t)lroundf((r - t) * cosf(rad));
            int16_t py = cy - (int16_t)lroundf((r - t) * sinf(rad));
            tft.drawPixel(px, py, c);
        }
    }
}

// Footer: [Bat 3.10V  IP 192.168.1.20] [icon] [scrolling network name] [LIVE]
#define FTR_TXT_CH  29   // "Bat 3.10V  IP 192.168.100.123" -> x 6..179
#define NET_X       181  // network icon box in the footer
#define NET_W       20
#define SCROLL_X    204  // scrolling SSID / AP name, up to x = 263 (LIVE starts at 272)
#define SCROLL_CH   10
#define SCROLL_MS   350UL

// net: 0 = AP only, 1..3 = WiFi connected with 1..3 bars (same thresholds as the web page).
static void drawNetIcon(int8_t net) {
    const int16_t y0 = FTR_Y, h = 240 - FTR_Y;   // 18 px tall footer
    tft.fillRect(NET_X, y0, NET_W, h, COL_BG);
    if (net == 0) {
        int16_t ix = NET_X + (NET_W - AP_IMG_W) / 2, iy = y0 + (h - AP_IMG_H) / 2;
        for (int y = 0; y < AP_IMG_H; y++)
            for (int x = 0; x < AP_IMG_W; x++) {
                uint8_t a = pgm_read_byte(&ap_mask[y * AP_IMG_W + x]);
                if (a > 20) tft.drawPixel(ix + x, iy + y, blend565(COL_TEXT, COL_BG, a));
            }
        return;
    }
    int16_t cx = NET_X + NET_W / 2, cy = y0 + h - 3;
    tft.fillCircle(cx, cy, 1, COL_TEXT);
    for (int k = 1; k <= 3; k++)
        drawArc(cx, cy, 1 + k * 4, 45, 135, (net >= k) ? COL_TEXT : COL_OFF);
}

// Network name next to the icon: the WiFi SSID when connected, else the AP name and
// the mDNS name. Scrolls one character at a time when longer than the box.
static String scrollText;
static uint16_t scrollPos = 0;
static unsigned long lastScrollMs = 0;

static void updateScroll(unsigned long now, bool force) {
    String t = (WiFi.status() == WL_CONNECTED)
                   ? WiFi.SSID()
                   : WiFi.softAPSSID() + "  " + String(deviceName) + ".local";
    if (t != scrollText) { scrollText = t; scrollPos = 0; force = true; }

    uint16_t len = scrollText.length();
    if (len <= SCROLL_CH) {                      // fits: draw once, no scrolling
        if (force) drawTextFixed(SCROLL_X, FTR_Y + 6, scrollText.c_str(), SCROLL_CH, 0, COL_TEXT, COL_BG);
        return;
    }
    if (!force && now - lastScrollMs < SCROLL_MS) return;
    lastScrollMs = now;

    String loop = scrollText + "   " + scrollText;   // wrap around with a gap
    String win = loop.substring(scrollPos, scrollPos + SCROLL_CH);
    drawTextFixed(SCROLL_X, FTR_Y + 6, win.c_str(), SCROLL_CH, 0, COL_TEXT, COL_BG);
    scrollPos = (scrollPos + 1) % (len + 3);
}

static int8_t netState() {
    if (WiFi.status() != WL_CONNECTED) return 0;
    int32_t rssi = WiFi.RSSI();
    return rssi >= -60 ? 3 : (rssi >= -75 ? 2 : 1);
}

// ---- Static frame -------------------------------------------------------------
// Title bar and border of a tile, in the line colour with the line name.
static void drawTileBar(int t) {
    int16_t x = TILE_X[t];
    uint16_t c = LINE_COLOR[t];
    tft.drawRoundRect(x, TILE_Y, TILE_W, TILE_H, 5, c);
    tft.fillRoundRect(x, TILE_Y, TILE_W, TBAR_H, 5, c);
    tft.fillRect(x, TILE_Y + TBAR_H - 5, TILE_W, 5, c);    // square off the bar's bottom
    tft.setFont();
    tft.setTextSize(2);
    tft.setTextColor(COL_BG, c);
    tft.setCursor(x + (TILE_W - 24) / 2, TILE_Y + 2);
    tft.print(LINE_NAME[t]);
}

static void drawTileFrame(int t) {
    int16_t x = TILE_X[t];
    tft.fillRoundRect(x, TILE_Y, TILE_W, TILE_H, 5, COL_PANEL);
    drawTileBar(t);

    // Row labels (built-in font, dim) and the divider between voltages and A/W/kWh.
    tft.setTextSize(1);
    tft.setTextColor(COL_DIM, COL_PANEL);
    for (int r = 0; r < TR_N; r++) {
        tft.setCursor(x + 6, TILE_Y + TROW_BASE[r] - 9);
        tft.print(TROW_NAME[r]);
    }
    tft.drawFastHLine(x + 5, TILE_Y + DIV1_Y, TILE_W - 10, COL_GRID);
    tft.drawFastHLine(x + 5, TILE_Y + DIV2_Y, TILE_W - 10, COL_GRID);
}

// Border and empty left badge of the inverter strip.
static void drawInvBadgeBox(uint16_t border, uint16_t fill) {
    tft.drawRoundRect(2, INV_Y, SCR_W - 4, INV_H, 5, border);
    tft.fillRoundRect(2, INV_Y, 46, INV_H, 5, fill);
    tft.fillRect(40, INV_Y, 8, INV_H, fill);
    tft.setFont();
}

static void drawInvBadge() {
    drawInvBadgeBox(COL_INV, COL_INV);
    tft.setTextSize(2);
    tft.setTextColor(COL_BG, COL_INV);
    tft.setCursor(8, INV_Y + 12);
    tft.print("INV");
}

static void drawInvFrame() {
    tft.fillRoundRect(2, INV_Y, SCR_W - 4, INV_H, 5, COL_PANEL);
    drawInvBadge();
    tft.setTextSize(1);
    tft.setTextColor(COL_DIM, COL_PANEL);
    for (int f = 0; f < 4; f++) {
        tft.setCursor(INVF_X[f], INV_Y + 5);
        tft.print(INVF_NAME[f]);
    }
}

// EVIQtech logo in the header at 3/4 size (85 x 24 -> 64 x 18) on a white badge that
// almost fills the 26 px header. Area-averaged resample, with the logo's black
// background counted as white, so the edges stay smooth on the badge.
#define HLOGO_X   3
#define HLOGO_Y   2
#define HLOGO_PAD 2
#define HLOGO_W   64
#define HLOGO_H   18
static void drawHeaderLogo() {
    tft.fillRoundRect(HLOGO_X, HLOGO_Y, HLOGO_W + 2 * HLOGO_PAD, HLOGO_H + 2 * HLOGO_PAD, 4, COL_TEXT);
    const float sx = (float)LOGO_IMG_W / HLOGO_W, sy = (float)LOGO_IMG_H / HLOGO_H;
    for (int y = 0; y < HLOGO_H; y++) {
        for (int x = 0; x < HLOGO_W; x++) {
            // Source rectangle covered by this destination pixel, weighted by overlap.
            float x0 = x * sx, x1 = x0 + sx, y0 = y * sy, y1 = y0 + sy;
            float r = 0, g = 0, b = 0, wsum = 0;
            for (int py = (int)y0; py < y1 && py < LOGO_IMG_H; py++) {
                float wy = fminf(y1, py + 1) - fmaxf(y0, py);
                for (int px = (int)x0; px < x1 && px < LOGO_IMG_W; px++) {
                    float w = (fminf(x1, px + 1) - fmaxf(x0, px)) * wy;
                    uint16_t c = pgm_read_word(&logo_img[py * LOGO_IMG_W + px]);
                    if (c == 0) c = 0xFFFF;                    // background -> badge white
                    r += ((c >> 11) & 31) * w; g += ((c >> 5) & 63) * w; b += (c & 31) * w;
                    wsum += w;
                }
            }
            uint16_t c = ((uint16_t)lroundf(r / wsum) << 11) | ((uint16_t)lroundf(g / wsum) << 5) |
                         (uint16_t)lroundf(b / wsum);
            if (c != 0xFFFF) tft.drawPixel(HLOGO_X + HLOGO_PAD + x, HLOGO_Y + HLOGO_PAD + y, c);
        }
        yield();
    }
}

// Header title area, between the logo badge and the clock. Also used for system alarms.
#define TITLE_X  (HLOGO_X + HLOGO_W + 2 * HLOGO_PAD + 4)
#define TITLE_W  (198 - TITLE_X)     // the clock text starts at x = 200
static void drawTitle() {
    tft.fillRect(TITLE_X, 0, TITLE_W, HDR_H, COL_HDR_BG);
    tft.setFont(&FreeSans9pt7b);
    tft.setTextSize(1);
    tft.setTextColor(COL_TEXT);
    tft.setCursor(HLOGO_X + HLOGO_W + 2 * HLOGO_PAD + 8, 19);   // baseline
    tft.print("AIPC Monitor");
    tft.setFont();
}

// ---- Alarms (stmAlarm, same bits as the web page: see meter_state.h) -----------
// Tile title bar / INV badge / header title blink red <-> white while the alarm bit is
// set and go back to normal when the STM resets it. Values stay visible.
#define BLINK_MS     600UL
#define ALM_SWAP_MS  2400UL    // both system alarms active: shown in turn
static uint16_t shownAlm[5];   // 0..2 = L1..L3 tile, 3 = INV, 4 = header; 0 = normal
static uint8_t shownBlink[5];

static void drawTileAlarm(int t, uint8_t bits, uint16_t fg, uint16_t bg) {
    // Outputs fed through the aux relay of bit 1 / bit 2 (R-Y,R-B | Y-R,Y-B | B-Y,B-R).
    static const char *AUX_TO[3][2] = { { "L2", "L3" }, { "L1", "L3" }, { "L2", "L1" } };
    const char *a = AUX_TO[t][0], *b = AUX_TO[t][1], *n = LINE_NAME[t];
    char txt[24];              // max 17 characters fit the 104 px bar
    switch (bits) {
        case 1:  snprintf(txt, sizeof(txt), "%s OVERLOAD", n); break;
        case 2:  snprintf(txt, sizeof(txt), "%s>%s OVERLOAD", n, a); break;
        case 4:  snprintf(txt, sizeof(txt), "%s>%s OVERLOAD", n, b); break;
        case 6:  snprintf(txt, sizeof(txt), "%s>%s,%s OVERLOAD", n, a, b); break;
        case 3:  snprintf(txt, sizeof(txt), "%s+%s>%s OVERLOAD", n, n, a); break;
        case 5:  snprintf(txt, sizeof(txt), "%s+%s>%s OVERLOAD", n, n, b); break;
        default: snprintf(txt, sizeof(txt), "%s ALL OVERLOAD", n); break;
    }
    int16_t x = TILE_X[t];
    tft.drawRoundRect(x, TILE_Y, TILE_W, TILE_H, 5, COL_ALERT);
    tft.drawRoundRect(x + 1, TILE_Y + 1, TILE_W - 2, TILE_H - 2, 4, bg);
    tft.fillRoundRect(x, TILE_Y, TILE_W, TBAR_H, 5, bg);
    tft.fillRect(x, TILE_Y + TBAR_H - 5, TILE_W, 5, bg);
    tft.setFont();
    tft.setTextSize(1);
    tft.setTextColor(fg, bg);
    tft.setCursor(x + (TILE_W - (int16_t)strlen(txt) * 6) / 2, TILE_Y + 5);
    tft.print(txt);
}

static void drawInvAlarm(uint8_t bits, uint16_t fg, uint16_t bg) {
    static const char *L_OL[]   = { "INV", "OVER", "LOAD" };
    static const char *L_OP[]   = { "INV", "OVER", "POWER" };
    static const char *L_BOTH[] = { "INV", "OVER", "LOAD", "+POWER" };
    const char **l = bits == 1 ? L_OL : bits == 2 ? L_OP : L_BOTH;
    int n = bits == 3 ? 4 : 3;
    drawInvBadgeBox(COL_ALERT, bg);
    tft.setTextSize(1);
    tft.setTextColor(fg, bg);
    int16_t y = INV_Y + (INV_H - n * 9) / 2;
    for (int i = 0; i < n; i++, y += 9) {
        tft.setCursor(2 + (46 - (int16_t)strlen(l[i]) * 6) / 2, y);
        tft.print(l[i]);
    }
}

static void drawSysAlarm(uint8_t which, uint16_t fg, uint16_t bg) {
    const char *l1 = which == 1 ? "CHANGEOVER" : "INVERTER CANNOT";
    const char *l2 = which == 1 ? "NOT POSSIBLE" : "TAKE LOAD";
    tft.fillRect(TITLE_X, 0, TITLE_W, HDR_H, COL_HDR_BG);
    tft.fillRoundRect(TITLE_X, 2, TITLE_W, HDR_H - 4, 4, bg);
    tft.setFont();
    tft.setTextSize(1);
    tft.setTextColor(fg, bg);
    tft.setCursor(TITLE_X + (TITLE_W - (int16_t)strlen(l1) * 6) / 2, 4);
    tft.print(l1);
    tft.setCursor(TITLE_X + (TITLE_W - (int16_t)strlen(l2) * 6) / 2, 14);
    tft.print(l2);
}

static void updateAlarms(unsigned long now) {
    uint16_t al = stmAlarm;
    uint8_t blink = (now / BLINK_MS) & 1;
    uint16_t fg = blink ? COL_ALERT : COL_TEXT, bg = blink ? COL_TEXT : COL_ALERT;

    for (int k = 0; k < 5; k++) {
        uint16_t bits;
        if (k < 3)       bits = (al >> (3 * k)) & 7;
        else if (k == 3) bits = (al >> 9) & 3;
        else {
            bits = (al >> 11) & 3;
            if (bits == 3) bits = ((now / ALM_SWAP_MS) & 1) ? 2 : 1;
        }
        if (bits == shownAlm[k] && (bits == 0 || blink == shownBlink[k])) continue;
        shownAlm[k] = bits;
        shownBlink[k] = blink;

        if (k < 3) {
            if (bits) {
                drawTileAlarm(k, bits, fg, bg);
            } else {
                tft.drawRoundRect(TILE_X[k] + 1, TILE_Y + 1, TILE_W - 2, TILE_H - 2, 4, COL_PANEL);
                drawTileBar(k);
            }
        } else if (k == 3) {
            if (bits) drawInvAlarm(bits, fg, bg);
            else      drawInvBadge();
        } else {
            if (bits) drawSysAlarm(bits, fg, bg);
            else      drawTitle();
        }
        yield();
    }
}

static void drawStaticLayout() {
    tft.fillScreen(COL_BG);

    // Header bar: EVIQtech logo, then the title in FreeSans 9pt so both are about the
    // same height (logo 18 px, title caps ~13 px).
    tft.fillRect(0, 0, SCR_W, HDR_H, COL_HDR_BG);
    drawHeaderLogo();
    drawTitle();

    for (int t = 0; t < 3; t++) drawTileFrame(t);
    drawInvFrame();

    memset(shownAlm, 0, sizeof(shownAlm));
    memset(shownTile, 0, sizeof(shownTile));
    memset(shownOutCol, 0, sizeof(shownOutCol));
    memset(shownBadge, 0, sizeof(shownBadge));
    memset(shownInv, 0, sizeof(shownInv));
    shownInvState[0] = '\0';
    shownNet = -1;
    shownRs = -1;
    shownTime[0] = shownFooter[0] = shownState[0] = '\0';
}

// Power-on check: solid colour fills prove SPI, DC and backlight all work.
__attribute__((unused)) static void colourSelfTest() {
    const uint16_t cols[] = { ILI9341_RED, ILI9341_GREEN, ILI9341_BLUE, ILI9341_WHITE };
    for (uint16_t c : cols) { tft.fillScreen(c); delay(250); yield(); }

    tft.fillScreen(COL_BG);
    tft.setTextSize(2);
    tft.setTextColor(COL_TEXT, COL_BG);
    tft.setCursor(10, 10);
    tft.print("TFT self-test");
    // Readback over MISO: a working panel returns non-0x00 / non-0xFF values.
    uint8_t pm   = tft.readcommand8(ILI9341_RDMODE);
    uint8_t diag = tft.readcommand8(ILI9341_RDSELFDIAG);
    tft.setTextSize(1);
    tft.setCursor(10, 40);
    tft.printf("Power mode : 0x%02X", pm);
    tft.setCursor(10, 54);
    tft.printf("Self diag  : 0x%02X", diag);
    tft.setCursor(10, 68);
    tft.print((pm == 0x00 || pm == 0xFF) ? "MISO readback: FAIL (check MISO)" : "MISO readback: OK");
    delay(1500);
}

// Startup splash: the EVIQtech logo (images/logo.png, all green) with a loading bar.
#define SPLASH_MS    2000UL   // how long the splash stays up
#define LOGO_SCALE   3        // 85 x 24 logo -> 255 x 72 on screen

static void drawCentered(const char *s, int16_t y, uint8_t size, uint16_t color) {
    int16_t w = (int16_t)strlen(s) * 6 * size;   // built-in font: 6 px per char at size 1
    tft.setTextSize(size);
    tft.setTextColor(color, COL_BG);
    tft.setCursor((SCR_W - w) / 2, y);
    tft.print(s);
}

static void drawLogo(int16_t x0, int16_t y0, uint8_t s) {
    for (int y = 0; y < LOGO_IMG_H; y++) {
        for (int x = 0; x < LOGO_IMG_W; x++) {
            uint16_t c = pgm_read_word(&logo_img[y * LOGO_IMG_W + x]);
            if (c) tft.fillRect(x0 + x * s, y0 + y * s, s, s, c);   // black = background
        }
        yield();
    }
}

static void showSplash() {
    tft.fillScreen(COL_BG);

    const int16_t lw = LOGO_IMG_W * LOGO_SCALE, lh = LOGO_IMG_H * LOGO_SCALE;
    const int16_t lx = (SCR_W - lw) / 2, ly = 50;
    drawLogo(lx, ly, LOGO_SCALE);

    tft.drawFastHLine(lx, ly + lh + 10, lw, COL_GRID);
    drawCentered("3-Phase Smart Meter", ly + lh + 20, 2, COL_DIM);

    char ver[24];
    snprintf(ver, sizeof(ver), "FW v%d.%d.%d", FIRMWARE_MAJOR, FIRMWARE_MINOR, FIRMWARE_PATCH);
    drawCentered(ver, 205, 1, COL_DIM);

    // Loading bar (logo green) fills over SPLASH_MS.
    const int16_t bx = 60, by = 188, bw = SCR_W - 120, bh = 6;
    tft.drawRect(bx, by, bw, bh, COL_GRID);
    const int steps = 20;
    for (int i = 1; i <= steps; i++) {
        tft.fillRect(bx + 1, by + 1, (bw - 2) * i / steps, bh - 2, COL_LOGO);
        delay(SPLASH_MS / steps);
        yield();
    }
}

void initDisplay() {
    SPI.begin();
    tft.begin(TFT_SPI_HZ);    // with RST = -1 the library sends a software reset
    tft.setRotation(1);       // landscape, 320 x 240
    // colourSelfTest();      // wiring diagnostic (RGBW fills + MISO readback); enable when debugging
    valCanvas = new GFXcanvas16(VAL_CANVAS_W, VAL_CANVAS_H);   // ~2.3 KB, kept for life
    if (valCanvas && !valCanvas->getBuffer()) valCanvas = nullptr;   // no RAM: fall back to direct draw
    showSplash();
    drawStaticLayout();
    displayOk = true;
    lastDrawMs = 0;
}

// Header clock: "dd-mm-yyyy hh:mm:ss" (19 chars), refreshed every second.
static void drawHeaderTime() {
    char buf[32] = "--:--:--";
    time_t e = curTime;
    if (e >= (time_t)TS_VALID_MIN) {
        struct tm t;
        gmtime_r(&e, &t);                         // STM RTC already holds local (IST) time
        strftime(buf, sizeof(buf), "%d-%m-%Y %H:%M:%S", &t);
    }
    if (strcmp(buf, shownTime) == 0) return;
    strlcpy(shownTime, buf, sizeof(shownTime));
    drawTextFixed(SCR_W - 6, 9, buf, 19, 1, COL_TEXT, COL_HDR_BG);
}

static void drawFooter(bool live) {
    char buf[48];
    if (WiFi.status() == WL_CONNECTED)
        snprintf(buf, sizeof(buf), "Bat %.2fV  IP %s", bateryVoltag, WiFi.localIP().toString().c_str());
    else
        snprintf(buf, sizeof(buf), "Bat %.2fV  AP %s", bateryVoltag, WiFi.softAPIP().toString().c_str());
    if (strcmp(buf, shownFooter) != 0) {
        strlcpy(shownFooter, buf, sizeof(shownFooter));
        drawTextFixed(6, FTR_Y + 6, buf, FTR_TXT_CH, 0, COL_DIM, COL_BG);   // up to the net icon
    }

    const char *st = live ? "LIVE" : "NO DATA";
    if (strcmp(st, shownState) != 0) {
        strlcpy(shownState, st, sizeof(shownState));
        drawTextFixed(SCR_W - 6, FTR_Y + 6, st, 7, 1, live ? ILI9341_GREEN : ILI9341_RED, COL_BG);
    }
}

// ---- Dynamic parts -------------------------------------------------------------
// One phase tile. OUT V = voltage of whichever line supplies this output; shown in the
// feeding line's colour with a "from L2" badge during a changeover, red "NO SUPPLY" when
// nothing feeds it.
static void updateTile(int t, bool live, uint16_t rs) {
    int16_t x = TILE_X[t];
    float v, i, p;
    readChannel(t, v, i, p);

    char txt[TR_N][10];
    char badge[12] = "";
    uint16_t outCol = COL_TEXT, badgeCol = COL_DIM;
    if (live) {
        fmtFitPx(txt[TR_IN], sizeof(txt[0]), v, 1, TILE_VAL_PX);
        fmtFitPx(txt[TR_INA], sizeof(txt[0]), i, 2, TILE_VAL_PX);
        int8_t src = outSource(t, rs);
        if (src >= 0) {
            float sv, si, sp;
            readChannel(src, sv, si, sp);
            fmtFitPx(txt[TR_OUT], sizeof(txt[0]), sv, 1, TILE_VAL_PX);
            fmtFitPx(txt[TR_OUTA], sizeof(txt[0]), si, 2, TILE_VAL_PX);
            // OUT V / OUT A always in the colour of the line feeding the output:
            // its own line (e.g. L1 -> red) normally, the other line during a changeover.
            outCol = badgeCol = LINE_COLOR[src];
            if (src != t) snprintf(badge, sizeof(badge), "from %s", LINE_NAME[src]);
        } else {
            strcpy(txt[TR_OUT], "0");
            strcpy(txt[TR_OUTA], "0");
            outCol = COL_DIM;
            badgeCol = COL_ALERT;
            strcpy(badge, "NO SUPPLY");
        }
        fmtFitPx(txt[TR_W], sizeof(txt[0]), p, 0, TILE_VAL_PX);
    } else {
        for (int r = 0; r < TR_KWH; r++) strcpy(txt[r], "--");
        outCol = COL_DIM;
    }
    fmtFitPx(txt[TR_KWH], sizeof(txt[0]), cumEnergy[t], 2, TILE_VAL_PX);   // saved value, valid offline too

    for (int r = 0; r < TR_N; r++) {
        bool outRow = (r == TR_OUT || r == TR_OUTA);
        uint16_t fg = outRow ? outCol : COL_TEXT;
        bool colChanged = outRow && fg != shownOutCol[t];
        if (!colChanged && strcmp(txt[r], shownTile[t][r]) == 0) continue;
        strlcpy(shownTile[t][r], txt[r], sizeof(shownTile[t][r]));
        if (r == TR_OUTA) shownOutCol[t] = fg;   // both OUT rows drawn by now
        drawValue(x + 36, x + TILE_W - 6, TILE_Y + TROW_BASE[r], txt[r], fg, COL_PANEL);
        yield();
    }

    if (strcmp(badge, shownBadge[t]) != 0) {
        strlcpy(shownBadge[t], badge, sizeof(shownBadge[t]));
        drawTextFixed(x + TILE_W - 6, TILE_Y + BADGE_Y + 1, badge, 9, 1, badgeCol, COL_PANEL);
    }
}

static void updateInv(bool live, uint16_t rs) {
    float v, i, p;
    readChannel(3, v, i, p);
    char txt[4][10];
    if (live) {
        fmtFitPx(txt[0], sizeof(txt[0]), v, 1, INVF_R[0] - INVF_X[0] + 2);
        fmtFitPx(txt[1], sizeof(txt[1]), i, 2, INVF_R[1] - INVF_X[1] + 2);
        fmtFitPx(txt[2], sizeof(txt[2]), p, 0, INVF_R[2] - INVF_X[2] + 2);
    } else {
        strcpy(txt[0], "--"); strcpy(txt[1], "--"); strcpy(txt[2], "--");
    }
    fmtFitPx(txt[3], sizeof(txt[3]), cumEnergy[3], 2, INVF_R[3] - INVF_X[3] + 2);
    for (int f = 0; f < 4; f++) {
        if (strcmp(txt[f], shownInv[f]) == 0) continue;
        strlcpy(shownInv[f], txt[f], sizeof(shownInv[f]));
        drawValue(INVF_X[f] - 2, INVF_R[f], INV_Y + 34, txt[f], COL_TEXT, COL_PANEL);
        yield();
    }

    // Under the INV badge: FEEDING while the UPS contactor is on, else STANDBY.
    const char *st = !live ? "" : ((rs & (1u << 9)) ? "FEEDING" : "STANDBY");
    if (strcmp(st, shownInvState) != 0) {
        strlcpy(shownInvState, st, sizeof(shownInvState));
        drawTextFixed(49, INV_Y + 18, st, 7, 0, st[0] == 'F' ? COL_INV : COL_DIM, COL_PANEL);
    }
}

void serviceDisplay() {
    if (!displayOk) return;
    unsigned long now = millis();
    if (now - lastPollMs < TFT_POLL_MS) return;
    lastPollMs = now;

    // Clock: checked every poll, repainted only when the second changes (once a second).
    drawHeaderTime();

    // Network icon + scrolling SSID / AP name: independent of the 5 s readings refresh.
    int8_t net = netState();
    bool netChanged = (net != shownNet);
    if (netChanged) {
        shownNet = net;
        drawNetIcon(net);
    }
    updateScroll(now, netChanged);

    updateAlarms(now);   // overload / over-power blinking

    bool live = meterDataValid && (now - meterLastUpdate < METER_STALE_MS);
    uint16_t rs = relayStatus;

    // Readings: every 5 s, or at once when a relay changes (changeover) or data goes stale/live.
    bool changed = ((int32_t)rs != shownRs) || (live != shownLive);
    if (!changed && lastDrawMs != 0 && now - lastDrawMs < TFT_REFRESH_MS) return;
    lastDrawMs = now ? now : 1;
    shownRs = rs;
    shownLive = live;

    for (int t = 0; t < 3; t++) updateTile(t, live, rs);
    updateInv(live, rs);
    drawFooter(live);
}
