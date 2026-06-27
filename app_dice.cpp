/*
 * app_dice.cpp — random-pool roller (dice + symbols)
 *
 * Portrait 368×448, canvas.
 *
 * The pool is a set of tokens persisted in NVS (namespace "dice"). On first
 * boot the pool is seeded from setup.txt → DICE_POOL. When the pool is
 * exactly {1,2,3,4,5,6} the roll renders as classic pip dice; any other
 * configuration renders the picked token on a tile.
 *
 * Controls:
 *   Shake / BOOT short – roll all dice
 *   PWR  short          – change number of dice (1..6, split-screen grid)
 *   BOOT long  (≥800ms) – open the pool config screen
 *
 * Every die rolls independently from the same shared pool.
 *
 * Config: 11×11 grid covering 0..100 plus 10 symbols. Tap a cell to toggle.
 * Preset buttons cover common selections. Short BOOT goes back (saves).
 *
 * Tokens (also the format for setup.txt and the NVS string):
 *   numbers 0..100, plus symbols ?, !, +, -, *, star, heart, club, diamond, spade
 */

#include "app_dice.h"
#include "app_common.h"
#include <Arduino.h>
#include <Wire.h>
#include <Preferences.h>
#include <SD_MMC.h>
#include <FS.h>
#include <math.h>
#include <string.h>
#include "canvas/Arduino_Canvas.h"
#include "pin_config.h"
#include "HWCDC.h"
#include <Adafruit_XCA9554.h>
#include "hw_panel.h"   // hw_is_v2()
#include "SensorQMI8658.hpp"
#include "TouchDrvFT6X36.hpp"

extern USBCDC USBSerial;
extern Arduino_Canvas *g_canvas;

#define BOOT_BTN       0
#define PWR_POLL_MS    50
#define SHAKE_THRESH   2.2f
#define SHAKE_COOLDOWN 1500
#define BOOT_LONG_MS   800
#define MAX_DICE       6

// ── Token IDs (also the cell index in the config grid) ───────────────────────
#define N_TOKENS        111   // 0..100 numbers + 10 symbols (101..110)
#define TOK_QMARK       101
#define TOK_BANG        102
#define TOK_PLUS        103
#define TOK_MINUS       104
#define TOK_AST         105
#define TOK_STAR        106
#define TOK_HEART       107
#define TOK_CLUB        108
#define TOK_DIAMOND     109
#define TOK_SPADE       110

static const char *SYMBOL_TOKEN_STR[10] = {
    "?", "!", "+", "-", "*", "star", "heart", "club", "diamond", "spade"
};
// CP437 chars for cards and the simple symbols (star drawn manually).
//  '?' '!' '+' '-' '*' star ♥(0x03) ♣(0x05) ♦(0x04) ♠(0x06)
static const char SYMBOL_GLYPH[10] = {
    '?', '!', '+', '-', '*', 0,        // 0 = drawn as polygon
    (char)0x03, (char)0x05, (char)0x04, (char)0x06
};

static Arduino_Canvas  *canvas     = nullptr;
static Adafruit_XCA9554 expander;
static SensorQMI8658    qmi;
static TouchDrvFT6X36   touch;
static Preferences      s_prefs;

static bool      s_pool[N_TOKENS] = {0};
static int       s_results[MAX_DICE] = {1,1,1,1,1,1};
static int       s_numDice    = 1;
static bool      s_rolling    = false;
static uint8_t   s_animStep   = 0;
static uint32_t  s_animStart  = 0;
static uint32_t  s_lastShake  = 0;
static bool      s_bootWas    = false;
static uint32_t  s_bootDownAt = 0;
static bool      s_bootLongFired = false;
static uint32_t  s_lastPwr    = 0;
static bool      s_emaInit    = false;
static float     s_emaAx = 0, s_emaAy = 0, s_emaAz = 1;
static bool      s_inConfig   = false;
static bool      s_touchWas   = false;

