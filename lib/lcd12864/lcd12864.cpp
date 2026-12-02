// ============================================================
// lcd12864.cpp — ST7920 (I2C/PCF8574) 文本模式驱动实现
// 转接板标准接线(PCF8574): P0-P3=D4-D7, P4=RS, P5=RW, P6=E, P7=背光(低有效)
// ============================================================
#include "lcd12864.h"

const uint8_t LCD12864::ROW_ADDR[4] = {0x80, 0x90, 0x88, 0x98};

bool LCD12864::probe(uint8_t a) {
  Wire.beginTransmission(a);
  return Wire.endTransmission() == 0;
}

bool LCD12864::begin(uint8_t addr, uint8_t addrAlt) {
  if (!Wire.begin(m_sdaPin, m_sclPin)) return false;
  delay(50);
  if (probe(addr))        m_addr = addr;
  else if (probe(addrAlt)) m_addr = addrAlt;
  else return false;      // 两个地址都无应答

  // ---- ST7920 4bit 模式初始化序列（经典时序）----
  delay(50);
  writeNibble(0x30); delay(5);   // 8bit 模式 ×3（转接板只接 4 根数据线）
  writeNibble(0x30); delay(5);
  writeNibble(0x30); delay(5);
  writeNibble(0x20); delay(1);   // 切 4bit 模式
  cmd(0x0C);                     // 显示开、光标关、不闪烁
  cmd(0x01); delay(10);          // 清屏
  cmd(0x06);                     // 写入后地址自增（光标右移）
  return true;
}

// 单半字节写入：E 高脉冲锁存
void LCD12864::writeNibble(uint8_t nib) {
  Wire.beginTransmission(m_addr);
  Wire.write(nib | 0x40);          // E=1
  Wire.endTransmission();
  delayMicroseconds(10);
  Wire.beginTransmission(m_addr);
  Wire.write(nib & ~0x40);         // E=0
  Wire.endTransmission();
  delayMicroseconds(50);
}

void LCD12864::writeByte(uint8_t val, bool rs) {
  // 拆高/低 4bit；背光位：转接板常接 P7 低有效(0 亮)，这里保持 0 = 亮
  uint8_t hi = (val & 0xF0) | (rs ? 0x10 : 0x00);
  uint8_t lo = ((val << 4) & 0xF0) | (rs ? 0x10 : 0x00);
  writeNibble(hi);
  writeNibble(lo);
}

void LCD12864::clear() {
  cmd(0x01);
  delay(10);
}

void LCD12864::setCursor(uint8_t row, uint8_t col) {
  if (row > 3) row = 3;
  if (col > 15) col = 15;
  cmd(ROW_ADDR[row] | col);
}

size_t LCD12864::print(const char* s) {
  size_t n = 0;
  while (*s && n < 16) { data((uint8_t)*s++); n++; }
  return n;
}

void LCD12864::printRow(uint8_t row, const char* s) {
  setCursor(row, 0);
  size_t n = print(s);
  while (n++ < 16) data(' ');   // 补齐空格，清掉该行残留
}
