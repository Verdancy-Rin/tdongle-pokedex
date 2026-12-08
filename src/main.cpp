// tdongle-pokedex - Pokédex firmware for the LilyGo T-Dongle-S3 Plus
// Copyright (C) 2026 Verdancy-Rin
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This program is free software: you can redistribute it and/or modify it
// under the terms of the GNU General Public License as published by the Free
// Software Foundation, either version 3 of the License, or (at your option)
// any later version. It is distributed WITHOUT ANY WARRANTY; see the LICENSE
// file for details.
//
// Pokémon and all related names and artwork are trademarks and (c) of
// Nintendo, Game Freak and The Pokémon Company. They are not part of this
// program or covered by its licence.
//
// One button, the same three gestures everywhere:
//   press         next (menu item / Pokémon / new random / reveal / setting)
//   double press  previous
//   hold          a bar at the bottom steps through options; release to pick
//
// Main menu: Pokémon of the Day, Who's That Pokémon?, National Dex, Shiny Dex,
// Random, Settings. Plus a details page for any Pokémon on screen.
// On Pokémon of the Day a press flips between it and its details page.
//
// Shinies: Pokémon of the Day and Who's That Pokémon? can roll a shiny
// (odds set in Settings, default 1 in 90). Every shiny found is saved in the
// ESP32's flash (NVS) and backed up to /shinydex.json on the SD card.
//
// Pokémon of the Day needs the date, so the dongle joins Wi-Fi at start-up
// (details in include/secrets.h), gets the time, then turns Wi-Fi off.
//
// Data comes from the pack built by tools/Build-DataPack.ps1 in /pokedex on
// the SD card. Image format (.bin, little-endian):
//   uint16 width, uint16 height, uint16 frame_count, uint16 reserved
//   per frame: uint16 delay_ms, then width*height RGB565 pixels
//   0xF81F = transparent

#include <Arduino.h>
#include <algorithm>
#include <time.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include "esp_sntp.h"
#include <TFT_eSPI.h>
#include <OneButton.h>
#include <SD_MMC.h>
#include <ArduinoJson.h>

// Wi-Fi details live in include/secrets.h (git-ignored). Copy
// include/secrets.example.h to include/secrets.h and fill it in.
#if __has_include("secrets.h")
#include "secrets.h"
#endif
#ifndef WIFI_SSID
#define WIFI_SSID ""
#endif
#ifndef WIFI_PASSWORD
#define WIFI_PASSWORD ""
#endif

// TFT_eSPI includes FS.h with FS_NO_GLOBALS set, which hides the plain
// `File` name, so this sketch always writes fs::File.

// ---- Pins (T-Dongle-S3 Plus) -------------------------------------------
constexpr uint8_t PIN_BUTTON        = 0;   // the button on the dongle (BOOT)
constexpr uint8_t PIN_LED_DATA      = 40;  // APA102 data
constexpr uint8_t PIN_LED_CLOCK     = 39;  // APA102 clock
constexpr uint8_t PIN_TFT_BACKLIGHT = 38;  // LOW = backlight on

constexpr uint8_t PIN_SD_CLK = 12;
constexpr uint8_t PIN_SD_CMD = 16;
constexpr uint8_t PIN_SD_D0  = 14;
constexpr uint8_t PIN_SD_D1  = 17;
constexpr uint8_t PIN_SD_D2  = 21;
constexpr uint8_t PIN_SD_D3  = 18;

constexpr uint8_t LED_BRIGHTNESS = 6;      // APA102 global brightness, 0-31

// ---- Sleep ------------------------------------------------------------------
constexpr uint32_t DIM_AFTER_MS     = 2 * 60 * 1000UL;    // no presses for 2 min: dim
constexpr uint32_t OFF_AFTER_MS     = 10 * 60 * 1000UL;   // 10 min: screen + LED off
constexpr uint8_t  BACKLIGHT_FULL   = 255;
constexpr uint8_t  BACKLIGHT_DIM    = 40;                 // out of 255
constexpr uint8_t  LED_BRIGHTNESS_DIM = 1;                // APA102 brightness when dimmed
constexpr uint8_t  BACKLIGHT_CHANNEL = 0;                 // LEDC (PWM) channel for the backlight

// ---- Time ------------------------------------------------------------------
constexpr const char *TZ_INFO        = "GMT0BST,M3.5.0/1,M10.5.0";   // UK time, so the day flips at local midnight
constexpr uint32_t    WIFI_TIMEOUT_MS = 30000;
constexpr int         RESYNC_HOUR     = 4;                   // quiet daily clock re-sync at 04:xx
constexpr uint32_t    RETRY_AFTER_MS  = 60 * 60 * 1000UL;    // after a failed start-up, try again hourly
constexpr const char *SPECIES_COUNT_URL = "https://pokeapi.co/api/v2/pokemon-species?limit=1";

// ---- Button timing ---------------------------------------------------------
constexpr int      CLICK_MS     = 250;     // max gap for a double press (single press waits this long)
constexpr int      PRESS_MS     = 600;     // how long until a press becomes a hold
constexpr uint32_t HOLD_STEP_MS = 900;     // time each hold option stays up

// ---- Layout ----------------------------------------------------------------
constexpr int      SCREEN_W     = 160;
constexpr int      SCREEN_H     = 80;
constexpr int      SPRITE_W     = 80;       // left area for the sprite
constexpr int      PANEL_X      = 82;       // right-hand text panel
constexpr int      PANEL_W      = SCREEN_W - PANEL_X;
constexpr int      BAND_Y       = 64;       // hold-option bar
constexpr int      BAND_H       = SCREEN_H - BAND_Y;
constexpr int      TICKER_Y     = 68;       // details page scrolling text
constexpr int      TICKER_H     = SCREEN_H - TICKER_Y;

constexpr uint16_t BG           = TFT_BLACK;
constexpr uint16_t TRANSPARENT  = 0xF81F;
constexpr uint16_t BAND_BG      = 0x18E3;   // dark grey
constexpr uint16_t BAND_FILL    = 0xFEA0;   // gold progress line
constexpr uint16_t GOLD         = 0xFEA0;
constexpr uint16_t QUIZ_FALLBACK_BG = 0x3B5D;   // sky blue, if the starburst can't be allocated

// First national dex number of each generation
const int  GEN_START[]  = {1, 152, 252, 387, 494, 650, 722, 810, 906};
const char *GEN_NAME[]  = {"I", "II", "III", "IV", "V", "VI", "VII", "VIII", "IX"};
constexpr int GEN_COUNT = sizeof(GEN_START) / sizeof(GEN_START[0]);

const char *MONTHS[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};

// ---- Shiny odds (Settings) ---------------------------------------------------
struct OddsOption {
    uint16_t oneIn;
    const char *note;   // how often that is for Pokémon of the Day alone
};

const OddsOption ODDS[] = {
    {32,   "about once a month"},
    {90,   "once a season (default)"},
    {128,  "every 4 months or so"},
    {512,  "about once a year"},
    {4096, "game odds: very rare"},
};
constexpr int ODDS_COUNT   = sizeof(ODDS) / sizeof(ODDS[0]);
constexpr int ODDS_DEFAULT = 1;   // 1 in 90: roughly one shiny a season

// ---- Type colours (LED) ----------------------------------------------------
struct TypeColour {
    const char *name;
    uint8_t r, g, b;
};

const TypeColour TYPE_COLOURS[] = {
    {"normal",   168, 167, 122}, {"fire",     238, 129,  48}, {"water",     99, 144, 240},
    {"electric", 247, 208,  44}, {"grass",    122, 199,  76}, {"ice",      150, 217, 214},
    {"fighting", 194,  46,  40}, {"poison",   163,  62, 161}, {"ground",   226, 191, 101},
    {"flying",   169, 143, 243}, {"psychic",  249,  85, 135}, {"bug",      166, 185,  26},
    {"rock",     182, 161,  54}, {"ghost",    115,  87, 151}, {"dragon",   111,  53, 252},
    {"dark",     112,  87,  70}, {"steel",    183, 183, 206}, {"fairy",    214, 133, 173},
};

// ---- APA102 LED ----------------------------------------------------------
// Driven directly instead of FastLED: FastLED.show() switched GPIO0 (the
// button) to an output on this board. See the Project's toolchain notes.
uint8_t ledBaseR = 0, ledBaseG = 0, ledBaseB = 0;   // colour the shiny twinkle fades from

enum class SleepState { Awake, Dim, Off };
SleepState sleepState = SleepState::Awake;

bool ledAllowed();   // the LED setting (defined further down, with the screen state)

void apa102SendByte(uint8_t b) {
    for (int bit = 7; bit >= 0; bit--) {
        digitalWrite(PIN_LED_DATA, (b >> bit) & 1);
        digitalWrite(PIN_LED_CLOCK, HIGH);
        digitalWrite(PIN_LED_CLOCK, LOW);
    }
}

void setLed(uint8_t r, uint8_t g, uint8_t b) {
    if (sleepState == SleepState::Off || !ledAllowed()) r = g = b = 0;   // asleep or LED turned off
    uint8_t level = sleepState == SleepState::Dim ? LED_BRIGHTNESS_DIM : LED_BRIGHTNESS;
    for (int i = 0; i < 4; i++) apa102SendByte(0x00);   // start frame
    apa102SendByte(0xE0 | (level & 0x1F));               // header + brightness
    apa102SendByte(b);                                   // colour order: B, G, R
    apa102SendByte(g);
    apa102SendByte(r);
    for (int i = 0; i < 4; i++) apa102SendByte(0xFF);   // end frame
}

void setLedForType(const char *typeName) {
    ledBaseR = ledBaseG = ledBaseB = 0;
    for (const auto &t : TYPE_COLOURS) {
        if (strcmp(t.name, typeName) == 0) {
            ledBaseR = t.r; ledBaseG = t.g; ledBaseB = t.b;
            break;
        }
    }
    setLed(ledBaseR, ledBaseG, ledBaseB);
}

// ---- Images (.bin from the data pack) -------------------------------------
struct Image {
    uint16_t width = 0, height = 0, frames = 0;
    uint8_t *data = nullptr;   // whole file, in PSRAM

    size_t frameStride() const { return 2 + (size_t)width * height * 2; }
    uint16_t delayMs(uint16_t f) const {
        const uint8_t *p = data + 8 + f * frameStride();
        return p[0] | (p[1] << 8);
    }
    uint16_t *pixels(uint16_t f) const {
        return (uint16_t *)(data + 8 + f * frameStride() + 2);
    }
    void release() {
        free(data);
        data = nullptr;
        width = height = frames = 0;
    }
};