// ── Pool helpers ─────────────────────────────────────────────────────────────
static int symbolFromToken(const char *t) {
    for (int i = 0; i < 10; i++)
        if (strcmp(t, SYMBOL_TOKEN_STR[i]) == 0) return 101 + i;
    return -1;
}

static void parsePoolStr(const char *s) {
    memset(s_pool, 0, sizeof(s_pool));
    char tok[16];
    int ti = 0;
    auto flush = [&]() {
        if (ti == 0) return;
        tok[ti] = '\0';
        if (tok[0] >= '0' && tok[0] <= '9') {
            int n = atoi(tok);
            if (n >= 0 && n <= 100) s_pool[n] = true;
        } else {
            int sym = symbolFromToken(tok);
            if (sym >= 0 && sym < N_TOKENS) s_pool[sym] = true;
        }
        ti = 0;
    };
    while (*s) {
        if (*s == ',' || *s == '"' || *s == '{' || *s == '}'
            || *s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') {
            flush();
        } else if (ti < (int)sizeof(tok) - 1) {
            tok[ti++] = *s;
        }
        s++;
    }
    flush();
}

static String serializePool() {
    String out;
    bool first = true;
    for (int i = 0; i < N_TOKENS; i++) {
        if (!s_pool[i]) continue;
        if (!first) out += ",";
        first = false;
        if (i <= 100) out += String(i);
        else          out += SYMBOL_TOKEN_STR[i - 101];
    }
    return out;
}

static void savePool() {
    s_prefs.begin("dice", false);
    s_prefs.putString("pool", serializePool());
    s_prefs.putBool("init", true);
    s_prefs.end();
}

static void seedFromSetupTxt() {
    String poolStr = "1,2,3,4,5,6";
    if (SD_MMC.begin("/sdcard", true)) {
        File f = SD_MMC.open("/setup/setup.txt");
        if (f) {
            char line[160];
            while (f.available()) {
                int len = f.readBytesUntil('\n', line, sizeof(line) - 1);
                line[len] = '\0';
                const char *p = strstr(line, "DICE_POOL");
                if (p) {
                    p += strlen("DICE_POOL");
                    while (*p == ' ' || *p == '=') p++;
                    poolStr = String(p);
                    break;
                }
            }
            f.close();
        }
        SD_MMC.end();
    }
    parsePoolStr(poolStr.c_str());
}

static void loadPool() {
    s_prefs.begin("dice", true);
    bool init = s_prefs.getBool("init", false);
    if (init) {
        String s = s_prefs.getString("pool", "1,2,3,4,5,6");
        s_prefs.end();
        parsePoolStr(s.c_str());
    } else {
        s_prefs.end();
        seedFromSetupTxt();
        savePool();
    }
}

static void saveNumDice() {
    s_prefs.begin("dice", false);
    s_prefs.putInt("num", s_numDice);
    s_prefs.end();
}

static void loadNumDice() {
    s_prefs.begin("dice", true);
    s_numDice = s_prefs.getInt("num", 1);
    s_prefs.end();
    if (s_numDice < 1)        s_numDice = 1;
    if (s_numDice > MAX_DICE)  s_numDice = MAX_DICE;
}

static int countActive() {
    int n = 0;
    for (int i = 0; i < N_TOKENS; i++) if (s_pool[i]) n++;
    return n;
}

static bool isStandardDice() {
    for (int i = 0; i < N_TOKENS; i++) {
        bool wantSet = (i >= 1 && i <= 6);
        if (s_pool[i] != wantSet) return false;
    }
    return true;
}

static int pickFromPool() {
    int active[N_TOKENS], n = 0;
    for (int i = 0; i < N_TOKENS; i++) if (s_pool[i]) active[n++] = i;
    if (n == 0) return -1;
    return active[esp_random() % n];
}

