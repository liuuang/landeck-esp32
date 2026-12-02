#pragma once

#include <cstdint>
#include <cstddef>

using i2s_mode_t = int;
using i2s_port_t = int;
using i2s_comm_format_t = int;
enum {
  I2S_NUM_0 = 0,
  I2S_NUM_1 = 1,
  I2S_MODE_MASTER = 1,
  I2S_MODE_TX = 2,
  I2S_BITS_PER_SAMPLE_16BIT = 16,
  I2S_CHANNEL_FMT_RIGHT_LEFT = 0,
  I2S_COMM_FORMAT_STAND_I2S = 1,
  I2S_COMM_FORMAT_STAND_MSB = 2,
  ESP_INTR_FLAG_IRAM = 0,
  I2S_PIN_NO_CHANGE = -1,
  I2S_CHANNEL_STEREO = 2,
  ESP_OK = 0,
};

struct i2s_config_t {
  i2s_mode_t mode;
  uint32_t sample_rate;
  int bits_per_sample;
  int channel_format;
  i2s_comm_format_t communication_format;
  int intr_alloc_flags;
  int dma_buf_count;
  int dma_buf_len;
  bool use_apll;
  bool tx_desc_auto_clear;
  int fixed_mclk;
};

struct i2s_pin_config_t {
  int mck_io_num;
  int bck_io_num;
  int ws_io_num;
  int data_out_num;
  int data_in_num;
};

inline int i2s_driver_install(i2s_port_t, const i2s_config_t*, int, void*) { return ESP_OK; }
inline int i2s_set_pin(i2s_port_t, const i2s_pin_config_t*) { return ESP_OK; }
inline int i2s_set_clk(i2s_port_t, uint32_t, int, int) { return ESP_OK; }
inline int i2s_zero_dma_buffer(i2s_port_t) { return ESP_OK; }
int i2s_write(i2s_port_t, const void*, size_t, size_t*, uint32_t);
