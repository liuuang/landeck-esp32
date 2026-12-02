#pragma once

#include "Arduino.h"

inline struct {
  bool begin(int, int) { return panelDisplayPresent; }
  void beginTransmission(uint8_t) {}
  int endTransmission() { return 0; }
} Wire;

constexpr int SSD1306_SWITCHCAPVCC = 2;
constexpr int SSD1306_WHITE = 1;
constexpr int SSD1306_BLACK = 0;
constexpr int SSD1306_DISPLAYOFF = 0xAE;
constexpr int SSD1306_DISPLAYON = 0xAF;
inline int panelDisplayCommand;

class Adafruit_SSD1306 {
public:
  Adafruit_SSD1306(int, int, const void*, int) {}
  bool begin(int, int, bool, bool) { return panelDisplayPresent; }
  void clearDisplay() { panelDisplayText.clear(); }
  void print(char character) { panelDisplayText += character; }
  void print(const char* text) { panelDisplayText += text; }
  void setCursor(int, int) {}
  void setTextColor(int) {}
  void setTextWrap(bool) {}
  void setTextSize(int) {}
  void ssd1306_command(int command) { panelDisplayCommand = command; }
  void display() {}
  void drawPixel(int, int, int) {}
  void drawFastHLine(int, int, int, int) {}
  void drawFastVLine(int, int, int, int) {}
  void drawLine(int, int, int, int, int) {}
  void drawRect(int, int, int, int, int) {}
  void fillRect(int, int, int, int, int) {}
  void fillTriangle(int, int, int, int, int, int, int) {}
  void drawBitmap(int, int, const uint8_t*, int, int, int) {}
  uint8_t* getBuffer() { return buffer; }

private:
  uint8_t buffer[1024]{};
};