// ── Symbol rendering helpers ─────────────────────────────────────────────────
static void drawStarShape(int16_t cx, int16_t cy, int16_t r, uint16_t col) {
    int16_t pts[10][2];
    for (int i = 0; i < 10; i++) {
        float ang = (90.0f - i * 36.0f) * (float)M_PI / 180.0f;
        float rad = (i & 1) ? r * 0.45f : (float)r;
        pts[i][0] = cx + (int16_t)(cosf(ang) * rad);
        pts[i][1] = cy - (int16_t)(sinf(ang) * rad);
    }
    for (int i = 0; i < 10; i++) {
        int j = (i + 1) % 10;
        canvas->fillTriangle(cx, cy, pts[i][0], pts[i][1], pts[j][0], pts[j][1], col);
    }
}

// Draw a token (number or symbol) centered at (cx, cy), with given hero size.
static void drawToken(int tok, int16_t cx, int16_t cy, uint16_t col, int hero) {
    if (tok < 0) return;
    if (tok <= 100) {
        char buf[8];
        snprintf(buf, sizeof(buf), "%d", tok);
        int n = strlen(buf);
        // Hero pixelated text — pick stride/pxSz based on requested size
        uint8_t sx, sy, mg;
        if (hero >= 9)      { sx = 9; sy = 10; mg = 2; }
        else if (hero >= 6) { sx = 6; sy = 7;  mg = 2; }
        else if (hero >= 4) { sx = 4; sy = 5;  mg = 1; }
        else                { sx = 2; sy = 2;  mg = 0; }
        int16_t cw = sx * 6 + mg;
        int16_t ch = sy * 8;
        canvas->setTextSize(sx, sy, mg);
        canvas->setTextColor(col);
        canvas->setCursor(cx - n * cw / 2, cy - ch / 2);
        canvas->print(buf);
    } else {
        int s = tok - 101;
        if (tok == TOK_STAR) {
            int16_t r = (int16_t)(hero * 8);
            drawStarShape(cx, cy, r, col);
        } else {
            char buf[2] = { SYMBOL_GLYPH[s], 0 };
            uint8_t sz = hero >= 9 ? 9 : hero >= 6 ? 6 : hero >= 4 ? 4 : 2;
            canvas->setTextSize(sz);
            canvas->setTextColor(col);
            int16_t cw = 6 * sz, chh = 8 * sz;
            canvas->setCursor(cx - cw / 2, cy - chh / 2);
            canvas->print(buf);
        }
    }
}

// ── Pip dice ────────────────────────────────────────────────────────────────
static const uint8_t DOTS[6][6][2] = {
    {{1,1},{9,9},{9,9},{9,9},{9,9},{9,9}},
    {{0,0},{2,2},{9,9},{9,9},{9,9},{9,9}},
    {{0,0},{1,1},{2,2},{9,9},{9,9},{9,9}},
    {{0,0},{2,0},{0,2},{2,2},{9,9},{9,9}},
    {{0,0},{2,0},{1,1},{0,2},{2,2},{9,9}},
    {{0,0},{2,0},{0,1},{2,1},{0,2},{2,2}},
};
static const uint8_t N_DOTS[6] = {1,2,3,4,5,6};

static void drawPipDots(int face, int16_t cx, int16_t cy, int16_t spread,
                        uint16_t dotCol, int16_t dotR) {
    int fi = face - 1;
    for (int d = 0; d < N_DOTS[fi]; d++) {
        int gc = DOTS[fi][d][0];
        int gr = DOTS[fi][d][1];
        if (gc == 9) break;
        int16_t dx = cx + (gc - 1) * spread;
        int16_t dy = cy + (gr - 1) * spread;
        canvas->fillCircle(dx, dy, dotR, dotCol);
    }
}

