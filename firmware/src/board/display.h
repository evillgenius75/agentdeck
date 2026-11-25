// LovyanGFX configuration for the T-Deck Plus ST7789, using LilyGO's
// TFT_eSPI Setup210 values (pins, 40 MHz write, 20 MHz read, RGB order).
#pragma once
#define LGFX_USE_V1
#include <LovyanGFX.hpp>
#include "pins.h"

// IPS ST7789 panels normally need colour inversion on; override with -DTDECK_TFT_INVERT=false.
#ifndef TDECK_TFT_INVERT
#define TDECK_TFT_INVERT true
#endif

class TDeckDisplay : public lgfx::LGFX_Device {
  lgfx::Panel_ST7789 panel_;
  lgfx::Bus_SPI bus_;

 public:
  TDeckDisplay() {
    {
      auto cfg = bus_.config();
      cfg.spi_host = SPI2_HOST;
      cfg.spi_mode = 0;
      cfg.freq_write = 40000000;
      cfg.freq_read = 20000000;
      cfg.spi_3wire = false;
      cfg.use_lock = true;
      cfg.dma_channel = SPI_DMA_CH_AUTO;
      cfg.pin_sclk = BOARD_SPI_SCK;
      cfg.pin_mosi = BOARD_SPI_MOSI;
      cfg.pin_miso = BOARD_SPI_MISO;
      cfg.pin_dc = BOARD_TFT_DC;
      bus_.config(cfg);
      panel_.setBus(&bus_);
    }
    {
      auto cfg = panel_.config();
      cfg.pin_cs = BOARD_TFT_CS;
      cfg.pin_rst = -1;
      cfg.pin_busy = -1;
      cfg.panel_width = 240;
      cfg.panel_height = 320;
      cfg.offset_x = 0;
      cfg.offset_y = 0;
      cfg.offset_rotation = 0;
      cfg.readable = true;
      cfg.invert = TDECK_TFT_INVERT;
      cfg.rgb_order = false;
      cfg.dlen_16bit = false;
      cfg.bus_shared = true;  // SD card and LoRa share this bus
      panel_.config(cfg);
    }
    setPanel(&panel_);
  }
};

