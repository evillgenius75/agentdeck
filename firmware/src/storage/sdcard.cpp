#include "sdcard.h"

#include <SD.h>
#include <SPI.h>
#include <sd_diskio.h>
#include <diskio.h>

#include "../board/board.h"
#include "../board/pins.h"

namespace sdcard {

static volatile Status s_status = Status::NoCard;

void noteIoError() {
  if (s_status == Status::Ok) s_status = Status::Failed;
}

struct BusLock {
  BusLock() { xSemaphoreTake(board::spiMutex(), portMAX_DELAY); }
  ~BusLock() { xSemaphoreGive(board::spiMutex()); }
};

// After a failed mount, read the first sectors directly to tell a missing card
// from one with a filesystem the Arduino FATFS build can't mount (exFAT, NTFS).
static Status probeUnmountable() {
  uint8_t pdrv = sdcard_init(BOARD_SDCARD_CS, &SPI, 4000000);
  if (pdrv == 0xFF) return Status::NoCard;
  Status result = Status::MountFailed;
  // sdcard_init only registers the driver; this actually talks to the card.
  if ((disk_initialize(pdrv) & STA_NOINIT) || sdcard_type(pdrv) == CARD_NONE) {
    result = Status::NoCard;
  } else {
    static uint8_t buf[512];
    if (sd_read_raw(pdrv, buf, 0)) {
      uint32_t bootSector = 0;
      uint8_t ptype = buf[0x1C2];
      if (memcmp(buf + 3, "EXFAT   ", 8) == 0) {
        result = Status::NotFat32;  // unpartitioned exFAT
      } else if (ptype == 0x07) {
        result = Status::NotFat32;  // exFAT/NTFS partition
      } else if (ptype != 0) {
        bootSector = buf[0x1C6] | (buf[0x1C7] << 8) | (buf[0x1C8] << 16) | ((uint32_t)buf[0x1C9] << 24);
        if (sd_read_raw(pdrv, buf, bootSector) && memcmp(buf + 3, "EXFAT   ", 8) == 0) {
          result = Status::NotFat32;
        }
      }
    }
  }
  sdcard_uninit(pdrv);
  return result;
}

Status mount() {
  BusLock lock;
  SD.end();
  // 4 MHz is plenty for config and logs and is robust on the shared bus.
  if (SD.begin(BOARD_SDCARD_CS, SPI, 4000000, "/sd", 5) && SD.cardType() != CARD_NONE) {
    s_status = Status::Ok;
  } else {
    SD.end();
    s_status = probeUnmountable();
  }
  digitalWrite(BOARD_SDCARD_CS, HIGH);
  return s_status;
}

Status formatFat32() {
  if (s_status != Status::NotFat32 && s_status != Status::MountFailed) return s_status;
  {
    BusLock lock;
    SD.end();
    // format_if_empty only triggers on FR_NO_FILESYSTEM. exFAT is compiled out
    // of this FatFs build, so FM_ANY produces FAT32. 20 MHz keeps the write of
    // the FAT tables on a 128 GB card to around a minute.
    bool ok = SD.begin(BOARD_SDCARD_CS, SPI, 20000000, "/sd", 5, true);
    SD.end();
    digitalWrite(BOARD_SDCARD_CS, HIGH);
    if (!ok) {
      s_status = Status::MountFailed;
      return s_status;
    }
  }
  return mount();
}

Status status() { return s_status; }

const char* statusText(Status s) {
  switch (s) {
    case Status::Ok: return "OK";
    case Status::NoCard: return "No SD card";
    case Status::MountFailed: return "SD mount failed";
    case Status::NotFat32: return "SD not FAT32 (exFAT?)";
    case Status::Failed: return "SD card error";
  }
  return "?";
}

uint64_t sizeMB() {
  if (s_status != Status::Ok) return 0;
  BusLock lock;
  return SD.cardSize() / (1024ULL * 1024ULL);
}

bool selfTest() {
  if (s_status != Status::Ok) return false;
  BusLock lock;
  const char* path = "/agentdeck_selftest.txt";
  const char* msg = "agentdeck sd self-test";
  File f = SD.open(path, FILE_WRITE);
  if (!f) return false;
  f.print(msg);
  f.close();
  f = SD.open(path, FILE_READ);
  if (!f) return false;
  String back = f.readString();
  f.close();
  SD.remove(path);
  return back == msg;
}

}  // namespace sdcard