bool loadImage(const char *path, Image &img) {
    img.release();

    fs::File file = SD_MMC.open(path);
    if (!file) {
        Serial.printf("Missing image: %s\n", path);
        return false;
    }
    size_t size = file.size();
    uint8_t *buf = (uint8_t *)ps_malloc(size);
    if (!buf) buf = (uint8_t *)malloc(size);
    if (!buf) {
        Serial.printf("Out of memory loading %s (%u bytes)\n", path, (unsigned)size);
        file.close();
        return false;
    }
    size_t got = file.read(buf, size);
    file.close();

    uint16_t w = buf[0] | (buf[1] << 8);
    uint16_t h = buf[2] | (buf[3] << 8);
    uint16_t n = buf[4] | (buf[5] << 8);
    size_t expected = 8 + (size_t)n * (2 + (size_t)w * h * 2);
    if (got != size || size < 8 || expected != size || w == 0 || h == 0 || n == 0) {
        Serial.printf("Bad image file: %s\n", path);
        free(buf);
        return false;
    }
    img.data = buf;
    img.width = w;
    img.height = h;
    img.frames = n;
    return true;
}

// ---- Pokédex entry -------------------------------------------------------------
struct Entry {
    int  id = 0;
    char name[24] = "";
    char genus[32] = "";
    char flavor[320] = "";
    char types[2][12] = {"", ""};
    int  typeIds[2] = {0, 0};
    int  typeCount = 0;
    int  heightDm = 0;
    int  weightHg = 0;
};

// ---- Shiny Dex -------------------------------------------------------------------
enum ShinySource : uint8_t { SOURCE_DAY = 1, SOURCE_QUIZ = 2 };

struct ShinyRecord {        // 12 bytes, stored as one blob in NVS
    uint16_t id;
    uint8_t  times;         // how many times it's been found
    uint8_t  source;        // ShinySource of the first find
    uint32_t firstDate;     // YYYYMMDD, 0 if the date wasn't known
    uint32_t lastDate;
};

constexpr int MAX_SHINIES = 1100;
ShinyRecord  *shinies = nullptr;    // kept sorted by id
int           shinyCount = 0;
Preferences   prefs;

// ---- Hardware & state -------------------------------------------------------
TFT_eSPI tft;
TFT_eSprite ticker(&tft);       // details page scrolling text strip
TFT_eSprite genusStrip(&tft);   // details page genus (ping-pong scroll when too long)
OneButton button;               // pin is configured in setup()

uint16_t spriteBuffer[SPRITE_W * SCREEN_H];   // compose buffer for the sprite area

enum class Screen { Menu, Dex, Details, Quiz, Day, ShinyDex, Settings };
enum class DexMode { National, Random };

Screen  screen = Screen::Menu;
DexMode dexMode = DexMode::National;
Screen  detailsFrom = Screen::Dex;   // where "Back" on the details page goes
int     menuIndex = 0;
bool    quizRevealed = false;
bool    quizShiny = false;

int   pokemonCount = 0;
Entry entry;
bool  entryShiny = false;      // showing the shiny sprite + sparkles
Image sprite;
uint16_t spriteFrame = 0;
uint32_t frameShownAt = 0;
uint32_t sparkleDrawnAt = 0;
uint32_t ledTwinkleAt = 0;

// Random mode: remember recent rolls so a double press can go back
constexpr int HISTORY_SIZE = 32;
int historyIds[HISTORY_SIZE];
int historyLen = 0;

// Details ticker
int      tickerX = SCREEN_W;
int      tickerTextW = 0;
uint32_t tickerMovedAt = 0;

// Details genus: scrolls left, pauses, scrolls back, pauses...
constexpr int      GENUS_Y        = 31;
constexpr int      GENUS_H        = 8;
constexpr uint32_t GENUS_STEP_MS  = 60;
constexpr uint32_t GENUS_PAUSE_MS = 1200;
int      genusOffset = 0;
int      genusMaxOffset = 0;      // 0 = fits, no scrolling
int      genusDir = 1;
uint32_t genusNextMoveAt = 0;

// Full-screen backgrounds, built with maths at boot into PSRAM
uint16_t *quizBg  = nullptr;   // Who's That Pokémon?: starburst
uint16_t *dexBg   = nullptr;   // National Dex + Random: Pokédex screen in a red casing
uint16_t *dayBg   = nullptr;   // Pokémon of the Day: sunrise
uint16_t *shinyBg = nullptr;   // Shiny Dex: night sky

// Pokémon of the Day
int      dayKeyShown = 0;
uint32_t dayCheckedAt = 0;

// Shiny Dex browsing
int shinyIndex = 0;

// Settings
int  oddsIndex = ODDS_DEFAULT;    // saved value
int  settingsOddsIndex = 0;       // value being edited
bool ledOn = true;                // saved value
bool settingsLedOn = true;        // value being edited (previewed live on the Settings screen)
int  settingsRow = 0;             // 0 = shiny odds, 1 = LED
constexpr int SETTINGS_ROWS = 2;

// Wi-Fi / clock
enum class WifiState { Off, Connecting, Done, Failed };
WifiState wifiState = WifiState::Off;
uint32_t  wifiStartedAt = 0;
volatile bool sntpSynced = false;   // set by the SNTP callback when the time arrives
int       lastSyncKey = 0;          // YYYYMMDD of the last successful sync
uint32_t  resyncCheckedAt = 0;

// "Update available": PokéAPI's species count vs the one the pack was built with
int  packSpeciesCount = 0;
volatile int latestSpeciesCount = 0;
volatile bool updateCheckRunning = false;
bool updateCheckDone = false;       // done for this Wi-Fi session
bool updateAvailable = false;

// National Dex: remember where you were (saved to flash a few seconds after you stop)
int      dexLastId = 1;
bool     dexDirty = false;
uint32_t dexChangedAt = 0;
constexpr uint32_t DEX_SAVE_DELAY_MS = 5000;

// Sleep
uint32_t lastActivityAt = 0;
bool     swallowPress = false;      // the press that wakes the screen does nothing else

// ---- Main menu ---------------------------------------------------------------
enum class MenuId { NationalDex, Random, Quiz, OfTheDay, ShinyDex, Settings };

struct MenuItem {
    MenuId   id;
    const char *line1;
    const char *line2;     // optional second line
    uint8_t  r, g, b;      // accent: icon + LED
};

const MenuItem MENU[] = {
    {MenuId::OfTheDay,    "Pokemon of",   "the Day",  250, 140,  40},
    {MenuId::Quiz,        "Who's That",   "Pokemon?", 250, 200,  40},
    {MenuId::NationalDex, "National Dex", nullptr,    220,  60,  60},
    {MenuId::ShinyDex,    "Shiny Dex",    nullptr,    255, 215,  80},
    {MenuId::Random,      "Random",       nullptr,    170,  90, 230},
    {MenuId::Settings,    "Settings",     nullptr,    120, 160, 200},
};
constexpr int MENU_COUNT = sizeof(MENU) / sizeof(MENU[0]);

// ---- Hold options ------------------------------------------------------------
enum class Action { Open, Details, JumpGen, First, Home, Back, Save, Exit, Cancel };

struct HoldOption {
    Action action;
    char   label[20];
};

HoldOption holdOptions[6];
int        holdCount = 0;
int        holdIndex = -1;
bool       holdActive = false;
uint32_t   holdStartedAt = 0;
int        holdProgressPx = 0;

// Forward declarations
void redrawScreen();
void panelText(const char *text, int x, int y, int font, uint16_t colour, uint8_t datum);
uint16_t numberColourFor(Screen owner);
void drawSpriteArea();
void drawMenu();

// ---- Helpers -------------------------------------------------------------------
uint32_t mix32(uint32_t x) {   // fixed integer hash: same answer on every dongle
    x ^= x >> 16; x *= 0x7feb352dU;
    x ^= x >> 15; x *= 0x846ca68bU;
    x ^= x >> 16;
    return x;
}

int randomId(int avoid) {
    if (pokemonCount <= 1) return 1;
    int id;
    do {
        id = (int)(esp_random() % (uint32_t)pokemonCount) + 1;
    } while (id == avoid);
    return id;
}

bool rollShiny() {
    return esp_random() % ODDS[oddsIndex].oneIn == 0;
}

int nextGenStart(int id) {
    for (int g = 0; g < GEN_COUNT; g++) {
        if (GEN_START[g] > id && GEN_START[g] <= pokemonCount) return g;
    }
    return 0;   // wrap round to Gen I
}

void copyText(char *dst, size_t size, const char *src) {
    strlcpy(dst, src ? src : "", size);
}

// "08 Dec 2026" from YYYYMMDD
void formatDate(uint32_t key, char *out, size_t size) {
    if (key == 0) {
        copyText(out, size, "date unknown");
        return;
    }
    int month = (key / 100) % 100;
    snprintf(out, size, "%02d %s %04d", (int)(key % 100),
             (month >= 1 && month <= 12) ? MONTHS[month - 1] : "???", (int)(key / 10000));
}

// ---- Wi-Fi and the date ---------------------------------------------------------
bool wifiConfigured() { return strlen(WIFI_SSID) > 0; }
bool timeValid()      { return time(nullptr) > 1700000000; }   // i.e. after Nov 2023

int todaysKey() {
    time_t now = time(nullptr);
    struct tm t;
    localtime_r(&now, &t);
    return (t.tm_year + 1900) * 10000 + (t.tm_mon + 1) * 100 + t.tm_mday;
}

void onTimeSynced(struct timeval *) {
    sntpSynced = true;
}

void startWifi() {
    if (!wifiConfigured()) return;
    sntpSynced = false;
    updateCheckDone = false;
    WiFi.mode(WIFI_STA);
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    configTzTime(TZ_INFO, "pool.ntp.org", "time.google.com");
    wifiState = WifiState::Connecting;
    wifiStartedAt = millis();
    Serial.println("Wi-Fi: connecting to get the date");
}

void stopWifi() {
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
}

// Runs in the background (its own task) so the screen keeps animating: asks
// PokéAPI how many species there are, to spot when the pack is out of date.
// Only reads one public number; certificate checking is skipped to keep it
// small, which is fine for this.
void updateCheckTask(void *) {
    WiFiClientSecure client;
    client.setInsecure();
    HTTPClient http;
    http.setTimeout(8000);
    if (http.begin(client, SPECIES_COUNT_URL)) {
        if (http.GET() == 200) {
            JsonDocument doc;
            String body = http.getString();
            if (!deserializeJson(doc, body.c_str())) latestSpeciesCount = doc["count"] | 0;
        }
        http.end();
    }
    updateCheckRunning = false;
    vTaskDelete(nullptr);
}

void finishWifi(WifiState result) {
    stopWifi();
    wifiState = result;
    if (latestSpeciesCount > 0 && packSpeciesCount > 0) {
        updateAvailable = latestSpeciesCount > packSpeciesCount;
        Serial.printf("Update check: PokeAPI has %d species, pack has %d%s\n", latestSpeciesCount,
                      packSpeciesCount, updateAvailable ? " - update available" : "");
    }
}