// Grid placement for die i of n. n==1 → big centred die (unchanged classic
// look); n>1 → 2-column grid, a lone die in an odd last row is centred. Right
// edge is left clear for the vertical BOOT/PWR pills.
static void diceCellGeom(int i, int n, int16_t &cx, int16_t &cy, int16_t &R) {
    if (n <= 1) { cx = LCD_WIDTH / 2; cy = LCD_HEIGHT / 2 - 10; R = 100; return; }
    const int16_t areaX = 8, areaY = 20;
    const int16_t areaW = LCD_WIDTH - 40;       // reserve right margin for pills
    const int16_t areaH = LCD_HEIGHT - 64;      // reserve bottom for the indicator
    const int cols = 2;
    int rows = (n + 1) / 2;
    int row  = i / cols;
    int col  = i % cols;
    int lastRowItems = n - cols * (rows - 1);
    int16_t cellW = areaW / cols;
    int16_t cellH = areaH / rows;
    if (row == rows - 1 && lastRowItems == 1) cx = areaX + areaW / 2;
    else                                      cx = areaX + col * cellW + cellW / 2;
    cy = areaY + row * cellH + cellH / 2;
    R  = (int16_t)((cellW < cellH ? cellW : cellH) / 2 - 6);
}

static int heroForR(int16_t R) {
    if (R >= 90) return 9;
    if (R >= 60) return 6;
    if (R >= 40) return 4;
    return 2;
}

// ── Roll-screen rendering ───────────────────────────────────────────────────
static void drawRoll() {
    canvas->fillScreen(0x0000);

    int active = countActive();
    if (active == 0) {
        int16_t cy = LCD_HEIGHT / 2 - 10;
        canvas->setTextSize(2);
        canvas->setTextColor(0xF800);
        const char *msg = "Empty pool";
        int16_t tw = (int16_t)(strlen(msg) * 12);
        canvas->setCursor((LCD_WIDTH - tw) / 2, cy - 8);
        canvas->print(msg);
        canvas->setTextColor(0x528A);
        const char *hint = "long BOOT to configure";
        tw = (int16_t)(strlen(hint) * 12);
        canvas->setCursor((LCD_WIDTH - tw) / 2, cy + 30);
        canvas->print(hint);
    } else {
        bool std = isStandardDice();
        int n = s_numDice;
        for (int i = 0; i < n; i++) {
            int16_t cx, cy, R;
            diceCellGeom(i, n, cx, cy, R);
            int16_t ox = 0, oy = 0;
            if (s_rolling) { ox = (int16_t)((esp_random() % 7) - 3);
                             oy = (int16_t)((esp_random() % 7) - 3); }
            uint16_t fg = s_rolling ? 0x7BEF : 0xFFFF;
            if (std) {
                int face = (s_results[i] >= 1 && s_results[i] <= 6) ? s_results[i] : 1;
                int16_t spread, dotR;
                if (n > 1) {
                    // Multi-die: visible body outline + pips pulled inward so
                    // they keep a margin to the border.
                    canvas->drawRoundRect(cx - R, cy - R, 2 * R, 2 * R, R / 4, 0x7BEF);
                    spread = (int16_t)(R * 0.5f);
                    dotR   = (int16_t)(R * 0.2f);
                } else {
                    spread = (int16_t)(R * 0.7f);   // classic single-die look
                    dotR   = (int16_t)(R * 0.3f);
                }
                drawPipDots(face, cx + ox, cy + oy, spread, fg, dotR);
            } else {
                drawToken(s_results[i], cx + ox, cy + oy, fg, heroForR(R));
            }
        }
        // Dice-count indicator
        canvas->setTextSize(1);
        canvas->setTextColor(0x4208);
        char ind[16];
        snprintf(ind, sizeof(ind), "%d dice", n);
        int16_t tw = (int16_t)(strlen(ind) * 6);
        canvas->setCursor((LCD_WIDTH - tw) / 2, LCD_HEIGHT - 28);
        canvas->print(ind);
    }

    draw_pill_label(canvas, 0, 0, "roll");
    draw_pill_label(canvas, 0, 1, "dice");

    draw_battery_g(canvas, LCD_WIDTH, LCD_HEIGHT);
    draw_watermark_g(canvas, LCD_WIDTH, LCD_HEIGHT);
    canvas->flush();
}

