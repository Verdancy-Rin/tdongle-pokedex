// tdongle-pokedex — Pokédex on a LilyGo T-Dongle-S3 Plus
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
#include <Preferences.h>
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

// ---- Time ------------------------------------------------------------------
constexpr const char *TZ_INFO        = "GMT0BST,M3.5.0/1,M10.5.0";   // UK time, so the day flips at local midnight
constexpr uint32_t    WIFI_TIMEOUT_MS = 30000;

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
    {90,   "about once a season"},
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

void apa102SendByte(uint8_t b) {
    for (int bit = 7; bit >= 0; bit--) {
        digitalWrite(PIN_LED_DATA, (b >> bit) & 1);
        digitalWrite(PIN_LED_CLOCK, HIGH);
        digitalWrite(PIN_LED_CLOCK, LOW);
    }
}

void setLed(uint8_t r, uint8_t g, uint8_t b) {
    for (int i = 0; i < 4; i++) apa102SendByte(0x00);   // start frame
    apa102SendByte(0xE0 | (LED_BRIGHTNESS & 0x1F));      // header + brightness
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

// Who's That Pokémon? starburst background (full screen, built at boot, PSRAM)
uint16_t *quizBg = nullptr;

// Pokémon of the Day
int      dayKeyShown = 0;
uint32_t dayCheckedAt = 0;

// Shiny Dex browsing
int shinyIndex = 0;

// Settings
int oddsIndex = ODDS_DEFAULT;     // saved value
int settingsOddsIndex = 0;        // value being edited

// Wi-Fi / clock
enum class WifiState { Off, Connecting, Done, Failed };
WifiState wifiState = WifiState::Off;
uint32_t  wifiStartedAt = 0;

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
enum class Action { Open, Details, JumpGen, Home, Back, Save, Exit, Cancel };

struct HoldOption {
    Action action;
    char   label[20];
};

HoldOption holdOptions[5];
int        holdCount = 0;
int        holdIndex = -1;
bool       holdActive = false;
uint32_t   holdStartedAt = 0;
int        holdProgressPx = 0;

// Forward declarations
void redrawScreen();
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

void startWifi() {
    if (!wifiConfigured()) return;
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

// Called from loop(): once the clock is set, Wi-Fi goes off again.
void serviceWifi() {
    if (wifiState != WifiState::Connecting) return;
    if (timeValid()) {
        stopWifi();
        wifiState = WifiState::Done;
        Serial.printf("Wi-Fi: got the date (%d), Wi-Fi off\n", todaysKey());
    } else if (millis() - wifiStartedAt > WIFI_TIMEOUT_MS) {
        stopWifi();
        wifiState = WifiState::Failed;
        Serial.println("Wi-Fi: timed out");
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

void drawClockIcon() {
    uint16_t c = clockStatusColour();
    const int x = SCREEN_W - 12, base = 10;
    tft.fillRect(x - 1, 0, 13, 12, BG);
    for (int i = 0; i < 3; i++) {
        int h = 3 + i * 3;
        tft.fillRect(x + i * 4, base - h, 3, h, c);
    }
    clockIconDrawn = c;
}

// ---- Settings + Shiny Dex storage ---------------------------------------------------
void loadSettings() {
    int saved = prefs.getUChar("odds", ODDS_DEFAULT);
    oddsIndex = (saved >= 0 && saved < ODDS_COUNT) ? saved : ODDS_DEFAULT;
}

void saveSettings() {
    prefs.putUChar("odds", (uint8_t)oddsIndex);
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

// ---- Drawing: shared pieces -------------------------------------------------
void showMessage(const char *line1, const char *line2 = nullptr) {
    tft.fillScreen(BG);
    tft.setTextColor(TFT_WHITE, BG);
    tft.setTextDatum(MC_DATUM);
    tft.drawString(line1, SCREEN_W / 2, line2 ? 30 : 40, 2);
    if (line2) tft.drawString(line2, SCREEN_W / 2, 52, 1);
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
    if (quiz && quizBg) {
        for (int y = 0; y < areaH; y++) {
            memcpy(spriteBuffer + y * SPRITE_W, quizBg + y * SCREEN_W, SPRITE_W * sizeof(uint16_t));
        }
    } else {
        const uint16_t bg = quiz ? QUIZ_FALLBACK_BG : BG;
        for (int i = 0; i < SPRITE_W * areaH; i++) spriteBuffer[i] = bg;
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
    tft.setTextDatum(TL_DATUM);
    tft.setTextColor(TFT_WHITE, BG);
    int font = tft.textWidth(name, 2) <= PANEL_W ? 2 : 1;
    tft.drawString(name, PANEL_X, font == 2 ? y : y + 4, font);
}

void drawNumber(int id, int x = PANEL_X) {
    char number[8];
    snprintf(number, sizeof(number), "#%03d", id);
    tft.setTextDatum(TL_DATUM);
    tft.setTextColor(TFT_DARKGREY, BG);
    tft.drawString(number, x, 4, 1);
}

// "SHINY" label in gold, used next to the dex number.
void drawShinyTag(int x, int y) {
    tft.setTextDatum(TL_DATUM);
    tft.setTextColor(GOLD, BG);
    tft.drawString("SHINY", x, y, 1);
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
    tft.setTextDatum(BC_DATUM);
    tft.setTextColor(TFT_DARKGREY, BG);
    tft.drawString(text, SCREEN_W / 2, SCREEN_H - 1, 1);
}

// Text drawn straight onto a picture: transparent background, 1 px shadow.
void drawShadowText(const char *text, int x, int y, int font, uint16_t colour = TFT_WHITE) {
    tft.setTextDatum(TL_DATUM);
    tft.setTextColor(TFT_BLACK);   // one colour = no background box
    tft.drawString(text, x + 1, y + 1, font);
    tft.setTextColor(colour);
    tft.drawString(text, x, y, font);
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
void drawFourPointStar(int cx, int cy, int r, uint16_t c) {
    int w = std::max(2, r / 4);
    tft.fillTriangle(cx, cy - r, cx - w, cy, cx + w, cy, c);
    tft.fillTriangle(cx, cy + r, cx - w, cy, cx + w, cy, c);
    tft.fillTriangle(cx - r, cy, cx, cy - w, cx, cy + w, c);
    tft.fillTriangle(cx + r, cy, cx, cy - w, cx, cy + w, c);
}

void drawMenuIcon(const MenuItem &item, int x, int y) {
    // 40 x 40 box at (x, y). Simple shapes only.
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
            tft.setTextColor(TFT_BLACK, c);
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
            drawFourPointStar(x + 18, y + 22, 15, c);
            drawFourPointStar(x + 32, y + 8, 6, TFT_WHITE);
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

void drawMenu() {
    const MenuItem &item = MENU[menuIndex];
    tft.fillScreen(BG);

    drawMenuIcon(item, 6, 8);

    tft.setTextDatum(TL_DATUM);
    tft.setTextColor(TFT_WHITE, BG);
    if (item.line2) {
        tft.drawString(item.line1, 52, 8, 2);
        tft.drawString(item.line2, 52, 24, 2);
    } else {
        tft.drawString(item.line1, 52, 16, 2);
    }

    // A little status line under some items
    char status[24] = "";
    if (item.id == MenuId::ShinyDex) {
        snprintf(status, sizeof(status), "%d found", shinyCount);
    } else if (item.id == MenuId::OfTheDay && !wifiConfigured()) {
        copyText(status, sizeof(status), "needs Wi-Fi set up");
    }
    if (status[0]) {
        tft.setTextColor(TFT_DARKGREY, BG);
        tft.drawString(status, 52, 42, 1);
    }

    // Position dots
    for (int i = 0; i < MENU_COUNT; i++) {
        int cx = 56 + i * 10;
        if (i == menuIndex) tft.fillCircle(cx, 56, 3, TFT_WHITE);
        else                tft.drawCircle(cx, 56, 3, TFT_DARKGREY);
    }

    drawHint("press: next    hold: open");
    drawClockIcon();
    setLed(item.r, item.g, item.b);
    entryShiny = false;
}

// ---- Drawing: Pokémon screens ------------------------------------------------------
void drawDex() {
    tft.fillScreen(BG);
    drawNumber(entry.id);
    drawName(entry.name, 14);
    for (int i = 0; i < entry.typeCount; i++) drawTypeBadge(i, 38 + i * 21);
    setLedForType(entry.types[0]);
    drawSpriteArea();
}

void resetTicker() {
    tickerX = SCREEN_W;
    tickerTextW = tft.textWidth(entry.flavor, 1);
    tickerMovedAt = millis();
}

void drawTicker() {
    ticker.fillSprite(BG);
    ticker.setTextColor(TFT_LIGHTGREY, BG);
    ticker.setTextDatum(TL_DATUM);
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
    genusStrip.fillSprite(BG);
    genusStrip.setTextColor(TFT_LIGHTGREY, BG);
    genusStrip.setTextDatum(TL_DATUM);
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

void drawDetails() {
    tft.fillScreen(BG);
    drawNumber(entry.id);
    if (entryShiny) drawShinyTag(PANEL_X + 34, 4);
    drawName(entry.name, 12);
    resetGenus();
    drawGenus();

    char line[24];
    tft.setTextDatum(TL_DATUM);
    tft.setTextColor(TFT_WHITE, BG);
    snprintf(line, sizeof(line), "%d.%d m", entry.heightDm / 10, entry.heightDm % 10);
    tft.drawString(line, PANEL_X, 43, 1);
    snprintf(line, sizeof(line), "%d.%d kg", entry.weightHg / 10, entry.weightHg % 10);
    tft.drawString(line, PANEL_X, 53, 1);

    setLedForType(entry.types[0]);
    drawSpriteArea();
    resetTicker();
    drawTicker();
}

void drawQuiz() {
    if (quizBg) tft.pushImage(0, 0, SCREEN_W, SCREEN_H, quizBg);
    else        tft.fillScreen(BG);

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
    tft.fillScreen(BG);
    tft.setTextDatum(TL_DATUM);
    if (entryShiny) {
        tft.setTextColor(GOLD, BG);
        tft.drawString("SHINY", PANEL_X, 4, 1);
    } else {
        tft.setTextColor(TFT_LIGHTGREY, BG);
        tft.drawString("TODAY", PANEL_X, 4, 1);
    }
    drawNumber(entry.id, PANEL_X + 36);
    drawName(entry.name, 14);
    for (int i = 0; i < entry.typeCount; i++) drawTypeBadge(i, 38 + i * 21);
    setLedForType(entry.types[0]);
    drawSpriteArea();
}

void drawShinyDex() {
    tft.fillScreen(BG);
    if (shinyCount == 0) {
        tft.setTextDatum(MC_DATUM);
        tft.setTextColor(TFT_WHITE, BG);
        tft.drawString("No shinies yet", SCREEN_W / 2, 22, 2);
        tft.setTextColor(TFT_LIGHTGREY, BG);
        tft.drawString("Pokemon of the Day and", SCREEN_W / 2, 42, 1);
        tft.drawString("Who's That? can be shiny", SCREEN_W / 2, 52, 1);
        drawHint("hold: home");
        setLed(0, 0, 0);
        return;
    }

    const ShinyRecord &rec = shinies[shinyIndex];
    drawNumber(entry.id);
    char counter[12];
    snprintf(counter, sizeof(counter), "%d/%d", shinyIndex + 1, shinyCount);
    tft.setTextDatum(TR_DATUM);
    tft.setTextColor(GOLD, BG);
    tft.drawString(counter, SCREEN_W - 2, 4, 1);

    drawName(entry.name, 14);

    char line[24];
    tft.setTextDatum(TL_DATUM);
    tft.setTextColor(TFT_DARKGREY, BG);
    tft.drawString(rec.source == SOURCE_DAY ? "Found (daily)" : "Found (quiz)", PANEL_X, 34, 1);
    formatDate(rec.firstDate, line, sizeof(line));
    tft.setTextColor(TFT_WHITE, BG);
    tft.drawString(line, PANEL_X, 44, 1);
    if (rec.times > 1) {
        snprintf(line, sizeof(line), "seen %d times", rec.times);
        tft.setTextColor(TFT_LIGHTGREY, BG);
        tft.drawString(line, PANEL_X, 55, 1);
    }

    setLedForType(entry.types[0]);
    drawSpriteArea();
}

void drawSettings() {
    tft.fillScreen(BG);
    tft.setTextDatum(TL_DATUM);
    tft.setTextColor(TFT_WHITE, BG);
    tft.drawString("Settings", 4, 2, 2);

    tft.setTextColor(TFT_LIGHTGREY, BG);
    tft.drawString("Shiny odds", 4, 22, 1);

    char value[16];
    snprintf(value, sizeof(value), "1 in %u", (unsigned)ODDS[settingsOddsIndex].oneIn);
    tft.setTextColor(settingsOddsIndex == oddsIndex ? TFT_WHITE : GOLD, BG);
    tft.drawString(value, 4, 32, 2);
    if (settingsOddsIndex == ODDS_DEFAULT) {
        tft.setTextColor(TFT_DARKGREY, BG);
        tft.drawString("(default)", 4 + tft.textWidth(value, 2) + 6, 37, 1);
    }

    tft.setTextColor(TFT_LIGHTGREY, BG);
    tft.drawString(ODDS[settingsOddsIndex].note, 4, 48, 1);

    tft.setTextColor(clockStatusColour(), BG);
    tft.drawString(clockStatusText(), 4, 60, 1);

    drawHint("press: change    hold: save");
    setLed(120, 160, 200);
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
void showPokemon(int id, bool shiny = false) {
    if (!loadEntry(id, shiny)) {
        char path[32];
        snprintf(path, sizeof(path), "#%04d", id);
        showMessage("Missing entry", path);
        return;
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
            showPokemon(1);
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
            drawSettings();
            break;
    }
}

void goHome() {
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
        case Screen::Settings:
            settingsOddsIndex = (settingsOddsIndex + 1) % ODDS_COUNT;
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
        case Screen::Settings:
            settingsOddsIndex = (settingsOddsIndex + ODDS_COUNT - 1) % ODDS_COUNT;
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
        case Action::Back:
            screen = detailsFrom;
            redrawScreen();
            break;
        case Action::Home:
            goHome();
            break;
        case Action::Save:
            oddsIndex = settingsOddsIndex;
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
    pinMode(PIN_TFT_BACKLIGHT, OUTPUT);
    digitalWrite(PIN_TFT_BACKLIGHT, LOW);   // backlight on
    tft.init();
    tft.setRotation(1);                     // landscape, USB plug on the right
    tft.setSwapBytes(true);                 // image data is little-endian RGB565
    tft.fillScreen(BG);
    ticker.createSprite(SCREEN_W, TICKER_H);
    genusStrip.createSprite(PANEL_W, GENUS_H);
    buildQuizBackground();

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
    startWifi();

    prefs.begin("pokedex", false);
    loadSettings();

    if (openDataPack()) {
        loadShinyDex();
        drawMenu();
    }
}

void loop() {
    button.tick();
    serviceWifi();

    if (holdActive || screen == Screen::Menu || screen == Screen::Settings) {
        // Keep the clock status up to date if it changes while we're looking
        if (!holdActive && clockStatusColour() != clockIconDrawn) {
            if (screen == Screen::Menu) drawClockIcon();
            else { drawSettings(); clockIconDrawn = clockStatusColour(); }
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
