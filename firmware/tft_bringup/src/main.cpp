#include <Arduino.h>
#include <SPI.h>
#include <LovyanGFX.hpp>

static const int PIN_SCK  = 18;
static const int PIN_MOSI = 23;
static const int PIN_MISO = 19;
static const int PIN_CS   = 4;
static const int PIN_DC   = 16;
static const int PIN_RST  = 17;
static const int PIN_BL   = 32;
static const int PIN_BOOT = 0;

static const uint32_t SPI_WRITE_HZ = 27000000;

template <typename PANEL>
class LGFX_T : public lgfx::LGFX_Device {
  PANEL _panel;
  lgfx::Bus_SPI _bus;
 public:
  explicit LGFX_T(bool invert) {
    {
      auto cfg = _bus.config();
      cfg.spi_host = VSPI_HOST;
      cfg.spi_mode = 0;
      cfg.freq_write = SPI_WRITE_HZ;
      cfg.freq_read = 16000000;
      cfg.spi_3wire = false;
      cfg.use_lock = true;
      cfg.dma_channel = SPI_DMA_CH_AUTO;
      cfg.pin_sclk = PIN_SCK;
      cfg.pin_mosi = PIN_MOSI;
      cfg.pin_miso = PIN_MISO;
      cfg.pin_dc = PIN_DC;
      _bus.config(cfg);
      _panel.setBus(&_bus);
    }
    {
      auto cfg = _panel.config();
      cfg.pin_cs = PIN_CS;
      cfg.pin_rst = PIN_RST;
      cfg.pin_busy = -1;
      cfg.panel_width = 320;
      cfg.panel_height = 480;
      cfg.offset_x = 0;
      cfg.offset_y = 0;
      cfg.offset_rotation = 0;
      cfg.readable = true;
      cfg.invert = invert;
      cfg.rgb_order = false;
      cfg.dlen_16bit = false;
      cfg.bus_shared = true;
      _panel.config(cfg);
    }
    setPanel(&_panel);
  }
};

using LGFX_ILI9488 = LGFX_T<lgfx::Panel_ILI9488>;
using LGFX_ST7796  = LGFX_T<lgfx::Panel_ST7796>;

struct Mode {
  const char *name;
  const char *drv;
  bool invert;
  uint16_t bg;
  uint16_t fg;
};

static const Mode MODES[] = {
    {"ILI9488 invert=0", "ILI9488", false, TFT_RED, TFT_WHITE},
    {"ILI9488 invert=1", "ILI9488", true, TFT_GREEN, TFT_BLACK},
    {"ST7796  invert=0", "ST7796", false, TFT_BLUE, TFT_WHITE},
    {"ST7796  invert=1", "ST7796", true, TFT_YELLOW, TFT_BLACK},
};
static const int MODE_COUNT = sizeof(MODES) / sizeof(MODES[0]);

static lgfx::LGFX_Device *gfx = nullptr;
static int curMode = -1;
static unsigned long lastSwitchMs = 0;

static void rawReadIds(uint8_t idD3[4], uint8_t id04[4]) {
  pinMode(PIN_CS, OUTPUT);  digitalWrite(PIN_CS, HIGH);
  pinMode(PIN_DC, OUTPUT);  digitalWrite(PIN_DC, HIGH);
  pinMode(PIN_RST, OUTPUT); digitalWrite(PIN_RST, LOW); delay(20); digitalWrite(PIN_RST, HIGH); delay(120);
  SPI.begin(PIN_SCK, PIN_MISO, PIN_MOSI, PIN_CS);
  auto rd = [](uint8_t cmd, uint8_t out[4]) {
    SPI.beginTransaction(SPISettings(8000000, MSBFIRST, SPI_MODE0));
    digitalWrite(PIN_CS, LOW); delayMicroseconds(5);
    digitalWrite(PIN_DC, LOW); SPI.transfer(cmd); digitalWrite(PIN_DC, HIGH);
    for (int i = 0; i < 4; i++) out[i] = SPI.transfer(0x00);
    digitalWrite(PIN_CS, HIGH);
    SPI.endTransaction();
    delay(5);
  };
  rd(0xD3, idD3);
  rd(0x04, id04);
  SPI.end();
}

static void showMode(int mode) {
  delete gfx;
  gfx = nullptr;
  curMode = mode;
  const Mode &m = MODES[mode];
  pinMode(PIN_BL, OUTPUT);
  digitalWrite(PIN_BL, HIGH);

  if (m.drv[0] == 'I') gfx = new LGFX_ILI9488(m.invert);
  else                  gfx = new LGFX_ST7796(m.invert);

  gfx->init();
  gfx->setRotation(1);
  gfx->setColorDepth(16);
  gfx->fillScreen(m.bg);
  gfx->fillRect(0, 96, 480, 150, TFT_BLACK);
  gfx->setTextColor(m.fg, TFT_BLACK);
  gfx->setTextSize(4);
  gfx->setCursor(20, 112);
  gfx->print(m.name);
  gfx->setTextSize(2);
  gfx->setCursor(20, 164);
  gfx->print("DeskCast bring-up");
  gfx->setTextColor(TFT_WHITE, TFT_BLACK);
  gfx->setTextSize(2);
  gfx->setCursor(20, 270);
  gfx->printf("mode %d / %d, BOOT=next, auto 4s", mode + 1, MODE_COUNT);
  Serial.printf("[BRINGUP] mode %d: %s\n", mode, m.name);
}

void setup() {
  Serial.begin(115200);
  delay(200);
  Serial.println();
  Serial.println("[BRINGUP] DeskCast TFT bring-up: cycling panel configs");
  pinMode(PIN_BOOT, INPUT_PULLUP);

  uint8_t idD3[4], id04[4];
  rawReadIds(idD3, id04);
  Serial.printf("[BRINGUP] raw ID 0xD3: %02X %02X %02X %02X\n", idD3[0], idD3[1], idD3[2], idD3[3]);
  Serial.printf("[BRINGUP] raw ID 0x04: %02X %02X %02X %02X\n", id04[0], id04[1], id04[2], id04[3]);

  showMode(0);
  lastSwitchMs = millis();
}

void loop() {
  static bool lastBtn = HIGH;
  static unsigned long lastDebounce = 0;
  bool btn = digitalRead(PIN_BOOT);
  unsigned long now = millis();

  bool pressed = (lastBtn == HIGH && btn == LOW);
  lastBtn = btn;

  if ((pressed && now - lastDebounce > 250) || (now - lastSwitchMs > 4000)) {
    lastDebounce = now;
    lastSwitchMs = now;
    showMode((curMode + 1) % MODE_COUNT);
  }
  delay(10);
}