// ── Config-screen layout ─────────────────────────────────────────────────────
#define GRID_COLS  11
#define CELL_W     26
#define CELL_GAP    2
#define GRID_W     (GRID_COLS * CELL_W + (GRID_COLS + 1) * CELL_GAP)
#define GRID_X     ((LCD_WIDTH - GRID_W) / 2)
#define GRID_TOP   78

static const int16_t PRESET_Y = 36;
static const int16_t PRESET_H = 28;

struct Preset { const char *label; void (*fn)(); };

static void presetClear()  { for (int i = 0; i < N_TOKENS; i++) s_pool[i] = false; savePool(); }
static void presetDice()   { presetClear(); for (int i = 1; i <= 6; i++) s_pool[i] = true; savePool(); }
static void preset0to100() { for (int i = 0; i <= 100; i++) s_pool[i] = true;
                             for (int i = 101; i < N_TOKENS; i++) s_pool[i] = false; savePool(); }
static void presetSyms()   { for (int i = 0; i <= 100; i++) s_pool[i] = false;
                             for (int i = 101; i < N_TOKENS; i++) s_pool[i] = true; savePool(); }

static const Preset PRESETS[] = {
    { "1-6",    presetDice    },
    { "0-100",  preset0to100  },
    { "SYMBOLS", presetSyms   },
    { "NONE",   presetClear   },
};
static const int N_PRESETS = (int)(sizeof(PRESETS) / sizeof(PRESETS[0]));

static void drawCellLabel(int cell, int16_t cx, int16_t cy, uint16_t col) {
    if (cell <= 100) {
        char buf[4];
        snprintf(buf, sizeof(buf), "%d", cell);
        int n = strlen(buf);
        canvas->setTextSize(1);
        canvas->setTextColor(col);
        canvas->setCursor(cx - n * 3, cy - 4);
        canvas->print(buf);
    } else if (cell == TOK_STAR) {
        drawStarShape(cx, cy, 8, col);
    } else {
        int s = cell - 101;
        char buf[2] = { SYMBOL_GLYPH[s], 0 };
        canvas->setTextSize(2);
        canvas->setTextColor(col);
        canvas->setCursor(cx - 6, cy - 8);
        canvas->print(buf);
    }
}

static void drawConfig() {
    canvas->fillScreen(0x0000);

    canvas->setTextSize(2);
    canvas->setTextColor(0xFFFF);
    const char *title = "DICE POOL";
    int16_t tw = (int16_t)(strlen(title) * 12);
    canvas->setCursor((LCD_WIDTH - tw) / 2, 8);
    canvas->print(title);

    // Preset row — 4 buttons across the top
    int16_t pw = (LCD_WIDTH - 8 * 2 - (N_PRESETS - 1) * 6) / N_PRESETS;
    for (int i = 0; i < N_PRESETS; i++) {
        int16_t px = 8 + i * (pw + 6);
        canvas->fillRoundRect(px, PRESET_Y, pw, PRESET_H, 8, 0x18C3);
        canvas->drawRoundRect(px, PRESET_Y, pw, PRESET_H, 8, 0x39C7);
        canvas->setTextSize(1);
        canvas->setTextColor(0xFFFF);
        int16_t lw = (int16_t)(strlen(PRESETS[i].label) * 6);
        canvas->setCursor(px + (pw - lw) / 2, PRESET_Y + (PRESET_H - 8) / 2);
        canvas->print(PRESETS[i].label);
    }

    // Grid
    for (int c = 0; c < N_TOKENS; c++) {
        int row = c / GRID_COLS;
        int col = c % GRID_COLS;
        int16_t x = GRID_X + CELL_GAP + col * (CELL_W + CELL_GAP);
        int16_t y = GRID_TOP + row * (CELL_W + CELL_GAP);
        bool on = s_pool[c];
        uint16_t bg = on ? 0x07E0 : 0x1082;
        uint16_t fg = on ? 0x0000 : 0x7BEF;
        canvas->fillRoundRect(x, y, CELL_W, CELL_W, 4, bg);
        drawCellLabel(c, x + CELL_W / 2, y + CELL_W / 2, fg);
    }

    // Footer
    int active = countActive();
    char foot[40];
    snprintf(foot, sizeof(foot), "%d selected — BOOT to go back", active);
    canvas->setTextSize(1);
    canvas->setTextColor(0x7BEF);
    int16_t fw = (int16_t)(strlen(foot) * 6);
    canvas->setCursor((LCD_WIDTH - fw) / 2, LCD_HEIGHT - 18);
    canvas->print(foot);

    canvas->flush();
}