// Called from loop(): once the clock is set (and the update check is done),
// Wi-Fi goes off again.
void serviceWifi() {
    if (wifiState != WifiState::Connecting) return;

    if (sntpSynced && timeValid()) {
        if (!updateCheckDone && !updateCheckRunning) {
            updateCheckRunning = true;
            updateCheckDone = true;
            xTaskCreate(updateCheckTask, "updateCheck", 12288, nullptr, 1, nullptr);
            return;
        }
        if (updateCheckRunning && millis() - wifiStartedAt < WIFI_TIMEOUT_MS + 15000) return;
        lastSyncKey = todaysKey();
        finishWifi(WifiState::Done);
        Serial.printf("Wi-Fi: got the date (%d), Wi-Fi off\n", lastSyncKey);
    } else if (millis() - wifiStartedAt > WIFI_TIMEOUT_MS) {
        finishWifi(timeValid() ? WifiState::Done : WifiState::Failed);   // a failed re-sync keeps the old time
        Serial.println("Wi-Fi: timed out");
    }
}

// Called from loop() about once a minute: re-sync the clock each night at
// RESYNC_HOUR, and keep retrying hourly if start-up couldn't get the date.
void maybeResync() {
    if (!wifiConfigured() || wifiState == WifiState::Connecting || updateCheckRunning) return;
    if (!timeValid()) {
        if (wifiState == WifiState::Failed && millis() - wifiStartedAt > RETRY_AFTER_MS) startWifi();
        return;
    }
    time_t now = time(nullptr);
    struct tm t;
    localtime_r(&now, &t);
    if (t.tm_hour == RESYNC_HOUR && lastSyncKey != todaysKey()) {
        Serial.println("Wi-Fi: nightly clock re-sync");
        startWifi();
    }
}

// Small signal-bars icon in the top-right of the menu: how the date is doing.
//   green = date set from Wi-Fi, amber = connecting, red = couldn't connect,
//   grey = Wi-Fi not set up. (Wi-Fi itself is switched off once the date is set.)
uint16_t clockStatusColour() {
    if (timeValid())                          return TFT_GREEN;
    if (!wifiConfigured())                    return TFT_DARKGREY;
    if (wifiState == WifiState::Connecting)   return TFT_ORANGE;
    return TFT_RED;
}

const char *clockStatusText() {
    if (timeValid())                          return "Clock: set via Wi-Fi";
    if (!wifiConfigured())                    return "Clock: Wi-Fi not set up";
    if (wifiState == WifiState::Connecting)   return "Clock: connecting...";
    return "Clock: Wi-Fi failed";
}

uint16_t clockIconDrawn = 0xFFFF;
bool     updateDotDrawn = false;

// Draws onto g: the screen itself, or the menu's off-screen canvas.
// clearBehind paints a black box first (only needed when drawing straight
// onto the screen without redrawing everything).
void drawClockIcon(TFT_eSPI &g, bool clearBehind) {
    uint16_t c = clockStatusColour();
    const int x = SCREEN_W - 12, base = 10;
    if (clearBehind) g.fillRect(x - 1, 0, 13, 12, BG);
    for (int i = 0; i < 3; i++) {
        int h = 3 + i * 3;
        g.fillRect(x + i * 4, base - h, 3, h, c);
    }
    // Gold dot: PokéAPI has more Pokémon than the data pack - re-run the script
    if (updateAvailable) g.fillCircle(x - 6, 5, 2, GOLD);
    clockIconDrawn = c;
    updateDotDrawn = updateAvailable;
}

// ---- Settings + Shiny Dex storage ---------------------------------------------------
void loadSettings() {
    int saved = prefs.getUChar("odds", ODDS_DEFAULT);
    oddsIndex = (saved >= 0 && saved < ODDS_COUNT) ? saved : ODDS_DEFAULT;
    dexLastId = prefs.getUShort("dexLast", 1);
    ledOn = prefs.getUChar("led", 1) != 0;   // checked against the pack size once it's open
}

void saveSettings() {
    prefs.putUChar("odds", (uint8_t)oddsIndex);
    prefs.putUChar("led", ledOn ? 1 : 0);
}

bool ledAllowed() {
    return screen == Screen::Settings ? settingsLedOn : ledOn;
}

// Backup copy on the SD card, outside /pokedex so rebuilding the pack can't touch it.
void writeShinyBackup() {
    JsonDocument doc;
    doc["format"] = "tdongle-shinydex";
    doc["version"] = 1;
    JsonArray list = doc["shinies"].to<JsonArray>();
    for (int i = 0; i < shinyCount; i++) {
        JsonObject o = list.add<JsonObject>();
        o["id"]     = shinies[i].id;
        o["times"]  = shinies[i].times;
        o["source"] = shinies[i].source == SOURCE_DAY ? "day" : "quiz";
        o["first"]  = shinies[i].firstDate;
        o["last"]   = shinies[i].lastDate;
    }
    fs::File file = SD_MMC.open("/shinydex.json", "w");
    if (!file) {
        Serial.println("Shiny Dex: couldn't write SD backup");
        return;
    }
    serializeJsonPretty(doc, file);
    file.close();
}

bool restoreShinyBackup() {
    fs::File file = SD_MMC.open("/shinydex.json");
    if (!file) return false;
    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, file);
    file.close();
    if (err) return false;

    shinyCount = 0;
    for (JsonObject o : doc["shinies"].as<JsonArray>()) {
        if (shinyCount >= MAX_SHINIES) break;
        ShinyRecord &r = shinies[shinyCount++];
        r.id        = o["id"] | 0;
        r.times     = o["times"] | 1;
        r.source    = strcmp(o["source"] | "day", "quiz") == 0 ? SOURCE_QUIZ : SOURCE_DAY;
        r.firstDate = o["first"] | 0;
        r.lastDate  = o["last"] | 0;
    }
    std::sort(shinies, shinies + shinyCount,
              [](const ShinyRecord &a, const ShinyRecord &b) { return a.id < b.id; });
    return shinyCount > 0;
}

void saveShinyDex() {
    prefs.putBytes("shinies", shinies, shinyCount * sizeof(ShinyRecord));
    writeShinyBackup();
}

void loadShinyDex() {
    shinies = (ShinyRecord *)ps_malloc(MAX_SHINIES * sizeof(ShinyRecord));
    if (!shinies) shinies = (ShinyRecord *)malloc(MAX_SHINIES * sizeof(ShinyRecord));
    shinyCount = 0;
    if (!shinies) return;

    size_t bytes = prefs.getBytesLength("shinies");
    if (bytes > 0 && bytes % sizeof(ShinyRecord) == 0 && bytes <= MAX_SHINIES * sizeof(ShinyRecord)) {
        prefs.getBytes("shinies", shinies, bytes);
        shinyCount = bytes / sizeof(ShinyRecord);
    } else if (restoreShinyBackup()) {
        // Flash was wiped (e.g. full erase) but the SD backup survived
        prefs.putBytes("shinies", shinies, shinyCount * sizeof(ShinyRecord));
        Serial.println("Shiny Dex: restored from SD backup");
    }
    Serial.printf("Shiny Dex: %d found\n", shinyCount);
}

int findShiny(int id) {
    for (int i = 0; i < shinyCount; i++) {
        if (shinies[i].id == id) return i;
    }
    return -1;
}

// Returns true if this is a brand-new entry in the Shiny Dex.
bool recordShiny(int id, uint8_t source, uint32_t dateKey) {
    if (!shinies) return false;
    int i = findShiny(id);
    if (i >= 0) {
        // Re-opening today's Pokémon of the Day mustn't count again
        if (source == SOURCE_DAY && dateKey != 0 && shinies[i].lastDate == dateKey) return false;
        if (shinies[i].times < 255) shinies[i].times++;
        shinies[i].lastDate = dateKey;
        saveShinyDex();
        return false;
    }
    if (shinyCount >= MAX_SHINIES) return false;

    int pos = 0;
    while (pos < shinyCount && shinies[pos].id < id) pos++;
    memmove(shinies + pos + 1, shinies + pos, (shinyCount - pos) * sizeof(ShinyRecord));
    shinies[pos] = {(uint16_t)id, 1, source, dateKey, dateKey};
    shinyCount++;
    saveShinyDex();
    return true;
}

// ---- Loading ---------------------------------------------------------------------
bool loadEntry(int id, bool shiny = false) {
    char path[48];
    snprintf(path, sizeof(path), "/pokedex/data/%04d.json", id);

    fs::File file = SD_MMC.open(path);
    if (!file) {
        Serial.printf("Missing entry: %s\n", path);
        return false;
    }
    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, file);
    file.close();
    if (err) {
        Serial.printf("Bad entry: %s (%s)\n", path, err.c_str());
        return false;
    }

    entry = Entry();
    entry.id = id;
    copyText(entry.name,   sizeof(entry.name),   doc["name"]   | "???");
    copyText(entry.genus,  sizeof(entry.genus),  doc["genus"]  | "");
    copyText(entry.flavor, sizeof(entry.flavor), doc["flavor"] | "");
    entry.heightDm = doc["height_dm"] | 0;
    entry.weightHg = doc["weight_hg"] | 0;

    JsonArray typeNames = doc["types"];
    JsonArray typeIds = doc["type_ids"];
    for (size_t i = 0; i < typeNames.size() && i < 2; i++) {
        copyText(entry.types[i], sizeof(entry.types[i]), typeNames[i] | "");
        entry.typeIds[i] = typeIds[i] | 0;
        entry.typeCount++;
    }

    // Sprite: the shiny one if asked for and the pack has it
    sprite.release();
    entryShiny = shiny;
    const char *spritePath = nullptr;
    if (shiny) spritePath = doc["sprite_shiny"] | (const char *)nullptr;
    if (!spritePath) spritePath = doc["sprite"] | (const char *)nullptr;
    if (spritePath) {
        char full[48];
        snprintf(full, sizeof(full), "/pokedex/%s", spritePath);
        loadImage(full, sprite);
    }
    spriteFrame = 0;
    frameShownAt = millis();

    Serial.printf("#%04d %s%s (%u frames)\n", id, entry.name, shiny ? " (shiny)" : "", (unsigned)sprite.frames);
    return true;
}

