// ============================================================
// lcd12864.h — ST7920 12864 液晶（I2C 转接板版）驱动
// 适用: 淘宝"12864 蓝/黄屏 5V 不带字库 + 内置 IIC 转接板"模块
// 原理: ST7920 无原生 I2C，模块经 PCF8574 转 4bit 并口；本驱动走
//       ST7920 内置 ASCII 字符发生器(文本模式 4 行 × 16 字符)，无字模依赖。
// 模块供电 5V 并共地。SDA/SCL 使用应用设置的引脚，ESP32-S3 一侧为 3.3V 电平。
// ============================================================
#pragma once
#include <Arduino.h>
#include <Wire.h>

class LCD12864 {
public:
  explicit LCD12864(int sdaPin = -1, int sclPin = -1) : m_sdaPin(sdaPin), m_sclPin(sclPin) {}
  // addr/addrAlt: I2C 地址(常见 0x27 或 0x3F)，begin 时自动探测两个
  bool begin(uint8_t addr = 0x27, uint8_t addrAlt = 0x3F);
  void clear();
  // 光标定位: row 0-3（第1~4行），col 0-15
  void setCursor(uint8_t row, uint8_t col);
  // 打印 C 字符串（超过当前行 16 字符截断）
  size_t print(const char* s);
  // 整行打印（自动补空格清掉残留）
  void printRow(uint8_t row, const char* s);
  uint8_t i2cAddr() const { return m_addr; }

private:
  void writeNibble(uint8_t nib);
  void writeByte(uint8_t val, bool rs);
  void cmd(uint8_t c)  { writeByte(c, false); }
  void data(uint8_t d) { writeByte(d, true); }
  bool probe(uint8_t a);

  int m_sdaPin;
  int m_sclPin;
  uint8_t m_addr = 0;
  static const uint8_t ROW_ADDR[4];   // ST7920 四行 DDRAM 起始地址（不连续！）
};
