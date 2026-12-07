// tdongle-pokedex — step 2: browse the Pokédex from the SD card
//
// Short press: next Pokémon
// Long press:  previous Pokémon
//
// Screen (160 x 80, landscape):
//   left 80x80  - animated sprite
//   right 80x80 - dex number, name, type badges
// LED: colour of the primary type.
//
// Reads the data pack built by tools/Build-DataPack.ps1 from /pokedex on the
// SD card. Image format (.bin, little-endian):
//   uint16 width, uint16 height, uint16 frame_count, uint16 reserved
//   per frame: uint16 delay_ms, then width*height RGB565 pixels
//   0xF81F = transparent

#include <Arduino.h>
#include <algorithm>
#include <TFT_eSPI.h>
#include <OneButton.h>
#include <SD_MMC.h>
#include <ArduinoJson.h>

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

// ---- Layout ----------------------------------------------------------------
constexpr int      SPRITE_BOX   = 80;       // left square for the sprite
constexpr int      PANEL_X      = 82;       // right-hand text panel
constexpr int      PANEL_W      = 160 - PANEL_X;
constexpr uint16_t BG           = TFT_BLACK;
constexpr uint16_t TRANSPARENT  = 0xF81F;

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
    for (const auto &t : TYPE_COLOURS) {
        if (typeName && strcmp(t.name, typeName) == 0) {
            setLed(t.r, t.g, t.b);
            return;
        }
    }
    setLed(0, 0, 0);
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

// ---- Hardware & state -------------------------------------------------------
TFT_eSPI tft;
OneButton button;   // pin is configured in setup()

uint16_t spriteBox[SPRITE_BOX * SPRITE_BOX];   // compose buffer for the sprite area

Image sprite;
uint16_t spriteFrame = 0;
uint32_t frameShownAt = 0;

int pokemonCount = 0;
int currentId = 1;

// ---- Drawing ---------------------------------------------------------------
void showMessage(const char *line1, const char *line2 = nullptr) {
    tft.fillScreen(BG);
    tft.setTextColor(TFT_WHITE, BG);
    tft.setTextDatum(MC_DATUM);
    tft.drawString(line1, tft.width() / 2, line2 ? 30 : 40, 2);
    if (line2) tft.drawString(line2, tft.width() / 2, 52, 1);
    setLed(40, 0, 0);
}

// Draws one sprite frame centred in the left square. Composed in RAM first so
// transparent pixels don't leave bits of the previous frame behind.
void drawSpriteFrame(uint16_t f) {
    for (auto &px : spriteBox) px = BG;

    if (sprite.data) {
        const uint16_t *src = sprite.pixels(f);
        int w = std::min<int>(sprite.width, SPRITE_BOX);
        int h = std::min<int>(sprite.height, SPRITE_BOX);
        int ox = (SPRITE_BOX - w) / 2;
        int oy = (SPRITE_BOX - h) / 2;
        for (int y = 0; y < h; y++) {
            const uint16_t *row = src + y * sprite.width;
            uint16_t *dst = spriteBox + (oy + y) * SPRITE_BOX + ox;
            for (int x = 0; x < w; x++) {
                if (row[x] != TRANSPARENT) dst[x] = row[x];
            }
        }
    }
    tft.pushImage(0, 0, SPRITE_BOX, SPRITE_BOX, spriteBox);
}

// Name in the biggest font that fits the panel.
void drawName(const char *name, int y) {
    tft.setTextDatum(TL_DATUM);
    tft.setTextColor(TFT_WHITE, BG);
    int font = tft.textWidth(name, 2) <= PANEL_W ? 2 : 1;
    tft.drawString(name, PANEL_X, font == 2 ? y : y + 4, font);
}

void drawTypeBadge(int typeId, const char *typeName, int y) {
    char path[48];
    snprintf(path, sizeof(path), "/pokedex/types/badge/%d.bin", typeId);
    Image badge;
    if (loadImage(path, badge)) {
        tft.pushImage(PANEL_X, y, badge.width, badge.height, badge.pixels(0), TRANSPARENT);
        badge.release();
    } else if (typeName) {
        // No icon: fall back to the type name in text
        tft.setTextDatum(TL_DATUM);
        tft.setTextColor(TFT_LIGHTGREY, BG);
        tft.drawString(typeName, PANEL_X, y + 5, 1);
    }
}