// ── Touch hit-test for config screen ─────────────────────────────────────────
static bool hitPreset(int16_t tx, int16_t ty, int *out) {
    if (ty < PRESET_Y || ty >= PRESET_Y + PRESET_H) return false;
    int16_t pw = (LCD_WIDTH - 8 * 2 - (N_PRESETS - 1) * 6) / N_PRESETS;
    for (int i = 0; i < N_PRESETS; i++) {
        int16_t px = 8 + i * (pw + 6);
        if (tx >= px && tx < px + pw) { *out = i; return true; }
    }
    return false;
}

static bool hitCell(int16_t tx, int16_t ty, int *out) {
    int relY = ty - GRID_TOP;
    int relX = tx - GRID_X - CELL_GAP;
    if (relY < 0 || relX < 0) return false;
    int row = relY / (CELL_W + CELL_GAP);
    int col = relX / (CELL_W + CELL_GAP);
    if (col >= GRID_COLS) return false;
    int idx = row * GRID_COLS + col;
    if (idx < 0 || idx >= N_TOKENS) return false;
    *out = idx;
    return true;
}

// ── Roll lifecycle ───────────────────────────────────────────────────────────
static void startRoll() {
    if (countActive() == 0) return;
    s_rolling   = true;
    s_animStep  = 0;
    s_animStart = millis();
    s_lastShake = millis();
    common_activity();
}

// ── Mode switches ────────────────────────────────────────────────────────────
static void enterConfig() {
    s_inConfig = true;
    s_rolling  = false;
    drawConfig();
}

static void exitConfig() {
    s_inConfig = false;
    savePool();
    drawRoll();
}

// ── App entry ────────────────────────────────────────────────────────────────
void app_dice_setup(Arduino_OLED *gfx) {
    (void)gfx;
    canvas = g_canvas;

    if (!expander.begin(0x20)) USBSerial.println("XCA9554 init failed");
    if (!hw_is_v2()) {   // V2 (CO5300): the EXIO1/2 low pulse resets/blanks the panel
      expander.pinMode(1, OUTPUT); expander.digitalWrite(1, LOW);
      expander.pinMode(2, OUTPUT); expander.digitalWrite(2, LOW);
      delay(20);
      expander.digitalWrite(1, HIGH);
      expander.digitalWrite(2, HIGH);
    }

    if (!qmi.begin(Wire, QMI8658_L_SLAVE_ADDRESS, IIC_SDA, IIC_SCL))
        USBSerial.println("QMI8658 not found");
    qmi.configAccelerometer(SensorQMI8658::ACC_RANGE_4G,
                            SensorQMI8658::ACC_ODR_250Hz,
                            SensorQMI8658::LPF_MODE_2);
    qmi.enableAccelerometer();

    if (!touch.begin(Wire, FT6X36_SLAVE_ADDRESS, IIC_SDA, IIC_SCL))
        USBSerial.println("FT6X36 init failed");

    loadPool();
    loadNumDice();
    for (int i = 0; i < MAX_DICE; i++) s_results[i] = 1;
    s_rolling    = false;
    s_bootWas    = false;
    s_bootDownAt = 0;
    s_bootLongFired = false;
    s_lastPwr    = 0;
    s_emaInit    = false;
    s_lastShake  = 0;
    s_inConfig   = false;
    s_touchWas   = false;
    randomSeed(esp_random());

    pinMode(BOOT_BTN, INPUT_PULLUP);
    drawRoll();
}

