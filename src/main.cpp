// tdongle-pokedex — step 1: screen + LED + button "hello world"
//
// Short press: next Pokémon type
// Long press:  previous Pokémon type
//
// The screen shows the type name on its colour and the APA102 LED
// matches it. This is the base the Pokédex will grow from.

#include <Arduino.h>
#include <TFT_eSPI.h>
#include <OneButton.h>

// ---- Pins (T-Dongle-S3 Plus) -------------------------------------------
constexpr uint8_t PIN_BUTTON        = 0;   // the button on the dongle (BOOT)
constexpr uint8_t PIN_LED_DATA      = 40;  // APA102 data
constexpr uint8_t PIN_LED_CLOCK     = 39;  // APA102 clock
constexpr uint8_t PIN_TFT_BACKLIGHT = 38;  // LOW = backlight on

constexpr uint8_t LED_BRIGHTNESS = 6;      // APA102 global brightness, 0-31; it's very bright

// ---- Type colours --------------------------------------------------------
struct PokeType {
    const char *name;
    uint8_t r, g, b;
};

const PokeType TYPES[] = {
    {"NORMAL",   168, 167, 122},
    {"FIRE",     238, 129,  48},
    {"WATER",     99, 144, 240},
    {"ELECTRIC", 247, 208,  44},
    {"GRASS",    122, 199,  76},
    {"ICE",      150, 217, 214},
    {"FIGHTING", 194,  46,  40},
    {"POISON",   163,  62, 161},
    {"GROUND",   226, 191, 101},
    {"FLYING",   169, 143, 243},
    {"PSYCHIC",  249,  85, 135},
    {"BUG",      166, 185,  26},
    {"ROCK",     182, 161,  54},
    {"GHOST",    115,  87, 151},
    {"DRAGON",   111,  53, 252},
    {"DARK",     112,  87,  70},
    {"STEEL",    183, 183, 206},
    {"FAIRY",    214, 133, 173},
};
constexpr size_t TYPE_COUNT = sizeof(TYPES) / sizeof(TYPES[0]);

// ---- APA102 LED --------------------------------------------------------
// Driven directly with a few lines of bit-banging instead of FastLED:
// FastLED.show() switched GPIO0 (the button) to an output and held it LOW
// on this board, so the button read as permanently pressed.
void apa102SendByte(uint8_t b) {
    for (int bit = 7; bit >= 0; bit--) {
        digitalWrite(PIN_LED_DATA, (b >> bit) & 1);
        digitalWrite(PIN_LED_CLOCK, HIGH);   // LED samples data on the rising edge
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

// ---- Hardware objects ----------------------------------------------------
TFT_eSPI tft;
OneButton button;   // pin is configured in setup(), once the board has started

size_t currentType = 0;

// Pick black or white text depending on how light the background is.
uint16_t textColourFor(const PokeType &t) {
    uint32_t luminance = (t.r * 299 + t.g * 587 + t.b * 114) / 1000;
    return luminance > 150 ? TFT_BLACK : TFT_WHITE;
}

void showType(size_t index) {
    const PokeType &t = TYPES[index];
    uint16_t bg = tft.color565(t.r, t.g, t.b);
    uint16_t fg = textColourFor(t);

    // Screen (landscape, 160 x 80)
    tft.fillScreen(bg);
    tft.setTextColor(fg, bg);

    tft.setTextDatum(TC_DATUM);
    tft.drawString("POKEDEX", tft.width() / 2, 4, 2);

    tft.setTextDatum(MC_DATUM);
    tft.drawString(t.name, tft.width() / 2, tft.height() / 2 + 4, 4);

    char footer[16];
    snprintf(footer, sizeof(footer), "%u / %u", (unsigned)(index + 1), (unsigned)TYPE_COUNT);
    tft.setTextDatum(BC_DATUM);
    tft.drawString(footer, tft.width() / 2, tft.height() - 3, 1);

    // LED
    setLed(t.r, t.g, t.b);

    Serial.printf("Type %u/%u: %s\n", (unsigned)(index + 1), (unsigned)TYPE_COUNT, t.name);
}

void nextType() {
    currentType = (currentType + 1) % TYPE_COUNT;
    showType(currentType);
}

void previousType() {
    currentType = (currentType + TYPE_COUNT - 1) % TYPE_COUNT;
    showType(currentType);
}

void setup() {
    Serial.begin(115200);
    Serial.println("tdongle-pokedex: hello world");

    // Display
    pinMode(PIN_TFT_BACKLIGHT, OUTPUT);
    digitalWrite(PIN_TFT_BACKLIGHT, LOW);  // backlight on
    tft.init();
    tft.setRotation(1);                    // landscape, USB plug on the right

    // LED
    pinMode(PIN_LED_DATA, OUTPUT);
    pinMode(PIN_LED_CLOCK, OUTPUT);
    digitalWrite(PIN_LED_CLOCK, LOW);

    // Button (active LOW, internal pull-up)
    button.setup(PIN_BUTTON, INPUT_PULLUP, true);
    button.attachClick(nextType);
    button.attachLongPressStart(previousType);

    showType(currentType);
}

void loop() {
    button.tick();
    delay(5);
}
