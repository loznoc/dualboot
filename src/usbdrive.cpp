#include "usbdrive.h"
#include "board.h"
#include "display.h"
#include "input.h"
#include "sdcard.h"
#include "serial_console.h"
#include "USB.h"
#include "USBMSC.h"
#include "esp32-hal-tinyusb.h" // usb_persist_restart
#include <SD.h>
#include <atomic>

// TinyUSB: a read/write callback may return this and finish later with tud_msc_async_io_done().
// Doing the sector IO here, on the USB task, makes SD.readRAW() fail; the stack then tells the
// host the medium is not present. The same calls succeed on the main task (Wi-Fi file IO).
enum {
    kMscBusy = 0,
    kMscError = -1,
    kMscAsync = -2,
};
extern "C" bool tud_msc_async_io_done(int32_t bytes_io, bool in_isr);

USBCDC USBSerial;
static USBMSC msc;
static bool s_mscReady = false;

struct MscXfer {
    std::atomic<bool> pending{false};
    bool isWrite = false;
    uint32_t lba = 0;
    uint8_t *buf = nullptr;
    uint32_t len = 0;
};
static MscXfer s_xfer;

static bool rawRead(uint8_t *dst, uint32_t lba) {
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (SD.readRAW(dst, lba)) return true;
    }
    return false;
}

static bool rawWrite(uint8_t *src, uint32_t lba) {
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (SD.writeRAW(src, lba)) return true;
    }
    return false;
}

// Host transfers are sector-aligned, so `offset` is 0 and bufsize is a multiple of the sector size.
static int32_t runXfer(bool isWrite, uint32_t lba, uint8_t *buf, uint32_t bufsize) {
    const uint32_t ss = SD.sectorSize();
    if (!ss || (bufsize % ss)) return kMscError;
    const uint32_t count = bufsize / ss;
    for (uint32_t i = 0; i < count; ++i) {
        uint8_t *p = buf + i * ss;
        if (isWrite ? !rawWrite(p, lba + i) : !rawRead(p, lba + i)) return kMscError;
    }
    return (int32_t)bufsize;
}

static int32_t queueXfer(bool isWrite, uint32_t lba, uint32_t offset, uint8_t *buf, uint32_t bufsize) {
    (void)offset;
    if (s_xfer.pending.load(std::memory_order_acquire)) return kMscBusy;
    s_xfer.isWrite = isWrite;
    s_xfer.lba = lba;
    s_xfer.buf = buf;
    s_xfer.len = bufsize;
    s_xfer.pending.store(true, std::memory_order_release);
    return kMscAsync;
}

static int32_t mscRead(uint32_t lba, uint32_t offset, void *buffer, uint32_t bufsize) {
    return queueXfer(false, lba, offset, (uint8_t *)buffer, bufsize);
}

static int32_t mscWrite(uint32_t lba, uint32_t offset, uint8_t *buffer, uint32_t bufsize) {
    return queueXfer(true, lba, offset, buffer, bufsize);
}

bool usbMscPump() {
    if (!s_xfer.pending.load(std::memory_order_acquire)) return false;
    const int32_t n = runXfer(s_xfer.isWrite, s_xfer.lba, s_xfer.buf, s_xfer.len);
    // Complete before clearing pending, so a callback that arrives now sees BUSY instead of
    // starting a second async transfer on a buffer TinyUSB still owns.
    tud_msc_async_io_done(n, false);
    s_xfer.pending.store(false, std::memory_order_release);
    return true;
}

static bool mscStartStop(uint8_t power_condition, bool start, bool load_eject) {
    (void)power_condition;
    (void)start;
    (void)load_eject;
    return true;
}

void usbSetup() {
    USBSerial.begin();
    USBSerial.setTxTimeoutMs(0); // never let a console write block the app if the host isn't reading
    if (sdInit()) {
        msc.vendorID("LilyGo");
        msc.productID("T-Embed SD");
        msc.productRevision("1.0");
        msc.onRead(mscRead);
        msc.onWrite(mscWrite);
        msc.onStartStop(mscStartStop);
        msc.mediaPresent(false); // appears as an empty reader until USB drive mode is entered
        if (msc.begin((uint32_t)SD.numSectors(), SD.sectorSize())) s_mscReady = true;
    }
    USB.begin();
}

bool usbDriveAvailable() { return s_mscReady; }

// While the PC has the card, nothing on this side may touch it. The Wi-Fi portal polls from
// the same input loop this screen uses, so without a flag to look at it would happily accept
// an upload and write to a filesystem the host believes it owns.
static bool s_handedToHost = false;

bool usbDriveActive() { return s_handedToHost; }

void usbDrivePresent(bool on) {
    s_handedToHost = on;
    if (s_mscReady) msc.mediaPresent(on);
}

void usbEnterDownloadMode() {
    delay(150);
    usb_persist_restart(RESTART_BOOTLOADER); // one-shot -> USB-Serial-JTAG download port
}

void usbDriveEnter() {
    if (!s_mscReady) {
        uiError("Insert SD, then reboot");
        delay(1800);
        return;
    }
    uiUsbScreen(0);
    usbDrivePresent(true);

    inputDrain();
    const uint32_t t0 = millis();
    for (;;) {
        // Sector IO and the panel share SPI, so never draw while a transfer is queued.
        if (usbMscPump()) {
            if (inputPoll() == EV_BACK) break;
            continue;
        }
        if (inputPoll() == EV_BACK) break;
        const int frame = (int)((millis() - t0) / (uint32_t)uiCatDelayMs(CAT_ID_SLEEP));
        uiUsbScreen(frame);
        delay(30);
    }

    usbMscPump();
    usbDrivePresent(false);
    delay(400);     // settle: let the host notice the eject + any transfer finish
    sdInvalidate(); // mark stale; re-scans lazily on the next Install (no SD.end on this path)
    inputDrain();
    // No uiMessage here: the first SPI touch right after the drive drops can wedge if an SD op
    // is still winding down. Just return — mainMenu redraws, which is the natural "done" signal.
}