void app_dice_loop() {
    common_tick();
    uint32_t now = millis();

    // ── BOOT button: short = roll (or "back" in config); long = open config ─
    bool boot = (digitalRead(BOOT_BTN) == LOW);
    if (boot && !s_bootWas) {
        s_bootDownAt = now;
        s_bootLongFired = false;
    }
    // Long-press only opens config, and only from the roll screen.
    if (boot && !s_bootLongFired && !s_inConfig
        && (now - s_bootDownAt) >= BOOT_LONG_MS) {
        s_bootLongFired = true;
        common_activity();
        enterConfig();
    }
    if (!boot && s_bootWas) {
        if (!s_bootLongFired) {
            common_activity();
            if (s_inConfig)      exitConfig();   // short press = back
            else if (!s_rolling) startRoll();    // short press = roll
        }
        s_bootDownAt = 0;
    }
    s_bootWas = boot;

    // ── Touch (config mode only) ────────────────────────────────────────────
    if (s_inConfig) {
        int16_t tx[1], ty[1];
        bool touching = touch.getPoint(tx, ty, 1);
        if (touching && !s_touchWas) {
            int idx;
            if (hitPreset(tx[0], ty[0], &idx)) {
                PRESETS[idx].fn();
                drawConfig();
            } else if (hitCell(tx[0], ty[0], &idx)) {
                s_pool[idx] = !s_pool[idx];
                savePool();
                drawConfig();
            }
        }
        s_touchWas = touching;

        // Skip shake/PWR while configuring
        if (common_consume_pwr_short()) common_activity();
        delay(20);
        return;
    }

    // ── Shake to roll ───────────────────────────────────────────────────────
    if (qmi.getDataReady()) {
        float ax, ay, az;
        qmi.getAccelerometer(ax, ay, az);
        float A = 0.2f;
        if (!s_emaInit) { s_emaAx=ax; s_emaAy=ay; s_emaAz=az; s_emaInit=true; }
        else { s_emaAx+=A*(ax-s_emaAx); s_emaAy+=A*(ay-s_emaAy); s_emaAz+=A*(az-s_emaAz); }
        float mag = sqrtf(ax*ax + ay*ay + az*az);
        if (!s_rolling && mag > SHAKE_THRESH && now - s_lastShake > SHAKE_COOLDOWN) {
            startRoll();
        }
    }

    // ── Roll animation (~2 s) — every die rolls independently ───────────────
    if (s_rolling) {
        uint32_t elapsed = now - s_animStart;
        if (elapsed < 2000) {
            if (elapsed / 100 > s_animStep) {
                s_animStep++;
                for (int i = 0; i < s_numDice; i++) {
                    int p = pickFromPool();
                    if (p >= 0) s_results[i] = p;
                }
                drawRoll();
            }
        } else {
            for (int i = 0; i < s_numDice; i++) {
                int p = pickFromPool();
                if (p >= 0) s_results[i] = p;
            }
            s_rolling = false;
            drawRoll();
        }
        if (common_consume_pwr_short()) common_activity();   // drop PWR during roll
        delay(10);
        return;
    }

    // ── PWR short — change number of dice (1..MAX_DICE, wraps) ───────────────
    if (common_consume_pwr_short()) {
        common_activity();
        s_numDice = (s_numDice % MAX_DICE) + 1;
        saveNumDice();
        drawRoll();
    }

    delay(20);
}