// ---- Who's That Pokémon? background ---------------------------------------------
// An original starburst drawn with maths at boot: a white core with white and
// cyan rays on a red background with orange diagonal streaks. The rays taper
// off before the text panel and the streaks are toned down there, so the
// text on the right stays readable.
void buildQuizBackground() {
    quizBg = (uint16_t *)ps_malloc(SCREEN_W * SCREEN_H * sizeof(uint16_t));
    if (!quizBg) return;

    constexpr int   RAYS = 32;
    constexpr float CX = SPRITE_W / 2.0f, CY = SCREEN_H / 2.0f;
    constexpr float RAY_EDGE = PANEL_X - 4;   // rays must end before this x
    float rayLen[RAYS], rayWidth[RAYS];
    bool  rayCyan[RAYS];

    uint32_t seed = 12345;   // fixed seed: the same burst every time
    auto rnd = [&seed]() {
        seed = seed * 1664525u + 1013904223u;
        return (seed >> 8) / 16777216.0f;
    };
    for (int i = 0; i < RAYS; i++) {
        rayLen[i]   = 42 + rnd() * 40;
        rayWidth[i] = 0.45f + rnd() * 0.40f;
        rayCyan[i]  = rnd() < 0.6f;
    }

    const uint16_t white  = tft.color565(255, 255, 255);
    const uint16_t cyan   = tft.color565(110, 240, 235);
    const uint16_t pale   = tft.color565(200, 250, 248);
    const uint16_t red    = tft.color565(225,  30,  10);
    const uint16_t red2   = tft.color565(240,  50,  25);
    const uint16_t orange = tft.color565(255,  85,   0);

    for (int y = 0; y < SCREEN_H; y++) {
        for (int x = 0; x < SCREEN_W; x++) {
            float dx = x - CX, dy = y - CY;
            float r = sqrtf(dx * dx + dy * dy);
            float a = atan2f(dy, dx);
            if (a < 0) a += 2 * PI;

            int band = (int)floorf((x * 0.55f - y) / 6.0f);
            band = ((band % 5) + 5) % 5;
            uint16_t c;
            if (x < RAY_EDGE - 6) c = band == 0 ? orange : (band == 2 ? red2 : red);
            else                  c = band == 0 ? red2 : red;   // calm behind the text

            if (r < 20) {
                c = white;
            } else {
                float seg = a / (2 * PI) * RAYS;
                int   i = (int)seg % RAYS;
                float frac = seg - floorf(seg) - 0.5f;
                // Shorten rays that point right so they end before the text panel
                float dirX = cosf((i + 0.5f) / RAYS * 2 * PI);
                float len = rayLen[i];
                if (dirX > 0.05f) len = std::min(len, (RAY_EDGE - CX) / dirX);
                float taper = 1 - r / len;
                if (taper > 0 && fabsf(frac) < rayWidth[i] * taper) {
                    c = (r < 30 || !rayCyan[i]) ? white : cyan;
                } else if (r < 27) {
                    c = pale;
                }
            }
            quizBg[y * SCREEN_W + x] = c;
        }
    }
}

// Helpers for the other backgrounds
uint16_t *allocScreen() {
    return (uint16_t *)ps_malloc(SCREEN_W * SCREEN_H * sizeof(uint16_t));
}

struct Rgb { float r, g, b; };

Rgb mixRgb(Rgb a, Rgb b, float t) {
    t = std::max(0.0f, std::min(1.0f, t));
    return {a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t};
}

uint16_t rgb565(Rgb c) {
    return tft.color565((uint8_t)c.r, (uint8_t)c.g, (uint8_t)c.b);
}

// National Dex / Random: a teal grid "screen" for the sprite, set in a
// Pokédex-red casing with faint diagonal stripes behind the text. The grid
// itself is redrawn every frame in drawSpriteArea() so it can scroll.
constexpr int DEX_SCREEN_MIN = 3, DEX_SCREEN_MAX = 76;   // the teal screen, inclusive
constexpr int DEX_GRID       = 8;                         // grid spacing, px
constexpr uint32_t DEX_GRID_STEP_MS = 90;                 // scroll speed: 1 px per step
uint16_t dexScreenColour = 0, dexGridColour = 0;
int      dexGridOffset = 0;
uint32_t dexGridMovedAt = 0;

void buildDexBackground() {
    dexBg = allocScreen();
    if (!dexBg) return;
    const uint16_t casing  = tft.color565(225, 12, 40);   // close to the classic Pokédex red
    const uint16_t stripe  = tft.color565(245, 50, 70);
    dexScreenColour        = tft.color565(20, 60, 62);
    dexGridColour          = tft.color565(32, 84, 86);
    for (int y = 0; y < SCREEN_H; y++) {
        for (int x = 0; x < SCREEN_W; x++) {
            uint16_t c;
            bool inScreen = x >= DEX_SCREEN_MIN && x <= DEX_SCREEN_MAX &&
                            y >= DEX_SCREEN_MIN && y <= DEX_SCREEN_MAX;
            if (!inScreen)                                 c = ((x + y) % 7) ? casing : stripe;
            else if (x % DEX_GRID == 0 || y % DEX_GRID == 0) c = dexGridColour;
            else                                           c = dexScreenColour;
            dexBg[y * SCREEN_W + x] = c;
        }
    }
}

// Pokémon of the Day: a dawn sky (blue -> pink -> orange) with a glowing sun
// behind the sprite.
void buildDayBackground() {
    dayBg = allocScreen();
    if (!dayBg) return;
    const Rgb top = {40, 50, 120}, mid = {235, 120, 110}, bottom = {255, 190, 90};
    const Rgb sun = {255, 240, 190};
    for (int y = 0; y < SCREEN_H; y++) {
        float t = y / (float)(SCREEN_H - 1);
        Rgb sky = t < 0.6f ? mixRgb(top, mid, t / 0.6f) : mixRgb(mid, bottom, (t - 0.6f) / 0.4f);
        for (int x = 0; x < SCREEN_W; x++) {
            Rgb c = sky;
            float r = sqrtf((x - 40.0f) * (x - 40.0f) + (y - 46.0f) * (y - 46.0f));
            if (r < 26) c = mixRgb(sun, sky, (r - 18) / 8);
            dayBg[y * SCREEN_W + x] = rgb565(c);
        }
    }
}

// Shiny Dex: a deep blue-to-purple night sky with fixed scattered stars.
void buildShinyBackground() {
    shinyBg = allocScreen();
    if (!shinyBg) return;
    const Rgb a = {14, 14, 48}, b = {60, 20, 80};
    for (int y = 0; y < SCREEN_H; y++) {
        for (int x = 0; x < SCREEN_W; x++) {
            float t = (x / (float)(SCREEN_W - 1)) * 0.5f + (y / (float)(SCREEN_H - 1)) * 0.5f;
            shinyBg[y * SCREEN_W + x] = rgb565(mixRgb(a, b, t));
        }
    }
    uint32_t seed = 7;   // fixed: the same sky every time
    auto rnd = [&seed]() {
        seed = seed * 1664525u + 1013904223u;
        return seed >> 8;
    };
    const uint16_t white = TFT_WHITE, gold = tft.color565(255, 215, 120);
    const uint16_t dim = tft.color565(140, 140, 190), glow = tft.color565(180, 180, 220);
    for (int i = 0; i < 55; i++) {
        int x = rnd() % SCREEN_W, y = rnd() % SCREEN_H;
        int brightness = rnd() % 100;
        uint16_t c = brightness > 75 ? white : (brightness > 45 ? gold : dim);
        shinyBg[y * SCREEN_W + x] = c;
        if (brightness > 90) {   // a few bigger stars get a little cross
            if (x > 0)            shinyBg[y * SCREEN_W + x - 1] = glow;
            if (x < SCREEN_W - 1) shinyBg[y * SCREEN_W + x + 1] = glow;
            if (y > 0)            shinyBg[(y - 1) * SCREEN_W + x] = glow;
            if (y < SCREEN_H - 1) shinyBg[(y + 1) * SCREEN_W + x] = glow;
        }
    }
}

// ---- Drawing: shared pieces -------------------------------------------------
void showMessage(const char *line1, const char *line2 = nullptr) {
    tft.fillScreen(BG);
    tft.setTextColor(TFT_WHITE, BG);
    tft.setTextDatum(MC_DATUM);
    tft.drawString(line1, SCREEN_W / 2, line2 ? 30 : 40, 2);
    if (line2) tft.drawString(line2, SCREEN_W / 2, 52, 1);
}

// The full-screen background for the current screen, or nullptr for plain black.
// The details page uses the background of the page it was opened from.
Screen backgroundOwner() {
    return screen == Screen::Details ? detailsFrom : screen;
}

const uint16_t *currentBackground() {
    switch (backgroundOwner()) {
        case Screen::Quiz:     return quizBg;
        case Screen::Dex:      return dexBg;
        case Screen::Day:      return dayBg;
        case Screen::ShinyDex: return shinyBg;
        default:               return nullptr;
    }
}

// Paints the background (or black) over the whole screen.
void drawBackground() {
    const uint16_t *bg = currentBackground();
    if (bg) tft.pushImage(0, 0, SCREEN_W, SCREEN_H, (uint16_t *)bg);
    else    tft.fillScreen(BG);
}

// Height of the sprite area on the current screen (details page leaves room
// for the ticker underneath).
int spriteAreaHeight() {
    return screen == Screen::Details ? TICKER_Y : SCREEN_H;
}

bool shinyOnScreen() {
    if (!entryShiny) return false;
    switch (screen) {
        case Screen::Quiz:     return quizRevealed;
        case Screen::Day:
        case Screen::ShinyDex:
        case Screen::Details:  return true;
        default:               return false;
    }
}

// Little four-point stars that pop in and out around a shiny sprite.
void drawSparkles(int areaH, int left, int top, int w, int h) {
    static const float SPOTS[4][2] = {{0.15f, 0.20f}, {0.85f, 0.30f}, {0.75f, 0.85f}, {0.20f, 0.70f}};
    constexpr uint32_t CYCLE_MS = 2400, STAR_MS = 600;
    uint32_t t = millis() % CYCLE_MS;

    for (int s = 0; s < 4; s++) {
        uint32_t start = s * (CYCLE_MS / 4);
        if (t < start || t >= start + STAR_MS) continue;
        float phase = (float)(t - start) / STAR_MS;          // 0 -> 1
        int arm = 1 + (int)(3 * sinf(phase * PI));           // grows then shrinks
        int cx = left + (int)(SPOTS[s][0] * w);
        int cy = top + (int)(SPOTS[s][1] * h);
        for (int d = -arm; d <= arm; d++) {
            uint16_t c = (d == 0) ? TFT_WHITE : (abs(d) == arm ? TFT_WHITE : GOLD);
            int px[2] = {cx + d, cx};
            int py[2] = {cy, cy + d};
            for (int k = 0; k < 2; k++) {
                if (px[k] >= 0 && px[k] < SPRITE_W && py[k] >= 0 && py[k] < areaH) {
                    spriteBuffer[py[k] * SPRITE_W + px[k]] = c;
                }
            }
        }
    }
}

