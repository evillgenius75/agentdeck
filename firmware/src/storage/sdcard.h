// SD card mount and status.
#pragma once
#include <Arduino.h>

namespace sdcard {

enum class Status { Ok, NoCard, MountFailed, NotFat32 };

// Mount the card on the shared SPI bus. Safe to call again to retry.
Status mount();
Status status();
const char* statusText(Status s);

// Erase the card and create a FAT32 filesystem. Only acts when the card is
// present but unmountable (NotFat32/MountFailed). Blocks for up to a couple of
// minutes on large cards. Destroys all data on the card.
Status formatFat32();

// Size in MB (0 if not mounted).
uint64_t sizeMB();

// Write a test file, read it back, delete it. True on success.
bool selfTest();

}  // namespace sdcard
