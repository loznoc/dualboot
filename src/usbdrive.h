#pragma once
#include "USBCDC.h"

// USB CDC serial (this project runs in USB-OTG/TinyUSB mode, so there is no CDC-on-boot
// Serial; the console uses this instead).
extern USBCDC USBSerial;

// Initialise USB: the CDC console and an MSC "card reader" interface (media absent until USB
// drive mode is entered, and always absent if no SD card was found). Calls USB.begin(). Run once,
// after displayInit() (the SD needs the display's SPI bus).
void usbSetup();

// True if the MSC interface came up (an SD card was present at boot).
bool usbDriveAvailable();

// Enter USB drive mode: present the SD to the PC as a removable drive and hold a screen
// until the user presses BACK, then hide the drive again and re-read the card.
void usbDriveEnter();

// True while the SD card is handed to the PC. Anything on this side that writes to the card
// must stand down for the duration.
bool usbDriveActive();

// Finish a sector transfer queued by the USB task. Sector IO has to run on this task:
// SD.readRAW() from the TinyUSB callback fails, and the host then reports the card as absent.
// Returns true if a transfer was completed. Never blocks waiting for one.
bool usbMscPump();

// True while the host is waiting on a queued transfer. The panel shares SPI with the card, so
// nothing should be drawn until it is served.
bool usbMscPending();

// Serve transfers back to back: sleep until the USB task queues one, run it, repeat. Returns
// once the host has queued nothing for idleMs, or after maxMs. Returns how many it completed.
// Call it from any loop that can run while the card is handed over; between calls the host
// waits, so keep the gaps short.
uint32_t usbMscService(uint32_t idleMs, uint32_t maxMs);

// Counters for the serial "usbstat" command.
struct UsbMscStats {
    uint32_t reads = 0, writes = 0;  // 4 KB chunks completed
    uint32_t ioErrors = 0;           // chunks the card failed (reported as MEDIUM ERROR)
    uint32_t rejected = 0;           // READ/WRITE while the card was not handed over
    uint32_t busy = 0;               // callbacks answered BUSY (a transfer was still queued)
    uint32_t dropped = 0;            // completions TinyUSB no longer waited for (USB reset)
    uint32_t maxWaitMs = 0;          // longest a transfer sat queued before it was served
    uint32_t maxIoMs = 0;            // longest SD IO for one chunk
    uint32_t outOfRange = 0;         // READ/WRITE past the last sector, refused
    uint32_t lastOorLba = 0;
    uint32_t reinits = 0;            // card re-initialised after a failed chunk
    static constexpr int kRecent = 8;
    struct Req { uint32_t lba; uint16_t sectors; bool write; bool ok; } recent[kRecent] = {};
    uint32_t recentHead = 0;         // next slot in recent[]
};
const UsbMscStats &usbMscStats();

// Low-level: show/hide the SD to the PC (used by the serial console for testing). Hiding it
// finishes any transfer still queued, so the host never waits on one.
void usbDrivePresent(bool on);

// Reboot into the ROM USB download mode (one-shot; recovers after the next flash) so a
// browser web-flasher can reprogram the device with no buttons or PC tools.
void usbEnterDownloadMode();