// Draws the current sprite frame centred in the left-hand area. Composed in
// RAM first so transparent pixels don't leave bits of the previous frame.
void drawSpriteArea() {
    const int areaH = spriteAreaHeight();
    const bool quiz = (screen == Screen::Quiz);
    const bool silhouette = quiz && !quizRevealed;
    const uint16_t *bgImage = currentBackground();
    if (bgImage) {
        for (int y = 0; y < areaH; y++) {
            memcpy(spriteBuffer + y * SPRITE_W, bgImage + y * SCREEN_W, SPRITE_W * sizeof(uint16_t));
        }
    } else {
        const uint16_t bg = quiz ? QUIZ_FALLBACK_BG : BG;
        for (int i = 0; i < SPRITE_W * areaH; i++) spriteBuffer[i] = bg;
    }

    // National Dex / Random: the grid scrolls diagonally (down and to the right)
    if (bgImage && backgroundOwner() == Screen::Dex) {
        const int yMax = std::min(DEX_SCREEN_MAX, areaH - 1);
        for (int y = DEX_SCREEN_MIN; y <= yMax; y++) {
            bool rowLine = ((y - dexGridOffset + DEX_GRID * 100) % DEX_GRID) == 0;
            uint16_t *row = spriteBuffer + y * SPRITE_W;
            for (int x = DEX_SCREEN_MIN; x <= DEX_SCREEN_MAX; x++) {
                bool colLine = ((x - dexGridOffset + DEX_GRID * 100) % DEX_GRID) == 0;
                row[x] = (rowLine || colLine) ? dexGridColour : dexScreenColour;
            }
        }
    }

    if (sprite.data) {
        const uint16_t *src = sprite.pixels(spriteFrame);
        const int ox = (SPRITE_W - (int)sprite.width) / 2;
        const int oy = (areaH - (int)sprite.height) / 2;
        for (int sy = 0; sy < sprite.height; sy++) {
            int dy = oy + sy;
            if (dy < 0 || dy >= areaH) continue;
            const uint16_t *row = src + sy * sprite.width;
            for (int sx = 0; sx < sprite.width; sx++) {
                int dx = ox + sx;
                if (dx < 0 || dx >= SPRITE_W) continue;
                uint16_t px = row[sx];
                if (px == TRANSPARENT) continue;
                spriteBuffer[dy * SPRITE_W + dx] = silhouette ? TFT_BLACK : px;
            }
        }
        if (shinyOnScreen()) drawSparkles(areaH, ox, oy, sprite.width, sprite.height);
    }
    tft.pushImage(0, 0, SPRITE_W, areaH, spriteBuffer);
}

void drawName(const char *name, int y) {
    int font = tft.textWidth(name, 2) <= PANEL_W ? 2 : 1;
    panelText(name, PANEL_X, font == 2 ? y : y + 4, font, TFT_WHITE, TL_DATUM);
}

// Dex number: dark grey on black, a lighter shade on picture backgrounds.
void drawNumber(int id, int x = PANEL_X, uint16_t colour = 0) {
    char number[8];
    snprintf(number, sizeof(number), "#%03d", id);
    if (colour == 0) colour = currentBackground() ? TFT_LIGHTGREY : TFT_DARKGREY;
    panelText(number, x, 4, 1, colour, TL_DATUM);
}

// "SHINY" label in gold, used next to the dex number.
void drawShinyTag(int x, int y) {
    panelText("SHINY", x, y, 1, GOLD, TL_DATUM);
}

void drawTypeBadge(int index, int y) {
    char path[48];
    snprintf(path, sizeof(path), "/pokedex/types/badge/%d.bin", entry.typeIds[index]);
    Image badge;
    if (loadImage(path, badge)) {
        tft.pushImage(PANEL_X, y, badge.width, badge.height, badge.pixels(0), TRANSPARENT);
        badge.release();
    } else {
        tft.setTextDatum(TL_DATUM);
        tft.setTextColor(TFT_LIGHTGREY, BG);
        tft.drawString(entry.types[index], PANEL_X, y + 5, 1);
    }
}

void drawHint(const char *text) {
    panelText(text, SCREEN_W / 2, SCREEN_H - 1, 1,
              currentBackground() ? TFT_LIGHTGREY : TFT_DARKGREY, BC_DATUM);
}

// Text drawn straight onto a picture: transparent background, 1 px shadow.
void drawShadowText(const char *text, int x, int y, int font, uint16_t colour = TFT_WHITE,
                    uint8_t datum = TL_DATUM) {
    tft.setTextDatum(datum);
    tft.setTextColor(TFT_BLACK);   // one colour = no background box
    tft.drawString(text, x + 1, y + 1, font);
    tft.setTextColor(colour);
    tft.drawString(text, x, y, font);
}

// Text for any screen: shadowed if the screen has a picture background,
// otherwise plain on black.
void panelText(const char *text, int x, int y, int font, uint16_t colour, uint8_t datum = TL_DATUM) {
    if (currentBackground()) {
        drawShadowText(text, x, y, font, colour, datum);
    } else {
        tft.setTextDatum(datum);
        tft.setTextColor(colour, BG);
        tft.drawString(text, x, y, font);
    }
}

// Full-screen moment when a new shiny is found.
void celebrateShiny() {
    tft.fillScreen(BG);
    tft.setTextDatum(MC_DATUM);
    tft.setTextColor(GOLD, BG);
    tft.drawString("A shiny appeared!", SCREEN_W / 2, 32, 2);
    tft.setTextColor(TFT_LIGHTGREY, BG);
    tft.drawString("Added to your Shiny Dex", SCREEN_W / 2, 52, 1);
    for (int i = 0; i < 6; i++) {   // flash the LED gold
        setLed(255, 215, 80);
        delay(180);
        setLed(0, 0, 0);
        delay(120);
    }
}

// ---- Drawing: menu --------------------------------------------------------------
// ---- Menu background ------------------------------------------------------------
// Dark "home" screen: soft diagonal stripes that drift slowly, plus a glow
// behind the icon tinted in the current item's colour. The whole menu is drawn
// into an off-screen canvas and sent to the display in one go, so the moving
// stripes never flicker.
TFT_eSprite menuCanvas(&tft);
constexpr int      MENU_GLOW_X = 26, MENU_GLOW_Y = 28, MENU_GLOW_R = 30;
constexpr int      MENU_STRIPE_PERIOD = 20;          // in (x + y) pixels
constexpr uint32_t MENU_STRIPE_STEP_MS = 100;        // drift speed: 1 px per step
int      menuStripeOffset = 0;
uint32_t menuStripeMovedAt = 0;
uint8_t  menuGlow[SCREEN_W * SCREEN_H];              // 0-255 glow strength, worked out once

void buildMenuGlow() {
    for (int y = 0; y < SCREEN_H; y++) {
        for (int x = 0; x < SCREEN_W; x++) {
            float r = sqrtf((x - MENU_GLOW_X) * (x - MENU_GLOW_X) + (y - MENU_GLOW_Y) * (y - MENU_GLOW_Y));
            float g = 1.0f - r / MENU_GLOW_R;
            menuGlow[y * SCREEN_W + x] = g > 0 ? (uint8_t)(g * 255) : 0;
        }
    }
}

void renderMenuBackground(uint8_t ar, uint8_t ag, uint8_t ab) {
    // The canvas stores pixels byte-swapped (that's how TFT_eSprite keeps them)
    uint16_t *px = (uint16_t *)menuCanvas.getPointer();
    const int glowR = ar * 45 / 100, glowG = ag * 45 / 100, glowB = ab * 45 / 100;
    for (int y = 0; y < SCREEN_H; y++) {
        // Base: very dark blue-grey, a touch lighter towards the bottom
        int baseR = 12 + 10 * y / (SCREEN_H - 1);
        int baseG = 12 + 10 * y / (SCREEN_H - 1);
        int baseB = 18 + 16 * y / (SCREEN_H - 1);
        for (int x = 0; x < SCREEN_W; x++) {
            int r = baseR, g = baseG, b = baseB;
            // Stripes: every 4th band of 5 px, tinted 12 % towards the accent colour
            if (((x + y + menuStripeOffset) / 5) % 4 == 0) {
                r += (ar - r) * 12 / 100;
                g += (ag - g) * 12 / 100;
                b += (ab - b) * 12 / 100;
            }
            // Glow behind the icon
            int k = menuGlow[y * SCREEN_W + x];
            if (k) {
                r += (glowR - r) * k / 255;
                g += (glowG - g) * k / 255;
                b += (glowB - b) * k / 255;
            }
            uint16_t c = ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3);
            px[y * SCREEN_W + x] = (c >> 8) | (c << 8);
        }
    }
}

void drawFourPointStar(TFT_eSPI &g, int cx, int cy, int r, uint16_t c) {
    int w = std::max(2, r / 4);
    g.fillTriangle(cx, cy - r, cx - w, cy, cx + w, cy, c);
    g.fillTriangle(cx, cy + r, cx - w, cy, cx + w, cy, c);
    g.fillTriangle(cx - r, cy, cx, cy - w, cx, cy + w, c);
    g.fillTriangle(cx + r, cy, cx, cy - w, cx, cy + w, c);
}

void drawMenuIcon(TFT_eSPI &tft, const MenuItem &item, int x, int y) {
    // 40 x 40 box at (x, y). Simple shapes only. (The parameter is named tft
    // on purpose: it's the canvas or the screen, and the code reads the same.)
    uint16_t c = tft.color565(item.r, item.g, item.b);
    switch (item.id) {
        case MenuId::NationalDex:   // a book
            tft.fillRoundRect(x + 6, y + 4, 28, 32, 3, c);
            tft.fillRect(x + 6, y + 4, 5, 32, TFT_BLACK);
            tft.drawFastVLine(x + 8, y + 4, 32, c);
            tft.drawFastHLine(x + 15, y + 12, 14, TFT_WHITE);
            tft.drawFastHLine(x + 15, y + 17, 14, TFT_WHITE);
            tft.drawFastHLine(x + 15, y + 22, 10, TFT_WHITE);
            break;
        case MenuId::Random: {      // a die showing five
            tft.fillRoundRect(x + 4, y + 4, 32, 32, 6, c);
            const int d[5][2] = {{12, 12}, {28, 12}, {20, 20}, {12, 28}, {28, 28}};
            for (auto &p : d) tft.fillCircle(x + p[0], y + p[1], 3, TFT_WHITE);
            break;
        }
        case MenuId::Quiz:          // a question mark in a circle
            tft.fillCircle(x + 20, y + 20, 17, c);
            tft.setTextDatum(MC_DATUM);
            tft.setTextColor(TFT_BLACK);
            tft.drawString("?", x + 20, y + 21, 4);
            break;
        case MenuId::OfTheDay:      // a sun
            tft.fillCircle(x + 20, y + 20, 9, c);
            for (int a = 0; a < 8; a++) {
                float rad = a * PI / 4;
                tft.drawLine(x + 20 + cos(rad) * 12, y + 20 + sin(rad) * 12,
                             x + 20 + cos(rad) * 17, y + 20 + sin(rad) * 17, c);
            }
            break;
        case MenuId::ShinyDex:      // sparkles
            drawFourPointStar(tft, x + 18, y + 22, 15, c);
            drawFourPointStar(tft, x + 32, y + 8, 6, TFT_WHITE);
            break;
        case MenuId::Settings:      // a cog
            for (int a = 0; a < 8; a++) {
                float rad = a * PI / 4;
                tft.fillCircle(x + 20 + cos(rad) * 13, y + 20 + sin(rad) * 13, 4, c);
            }
            tft.fillCircle(x + 20, y + 20, 13, c);
            tft.fillCircle(x + 20, y + 20, 5, TFT_BLACK);
            break;
    }
}

// Shadowed text onto any target (screen or canvas).
void shadowTextOn(TFT_eSPI &g, const char *text, int x, int y, int font, uint16_t colour, uint8_t datum) {
    g.setTextDatum(datum);
    g.setTextColor(TFT_BLACK);
    g.drawString(text, x + 1, y + 1, font);
    g.setTextColor(colour);
    g.drawString(text, x, y, font);
}

