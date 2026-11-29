// Background SD writer (P-1): flushes buffered log lines and chat history
// every ~3 s from a low-priority task on core 0, so the UI loop never waits
// on SD writes (or on a dying card's SPI timeouts). After a card error it
// tries to mount the card again with backoff (1 min, doubling to 10 min).
#pragma once

namespace storage_task {

void begin();  // after logger::begin() and chatlog::begin()

}  // namespace storage_task