void showPokemon(int id) {
    char path[48];
    snprintf(path, sizeof(path), "/pokedex/data/%04d.json", id);

    fs::File file = SD_MMC.open(path);
    if (!file) {
        showMessage("Missing entry", path);
        return;
    }
    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, file);
    file.close();
    if (err) {
        showMessage("Bad entry", path);
        return;
    }

    const char *name = doc["name"] | "???";
    Serial.printf("#%03d %s\n", id, name);

    tft.fillScreen(BG);

    // Right-hand panel
    char number[8];
    snprintf(number, sizeof(number), "#%03d", id);
    tft.setTextDatum(TL_DATUM);
    tft.setTextColor(TFT_DARKGREY, BG);
    tft.drawString(number, PANEL_X, 4, 1);

    drawName(name, 14);

    JsonArray typeIds = doc["type_ids"];
    JsonArray typeNames = doc["types"];
    for (size_t i = 0; i < typeIds.size() && i < 2; i++) {
        drawTypeBadge(typeIds[i] | 0, typeNames[i] | (const char *)nullptr, 38 + i * 21);
    }
    setLedForType(typeNames[0] | (const char *)nullptr);

    // Sprite
    sprite.release();
    const char *spritePath = doc["sprite"] | (const char *)nullptr;
    if (spritePath) {
        char full[48];
        snprintf(full, sizeof(full), "/pokedex/%s", spritePath);
        loadImage(full, sprite);
    }
    spriteFrame = 0;
    drawSpriteFrame(0);
    frameShownAt = millis();
}

// ---- Button actions --------------------------------------------------------
void nextPokemon() {
    if (pokemonCount == 0) return;
    currentId = currentId % pokemonCount + 1;
    showPokemon(currentId);
}

void previousPokemon() {
    if (pokemonCount == 0) return;
    currentId = (currentId + pokemonCount - 2) % pokemonCount + 1;
    showPokemon(currentId);
}

// ---- Setup / loop ------------------------------------------------------------
bool openDataPack() {
    SD_MMC.setPins(PIN_SD_CLK, PIN_SD_CMD, PIN_SD_D0, PIN_SD_D1, PIN_SD_D2, PIN_SD_D3);
    if (!SD_MMC.begin()) {
        showMessage("No SD card", "Insert card and replug");
        return false;
    }

    fs::File file = SD_MMC.open("/pokedex/manifest.json");
    if (!file) {
        showMessage("No data pack", "Copy /pokedex to the SD card");
        return false;
    }
    JsonDocument manifest;
    DeserializationError err = deserializeJson(manifest, file);
    file.close();
    if (err) {
        showMessage("Bad manifest", "Rebuild the data pack");
        return false;
    }
    pokemonCount = manifest["count"] | 0;
    Serial.printf("Data pack: %d Pokemon (%d animated)\n", pokemonCount, (int)(manifest["animated"] | 0));
    if (pokemonCount <= 0) {
        showMessage("Empty data pack");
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

    // LED
    pinMode(PIN_LED_DATA, OUTPUT);
    pinMode(PIN_LED_CLOCK, OUTPUT);
    digitalWrite(PIN_LED_CLOCK, LOW);
    setLed(0, 0, 0);

    // Button (active LOW, internal pull-up)
    button.setup(PIN_BUTTON, INPUT_PULLUP, true);
    button.attachClick(nextPokemon);
    button.attachLongPressStart(previousPokemon);

    if (openDataPack()) {
        showPokemon(currentId);
    }
}

void loop() {
    button.tick();

    // Animate
    if (sprite.frames > 1) {
        uint32_t now = millis();
        if (now - frameShownAt >= sprite.delayMs(spriteFrame)) {
            spriteFrame = (spriteFrame + 1) % sprite.frames;
            drawSpriteFrame(spriteFrame);
            frameShownAt = now;
        }
    }
    delay(2);
}