void drawMenu() {
    const MenuItem &item = MENU[menuIndex];
    const bool useCanvas = menuCanvas.created();
    TFT_eSPI &g = useCanvas ? (TFT_eSPI &)menuCanvas : tft;

    if (useCanvas) renderMenuBackground(item.r, item.g, item.b);
    else           tft.fillScreen(BG);

    drawMenuIcon(g, item, 6, 8);

    if (item.line2) {
        shadowTextOn(g, item.line1, 52, 8, 2, TFT_WHITE, TL_DATUM);
        shadowTextOn(g, item.line2, 52, 24, 2, TFT_WHITE, TL_DATUM);
    } else {
        shadowTextOn(g, item.line1, 52, 16, 2, TFT_WHITE, TL_DATUM);
    }

    // A little status line under some items
    char status[24] = "";
    if (item.id == MenuId::ShinyDex) {
        snprintf(status, sizeof(status), "%d found", shinyCount);
    } else if (item.id == MenuId::OfTheDay && !wifiConfigured()) {
        copyText(status, sizeof(status), "needs Wi-Fi set up");
    }
    if (status[0]) shadowTextOn(g, status, 52, 42, 1, TFT_LIGHTGREY, TL_DATUM);

    // Position dots
    for (int i = 0; i < MENU_COUNT; i++) {
        int cx = 56 + i * 10;
        if (i == menuIndex) g.fillCircle(cx, 56, 3, TFT_WHITE);
        else                g.drawCircle(cx, 56, 3, TFT_LIGHTGREY);
    }

    shadowTextOn(g, "press: next    hold: open", SCREEN_W / 2, SCREEN_H - 1, 1, TFT_LIGHTGREY, BC_DATUM);
    drawClockIcon(g, !useCanvas);

    if (useCanvas) menuCanvas.pushSprite(0, 0);
    setLed(item.r, item.g, item.b);
    entryShiny = false;
}

// ---- Drawing: Pokémon screens ------------------------------------------------------
void drawDex() {
    drawBackground();
    drawNumber(entry.id, PANEL_X, numberColourFor(Screen::Dex));
    drawName(entry.name, 14);
    for (int i = 0; i < entry.typeCount; i++) drawTypeBadge(i, 38 + i * 21);
    setLedForType(entry.types[0]);
    drawSpriteArea();
}

// What sits behind the ticker and genus strips on the details page: the
// page's background (the ticker's darkened so the text stays readable).
uint16_t tickerBack[SCREEN_W * TICKER_H];
uint16_t genusBack[PANEL_W * GENUS_H];

uint16_t darken565(uint16_t c, int keepPercent) {
    int r = ((c >> 11) & 0x1F) * keepPercent / 100;
    int g = ((c >> 5) & 0x3F) * keepPercent / 100;
    int b = (c & 0x1F) * keepPercent / 100;
    return (r << 11) | (g << 5) | b;
}

void captureStripBackgrounds() {
    const uint16_t *bg = currentBackground();
    for (int y = 0; y < TICKER_H; y++)
        for (int x = 0; x < SCREEN_W; x++)
            tickerBack[y * SCREEN_W + x] = bg ? darken565(bg[(TICKER_Y + y) * SCREEN_W + x], 35) : BG;
    for (int y = 0; y < GENUS_H; y++)
        for (int x = 0; x < PANEL_W; x++)
            genusBack[y * PANEL_W + x] = bg ? bg[(GENUS_Y + y) * SCREEN_W + PANEL_X + x] : BG;
}

// Copies a strip background into a sprite pixel by pixel (drawPixel takes
// normal colour values, so there's no byte-order guesswork).
void paintStrip(TFT_eSprite &strip, const uint16_t *back, int w, int h) {
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            strip.drawPixel(x, y, back[y * w + x]);
}

void resetTicker() {
    tickerX = SCREEN_W;
    tickerTextW = tft.textWidth(entry.flavor, 1);
    tickerMovedAt = millis();
}

void drawTicker() {
    paintStrip(ticker, tickerBack, SCREEN_W, TICKER_H);
    ticker.setTextDatum(TL_DATUM);
    if (currentBackground()) {
        ticker.setTextColor(TFT_BLACK);
        ticker.drawString(entry.flavor, tickerX + 1, 4, 1);
        ticker.setTextColor(TFT_WHITE);
    } else {
        ticker.setTextColor(TFT_LIGHTGREY);
    }
    ticker.drawString(entry.flavor, tickerX, 3, 1);
    ticker.pushSprite(0, TICKER_Y);
}

void resetGenus() {
    int w = tft.textWidth(entry.genus, 1);
    genusMaxOffset = w > PANEL_W ? w - PANEL_W : 0;
    genusOffset = 0;
    genusDir = 1;
    genusNextMoveAt = millis() + GENUS_PAUSE_MS;
}

void drawGenus() {
    paintStrip(genusStrip, genusBack, PANEL_W, GENUS_H);
    genusStrip.setTextDatum(TL_DATUM);
    if (currentBackground()) {
        genusStrip.setTextColor(TFT_BLACK);
        genusStrip.drawString(entry.genus, -genusOffset + 1, 1, 1);
    }
    genusStrip.setTextColor(TFT_LIGHTGREY);
    genusStrip.drawString(entry.genus, -genusOffset, 0, 1);
    genusStrip.pushSprite(PANEL_X, GENUS_Y);
}

void updateGenus(uint32_t now) {
    if (genusMaxOffset == 0 || now < genusNextMoveAt) return;
    genusOffset += genusDir;
    if (genusOffset >= genusMaxOffset || genusOffset <= 0) {
        genusOffset = std::max(0, std::min(genusOffset, genusMaxOffset));
        genusDir = -genusDir;
        genusNextMoveAt = now + GENUS_PAUSE_MS;   // rest at each end
    } else {
        genusNextMoveAt = now + GENUS_STEP_MS;
    }
    drawGenus();
}

// Dex number colour that suits each page's background.
uint16_t numberColourFor(Screen owner) {
    switch (owner) {
        case Screen::Dex:      return tft.color565(255, 220, 220);
        case Screen::ShinyDex: return GOLD;
        case Screen::Day:      return TFT_WHITE;
        default:               return 0;   // drawNumber's default
    }
}

// The details page sits on the same background as the page it came from.
void drawDetails() {
    drawBackground();
    captureStripBackgrounds();
    drawNumber(entry.id, PANEL_X, numberColourFor(backgroundOwner()));
    if (entryShiny) drawShinyTag(PANEL_X + 34, 4);
    drawName(entry.name, 12);
    resetGenus();
    drawGenus();

    char line[24];
    snprintf(line, sizeof(line), "%d.%d m", entry.heightDm / 10, entry.heightDm % 10);
    panelText(line, PANEL_X, 43, 1, TFT_WHITE, TL_DATUM);
    snprintf(line, sizeof(line), "%d.%d kg", entry.weightHg / 10, entry.weightHg % 10);
    panelText(line, PANEL_X, 53, 1, TFT_WHITE, TL_DATUM);

    setLedForType(entry.types[0]);
    drawSpriteArea();
    resetTicker();
    drawTicker();
}

void drawQuiz() {
    drawBackground();

    if (quizRevealed) {
        char number[8];
        snprintf(number, sizeof(number), "#%03d", entry.id);
        drawShadowText(number, PANEL_X, 4, 1);
        if (entryShiny) drawShadowText("SHINY", PANEL_X + 34, 4, 1, GOLD);
        int font = tft.textWidth(entry.name, 2) <= PANEL_W ? 2 : 1;
        drawShadowText(entry.name, PANEL_X, font == 2 ? 14 : 18, font);
        for (int i = 0; i < entry.typeCount; i++) drawTypeBadge(i, 38 + i * 21);
        setLedForType(entry.types[0]);
    } else {
        drawShadowText("Who's that", PANEL_X, 12, 2);
        drawShadowText("Pokemon?", PANEL_X, 30, 2);
        drawShadowText("press: reveal", PANEL_X, 66, 1);
        setLed(0, 0, 0);   // no type-colour clues
    }
    drawSpriteArea();
}

void drawDay() {
    drawBackground();
    if (entryShiny) panelText("SHINY", PANEL_X, 4, 1, GOLD, TL_DATUM);
    else            panelText("TODAY", PANEL_X, 4, 1, TFT_WHITE, TL_DATUM);
    drawNumber(entry.id, PANEL_X + 36, TFT_WHITE);
    drawName(entry.name, 14);
    for (int i = 0; i < entry.typeCount; i++) drawTypeBadge(i, 38 + i * 21);
    setLedForType(entry.types[0]);
    drawSpriteArea();
}

void drawShinyDex() {
    drawBackground();
    if (shinyCount == 0) {
        panelText("No shinies yet", SCREEN_W / 2, 22, 2, TFT_WHITE, MC_DATUM);
        panelText("Pokemon of the Day and", SCREEN_W / 2, 42, 1, TFT_LIGHTGREY, MC_DATUM);
        panelText("Who's That? can be shiny", SCREEN_W / 2, 52, 1, TFT_LIGHTGREY, MC_DATUM);
        drawHint("hold: home");
        setLed(0, 0, 0);
        return;
    }

    const ShinyRecord &rec = shinies[shinyIndex];
    drawNumber(entry.id, PANEL_X, GOLD);
    char counter[12];
    snprintf(counter, sizeof(counter), "%d/%d", shinyIndex + 1, shinyCount);
    panelText(counter, SCREEN_W - 2, 4, 1, GOLD, TR_DATUM);

    drawName(entry.name, 14);

    char line[24];
    panelText(rec.source == SOURCE_DAY ? "Found (daily)" : "Found (quiz)", PANEL_X, 34, 1, TFT_LIGHTGREY, TL_DATUM);
    formatDate(rec.firstDate, line, sizeof(line));
    panelText(line, PANEL_X, 44, 1, TFT_WHITE, TL_DATUM);
    if (rec.times > 1) {
        snprintf(line, sizeof(line), "seen %d times", rec.times);
        panelText(line, PANEL_X, 55, 1, TFT_LIGHTGREY, TL_DATUM);
    }

    setLedForType(entry.types[0]);
    drawSpriteArea();
}

// One settings row: "> Label ........ value". The selected row is bright with
// a gold marker; a value you've changed but not saved yet shows in gold.
void drawSettingsRow(int y, bool selected, const char *label, const char *value, bool changed) {
    tft.setTextDatum(TL_DATUM);
    if (selected) {
        tft.setTextColor(GOLD, BG);
        tft.drawString(">", 2, y, 1);
    }
    tft.setTextColor(selected ? TFT_WHITE : TFT_LIGHTGREY, BG);
    tft.drawString(label, 10, y, 1);
    tft.setTextDatum(TR_DATUM);
    tft.setTextColor(changed ? GOLD : (selected ? TFT_WHITE : TFT_LIGHTGREY), BG);
    tft.drawString(value, SCREEN_W - 4, y, 1);
}

void drawSettings() {
    tft.fillScreen(BG);
    tft.setTextDatum(TL_DATUM);
    tft.setTextColor(TFT_WHITE, BG);
    tft.drawString("Settings", 4, 1, 2);
    tft.setTextDatum(TR_DATUM);
    tft.setTextColor(TFT_DARKGREY, BG);
    tft.drawString("hold: save", SCREEN_W - 4, 5, 1);

    // Shiny odds
    char value[16];
    snprintf(value, sizeof(value), "1 in %u", (unsigned)ODDS[settingsOddsIndex].oneIn);
    drawSettingsRow(21, settingsRow == 0, "Shiny odds", value, settingsOddsIndex != oddsIndex);
    tft.setTextDatum(TL_DATUM);
    tft.setTextColor(TFT_DARKGREY, BG);
    tft.drawString(ODDS[settingsOddsIndex].note, 10, 31, 1);

    // LED
    drawSettingsRow(43, settingsRow == 1, "LED", settingsLedOn ? "On" : "Off", settingsLedOn != ledOn);
    tft.setTextDatum(TL_DATUM);
    tft.setTextColor(TFT_DARKGREY, BG);
    tft.drawString(settingsLedOn ? "shows the type colour" : "always off", 10, 53, 1);

    // Status (update notice takes priority; the menu icon shows the clock too)
    tft.setTextDatum(TL_DATUM);
    if (updateAvailable) {
        char line[32];
        snprintf(line, sizeof(line), "Update: %d new Pokemon", latestSpeciesCount - packSpeciesCount);
        tft.setTextColor(GOLD, BG);
        tft.drawString(line, 4, 63, 1);
    } else {
        tft.setTextColor(clockStatusColour(), BG);
        tft.drawString(clockStatusText(), 4, 63, 1);
    }

    drawHint("press: change   2x: next");
    setLed(120, 160, 200);   // previews the LED setting
}

void redrawScreen() {
    switch (screen) {
        case Screen::Menu:     drawMenu();     break;
        case Screen::Dex:      drawDex();      break;
        case Screen::Details:  drawDetails();  break;
        case Screen::Quiz:     drawQuiz();     break;
        case Screen::Day:      drawDay();      break;
        case Screen::ShinyDex: drawShinyDex(); break;
        case Screen::Settings: drawSettings(); break;
    }
}

// ---- Navigation ----------------------------------------------------------------
void saveDexPosition() {
    if (!dexDirty) return;
    prefs.putUShort("dexLast", (uint16_t)dexLastId);
    dexDirty = false;
}

void showPokemon(int id, bool shiny = false) {
    if (!loadEntry(id, shiny)) {
        char path[32];
        snprintf(path, sizeof(path), "#%04d", id);
        showMessage("Missing entry", path);
        return;
    }
    // Browsing the National Dex? Remember where we are.
    bool inNationalDex = dexMode == DexMode::National &&
                         (screen == Screen::Dex || (screen == Screen::Details && detailsFrom == Screen::Dex));
    if (inNationalDex && id != dexLastId) {
        dexLastId = id;
        dexDirty = true;
        dexChangedAt = millis();
    }
    redrawScreen();
}

void goNationalStep(int delta) {
    int id = entry.id + delta;
    if (id > pokemonCount) id = 1;
    if (id < 1) id = pokemonCount;
    showPokemon(id);
}

void rollRandom() {
    if (entry.id > 0) {
        if (historyLen == HISTORY_SIZE) {   // drop the oldest
            memmove(historyIds, historyIds + 1, sizeof(int) * (HISTORY_SIZE - 1));
            historyLen--;
        }
        historyIds[historyLen++] = entry.id;
    }
    showPokemon(randomId(entry.id));
}

void randomBack() {
    if (historyLen == 0) return;
    showPokemon(historyIds[--historyLen]);
}

void newQuiz() {
    quizRevealed = false;
    quizShiny = rollShiny();   // the silhouette looks the same either way
    showPokemon(randomId(entry.id), quizShiny);
}

void revealQuiz() {
    quizRevealed = true;
    if (quizShiny) {
        uint32_t date = timeValid() ? todaysKey() : 0;
        if (recordShiny(entry.id, SOURCE_QUIZ, date)) celebrateShiny();
    }
    drawQuiz();
}

// Pokémon of the Day: the same Pokémon on every dongle (from the date);
// the shiny roll also uses this dongle's chip ID, so each dongle gets its own luck.
int pokemonOfTheDay(int key) {
    return (int)(mix32((uint32_t)key * 2654435761u) % (uint32_t)pokemonCount) + 1;
}

bool dayIsShiny(int key) {
    uint64_t chip = ESP.getEfuseMac();
    uint32_t salt = mix32((uint32_t)chip ^ (uint32_t)(chip >> 32));
    return mix32((uint32_t)key ^ salt ^ 0x9E3779B9u) % ODDS[oddsIndex].oneIn == 0;
}

void showDay() {
    int key = todaysKey();
    int id = pokemonOfTheDay(key);
    bool shiny = dayIsShiny(key);
    dayKeyShown = key;
    dayCheckedAt = millis();

    if (!loadEntry(id, shiny)) {
        showMessage("Missing entry");
        return;
    }
    if (shiny && recordShiny(id, SOURCE_DAY, key)) celebrateShiny();
    drawDay();
}

// Makes sure we know the date, connecting to Wi-Fi if needed. Returns false
// (after showing why) if we can't.
bool ensureDate() {
    if (timeValid()) return true;
    if (!wifiConfigured()) {
        showMessage("Wi-Fi not set up", "Add it in include/secrets.h");
        delay(2500);
        return false;
    }
    if (wifiState != WifiState::Connecting) startWifi();   // retry after a failure

    showMessage("Getting today's date", "Connecting to Wi-Fi...");
    while (wifiState == WifiState::Connecting) {
        serviceWifi();
        delay(100);
    }
    if (timeValid()) return true;

    showMessage("Couldn't get the date", "Check Wi-Fi, then try again");
    delay(2500);
    return false;
}

void openShinyDex() {
    screen = Screen::ShinyDex;
    shinyIndex = 0;
    if (shinyCount == 0) {
        entry = Entry();
        sprite.release();
        entryShiny = false;
        drawShinyDex();
    } else {
        showPokemon(shinies[shinyIndex].id, true);
    }
}

void stepShinyDex(int delta) {
    if (shinyCount == 0) return;
    shinyIndex = (shinyIndex + delta + shinyCount) % shinyCount;
    showPokemon(shinies[shinyIndex].id, true);
}

void openMenuItem() {
    const MenuItem &item = MENU[menuIndex];
    entry = Entry();
    entryShiny = false;
    historyLen = 0;
    switch (item.id) {
        case MenuId::NationalDex:
            dexMode = DexMode::National;
            screen = Screen::Dex;
            showPokemon(dexLastId);   // carry on where you left off
            break;
        case MenuId::Random:
            dexMode = DexMode::Random;
            screen = Screen::Dex;
            showPokemon(randomId(0));
            break;
        case MenuId::Quiz:
            screen = Screen::Quiz;
            newQuiz();
            break;
        case MenuId::OfTheDay:
            if (!ensureDate()) {
                drawMenu();
                return;
            }
            screen = Screen::Day;
            showDay();
            break;
        case MenuId::ShinyDex:
            openShinyDex();
            break;
        case MenuId::Settings:
            screen = Screen::Settings;
            settingsOddsIndex = oddsIndex;
            settingsLedOn = ledOn;
            settingsRow = 0;
            drawSettings();
            break;
    }
}

void goHome() {
    saveDexPosition();
    screen = Screen::Menu;
    sprite.release();
    entryShiny = false;
    drawMenu();
}

// ---- Button: press / double press ---------------------------------------------------
void onPress() {
    switch (screen) {
        case Screen::Menu:
            menuIndex = (menuIndex + 1) % MENU_COUNT;
            drawMenu();
            break;
        case Screen::Dex:
            if (dexMode == DexMode::National) goNationalStep(+1);
            else                              rollRandom();
            break;
        case Screen::Details:
            if (detailsFrom == Screen::Dex) {
                if (dexMode == DexMode::National) goNationalStep(+1);
                else                              rollRandom();
            } else if (detailsFrom == Screen::ShinyDex) {
                stepShinyDex(+1);
            } else if (detailsFrom == Screen::Day) {   // press flips back to today's Pokémon
                screen = Screen::Day;
                drawDay();
            }
            break;
        case Screen::Quiz:
            if (!quizRevealed) revealQuiz();
            else               newQuiz();
            break;
        case Screen::Day:                              // one Pokémon a day, so a press
            detailsFrom = Screen::Day;                 // flips to its details page
            screen = Screen::Details;
            drawDetails();
            break;
        case Screen::ShinyDex:
            stepShinyDex(+1);
            break;
        case Screen::Settings:   // press changes the selected setting
            if (settingsRow == 0) settingsOddsIndex = (settingsOddsIndex + 1) % ODDS_COUNT;
            else                  settingsLedOn = !settingsLedOn;
            drawSettings();
            break;
    }
}

void onDoublePress() {
    switch (screen) {
        case Screen::Menu:
            menuIndex = (menuIndex + MENU_COUNT - 1) % MENU_COUNT;
            drawMenu();
            break;
        case Screen::Dex:
            if (dexMode == DexMode::National) goNationalStep(-1);
            else                              randomBack();
            break;
        case Screen::Details:
            if (detailsFrom == Screen::Dex) {
                if (dexMode == DexMode::National) goNationalStep(-1);
                else                              randomBack();
            } else if (detailsFrom == Screen::ShinyDex) {
                stepShinyDex(-1);
            }
            break;
        case Screen::ShinyDex:
            stepShinyDex(-1);
            break;
        case Screen::Settings:   // double press moves to the next setting
            settingsRow = (settingsRow + 1) % SETTINGS_ROWS;
            drawSettings();
            break;
        case Screen::Quiz:
        case Screen::Day:
            break;
    }
}

// ---- Button: hold menu -------------------------------------------------------------
void addHoldOption(Action action, const char *label) {
    holdOptions[holdCount].action = action;
    copyText(holdOptions[holdCount].label, sizeof(holdOptions[holdCount].label), label);
    holdCount++;
}

void buildHoldOptions() {
    holdCount = 0;
    switch (screen) {
        case Screen::Menu:
            addHoldOption(Action::Open, "Open");
            break;
        case Screen::Dex:
            addHoldOption(Action::Details, "Details");
            if (dexMode == DexMode::National) {
                char label[20];
                snprintf(label, sizeof(label), "Jump to Gen %s", GEN_NAME[nextGenStart(entry.id)]);
                addHoldOption(Action::JumpGen, label);
                if (entry.id != 1) addHoldOption(Action::First, "Back to #001");
            }
            addHoldOption(Action::Home, "Home");
            break;
        case Screen::Details:
            addHoldOption(Action::Back, "Back");
            addHoldOption(Action::Home, "Home");
            break;
        case Screen::Quiz:
            if (quizRevealed) addHoldOption(Action::Details, "Details");
            addHoldOption(Action::Home, "Home");
            break;
        case Screen::Day:
            addHoldOption(Action::Details, "Details");
            addHoldOption(Action::Home, "Home");
            break;
        case Screen::ShinyDex:
            if (shinyCount > 0) addHoldOption(Action::Details, "Details");
            addHoldOption(Action::Home, "Home");
            break;
        case Screen::Settings:
            addHoldOption(Action::Save, "Save & exit");
            addHoldOption(Action::Exit, "Exit, don't save");
            break;
    }
    addHoldOption(Action::Cancel, "Cancel");
}

void drawHoldBand() {
    const HoldOption &opt = holdOptions[holdIndex];
    tft.fillRect(0, BAND_Y, SCREEN_W, BAND_H, BAND_BG);
    tft.setTextDatum(MC_DATUM);
    tft.setTextColor(opt.action == Action::Cancel ? TFT_DARKGREY : TFT_WHITE, BAND_BG);
    tft.drawString(opt.label, SCREEN_W / 2, BAND_Y + BAND_H / 2 + 1, 2);
    holdProgressPx = 0;
}

void onHoldStart() {
    holdActive = true;
    holdStartedAt = millis();
    buildHoldOptions();
    holdIndex = 0;
    drawHoldBand();
}

void onHolding() {
    if (!holdActive) return;
    uint32_t elapsed = millis() - holdStartedAt;
    int index = (int)((elapsed / HOLD_STEP_MS) % (uint32_t)holdCount);
    if (index != holdIndex) {
        holdIndex = index;
        drawHoldBand();
    }
    int px = (int)((elapsed % HOLD_STEP_MS) * SCREEN_W / HOLD_STEP_MS);
    if (px > holdProgressPx) {
        tft.fillRect(holdProgressPx, BAND_Y, px - holdProgressPx, 2, BAND_FILL);
        holdProgressPx = px;
    }
}

void onHoldRelease() {
    if (!holdActive) return;
    holdActive = false;
    Action action = holdOptions[holdIndex].action;

    switch (action) {
        case Action::Open:
            openMenuItem();
            break;
        case Action::Details:
            detailsFrom = screen;
            screen = Screen::Details;
            redrawScreen();
            break;
        case Action::JumpGen:
            showPokemon(GEN_START[nextGenStart(entry.id)]);
            break;
        case Action::First:
            showPokemon(1);
            break;
        case Action::Back:
            screen = detailsFrom;
            redrawScreen();
            break;
        case Action::Home:
            goHome();
            break;
        case Action::Save:
            oddsIndex = settingsOddsIndex;
            ledOn = settingsLedOn;
            saveSettings();
            showMessage("Saved");
            delay(700);
            goHome();
            break;
        case Action::Exit:
            goHome();
            break;
        case Action::Cancel:
            redrawScreen();
            break;
    }
}

// ---- Setup / loop ------------------------------------------------------------
bool openDataPack() {
    SD_MMC.setPins(PIN_SD_CLK, PIN_SD_CMD, PIN_SD_D0, PIN_SD_D1, PIN_SD_D2, PIN_SD_D3);
    if (!SD_MMC.begin()) {
        showMessage("No SD card", "Insert card and replug");
        setLed(40, 0, 0);
        return false;
    }

    fs::File file = SD_MMC.open("/pokedex/manifest.json");
    if (!file) {
        showMessage("No data pack", "Copy /pokedex to the SD card");
        setLed(40, 0, 0);
        return false;
    }
    JsonDocument manifest;
    DeserializationError err = deserializeJson(manifest, file);
    file.close();
    if (err) {
        showMessage("Bad manifest", "Rebuild the data pack");
        setLed(40, 0, 0);
        return false;
    }
    pokemonCount = manifest["count"] | 0;
    packSpeciesCount = manifest["species_count"] | 0;
    if (dexLastId < 1 || dexLastId > pokemonCount) dexLastId = 1;
    Serial.printf("Data pack: %d Pokemon (%d animated, %d shiny)\n", pokemonCount,
                  (int)(manifest["animated"] | 0), (int)(manifest["shiny"] | 0));
    if (pokemonCount <= 0) {
        showMessage("Empty data pack");
        setLed(40, 0, 0);
        return false;
    }
    return true;
}

void setup() {
    Serial.begin(115200);
    Serial.println("tdongle-pokedex");

    // Display
    // Backlight on PWM so it can dim. It's active-low: 0 = full brightness.
    ledcSetup(BACKLIGHT_CHANNEL, 5000, 8);
    ledcAttachPin(PIN_TFT_BACKLIGHT, BACKLIGHT_CHANNEL);
    ledcWrite(BACKLIGHT_CHANNEL, 255 - BACKLIGHT_FULL);
    tft.init();
    tft.setRotation(1);                     // landscape, USB plug on the right
    tft.setSwapBytes(true);                 // image data is little-endian RGB565
    tft.fillScreen(BG);
    ticker.createSprite(SCREEN_W, TICKER_H);
    genusStrip.createSprite(PANEL_W, GENUS_H);
    menuCanvas.createSprite(SCREEN_W, SCREEN_H);   // ends up in PSRAM
    buildMenuGlow();
    buildQuizBackground();
    buildDexBackground();
    buildDayBackground();
    buildShinyBackground();

    // LED
    pinMode(PIN_LED_DATA, OUTPUT);
    pinMode(PIN_LED_CLOCK, OUTPUT);
    digitalWrite(PIN_LED_CLOCK, LOW);
    setLed(0, 0, 0);

    // Button (active LOW, internal pull-up)
    button.setup(PIN_BUTTON, INPUT_PULLUP, true);
    button.setClickMs(CLICK_MS);
    button.setPressMs(PRESS_MS);
    button.attachClick(onPress);
    button.attachDoubleClick(onDoublePress);
    button.attachLongPressStart(onHoldStart);
    button.attachDuringLongPress(onHolding);
    button.attachLongPressStop(onHoldRelease);

    // Get the date in the background while the menu is up
    sntp_set_time_sync_notification_cb(onTimeSynced);
    startWifi();
    lastActivityAt = millis();

    prefs.begin("pokedex", false);
    loadSettings();

    if (openDataPack()) {
        loadShinyDex();
        drawMenu();
    }
}

// ---- Sleep ------------------------------------------------------------------
void setBacklight(uint8_t level) {
    ledcWrite(BACKLIGHT_CHANNEL, 255 - level);   // active-low
}

void enterSleep(SleepState state) {
    sleepState = state;
    if (state == SleepState::Dim) {
        setBacklight(BACKLIGHT_DIM);
        setLed(ledBaseR, ledBaseG, ledBaseB);   // same colour, lower brightness
        Serial.println("Sleep: dimmed");
    } else {
        setBacklight(0);
        setLed(0, 0, 0);
        saveDexPosition();
        Serial.println("Sleep: screen off");
    }
}

void wake() {
    sleepState = SleepState::Awake;
    setBacklight(BACKLIGHT_FULL);
    redrawScreen();   // also puts the LED back
    Serial.println("Sleep: awake");
}

// Returns true if the button should be ignored this time round (the press
// that wakes the screen does nothing else).
bool handleSleep(uint32_t now) {
    bool pressed = digitalRead(PIN_BUTTON) == LOW;
    if (pressed) lastActivityAt = now;

    if (swallowPress) {
        if (!pressed) {           // released: back to normal
            swallowPress = false;
            button.reset();
        }
        return true;
    }
    if (sleepState != SleepState::Awake) {
        if (pressed) {
            wake();
            swallowPress = true;
            return true;
        }
    } else if (!holdActive) {
        uint32_t idle = now - lastActivityAt;
        if (idle >= DIM_AFTER_MS) enterSleep(SleepState::Dim);
    }
    if (sleepState == SleepState::Dim && now - lastActivityAt >= OFF_AFTER_MS) enterSleep(SleepState::Off);
    return false;
}

void loop() {
    uint32_t loopStart = millis();
    if (!handleSleep(loopStart)) button.tick();
    serviceWifi();

    // Housekeeping that runs whatever's on screen
    if (loopStart - resyncCheckedAt >= 60000) {
        resyncCheckedAt = loopStart;
        maybeResync();
    }
    if (dexDirty && loopStart - dexChangedAt >= DEX_SAVE_DELAY_MS) saveDexPosition();

    if (sleepState == SleepState::Off) {
        delay(20);
        return;   // screen off: no drawing at all
    }

    if (holdActive || screen == Screen::Menu || screen == Screen::Settings) {
        if (!holdActive && screen == Screen::Menu) {
            // Drift the stripes (this redraws the clock icon too)
            uint32_t t = millis();
            if (t - menuStripeMovedAt >= MENU_STRIPE_STEP_MS && menuCanvas.created()) {
                menuStripeMovedAt = t;
                menuStripeOffset = (menuStripeOffset + MENU_STRIPE_PERIOD - 1) % MENU_STRIPE_PERIOD;
                drawMenu();
            } else if (clockStatusColour() != clockIconDrawn || updateAvailable != updateDotDrawn) {
                drawMenu();
            }
        } else if (!holdActive && (clockStatusColour() != clockIconDrawn || updateAvailable != updateDotDrawn)) {
            drawSettings();   // Settings shows the clock status too
            clockIconDrawn = clockStatusColour();
            updateDotDrawn = updateAvailable;
        }
        delay(2);
        return;   // nothing animates on these (or while the hold bar is up)
    }

    uint32_t now = millis();
    bool redrawSprite = false;

    // Animate the sprite
    if (sprite.frames > 1 && now - frameShownAt >= sprite.delayMs(spriteFrame)) {
        spriteFrame = (spriteFrame + 1) % sprite.frames;
        frameShownAt = now;
        redrawSprite = true;
    }

    // Shiny: keep the sparkles moving and twinkle the LED towards gold
    if (shinyOnScreen()) {
        if (now - sparkleDrawnAt >= 50) {
            sparkleDrawnAt = now;
            redrawSprite = true;
        }
        if (now - ledTwinkleAt >= 40) {
            ledTwinkleAt = now;
            float mix = (sinf((now % 1600) / 1600.0f * 2 * PI) + 1) / 2;   // 0..1
            setLed(ledBaseR + (255 - ledBaseR) * mix,
                   ledBaseG + (215 - ledBaseG) * mix,
                   ledBaseB + (80 - ledBaseB) * mix);
        }
    }

    // National Dex / Random (and their details page): scroll the grid
    if (backgroundOwner() == Screen::Dex && dexBg && now - dexGridMovedAt >= DEX_GRID_STEP_MS) {
        dexGridMovedAt = now;
        dexGridOffset = (dexGridOffset + 1) % DEX_GRID;
        redrawSprite = true;
    }

    if (redrawSprite) drawSpriteArea();

    // Scroll the details text
    if (screen == Screen::Details) {
        if (tickerTextW > 0 && now - tickerMovedAt >= 30) {
            tickerX--;
            if (tickerX < -tickerTextW) tickerX = SCREEN_W;
            drawTicker();
            tickerMovedAt = now;
        }
        updateGenus(now);
    }

    // Pokémon of the Day: move on at midnight if left on screen
    if (screen == Screen::Day && now - dayCheckedAt >= 30000) {
        dayCheckedAt = now;
        if (timeValid() && todaysKey() != dayKeyShown) showDay();
    }

    delay(2);
}
