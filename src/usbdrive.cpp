#include "usbdrive.h"
#include "board.h"
#include "display.h"
#include "input.h"
#include "sdcard.h"
#include "serial_console.h"
#include "USB.h"
#include "esp32-hal-tinyusb.h" // usb_persist_restart, tinyusb_enable_interface
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include <SD.h>
#include <atomic>

// ---------------------------------------------------------------------------------------------
// SD card reader over TinyUSB MSC.
//
// This file answers TinyUSB's tud_msc_* callbacks itself instead of going through the core's
// USBMSC class. With USBMSC, a READ(10)/WRITE(10) that arrives while the media is hidden gets 0
// back, which TinyUSB treats as BUSY and re-issues forever. The host's command never finishes.
// A drive that has just been handed back, while the host still has it mounted, does exactly
// that. Here such a command fails with NOT READY / MEDIUM NOT PRESENT, which every host
// understands.
//
// The interface descriptor, endpoints and strings are the same ones USBMSC produced, so the
// device looks identical to Windows, macOS, Linux and Android.
//
// Sector IO runs on the main task: SD.readRAW() from the USB task fails on this board, because
// the card shares the SPI bus with the display. The callback queues the transfer, returns
// TUD_MSC_RET_ASYNC and wakes the main task, which does the IO and reports it with
// tud_msc_async_io_done().
// ---------------------------------------------------------------------------------------------

// TinyUSB return codes for the read/write callbacks (msc_device.h).
enum {
    kMscBusy = 0,
    kMscError = -1,
    kMscAsync = -2,
};

// SCSI sense keys and codes we use.
enum : uint8_t {
    kSenseNotReady = 0x02,
    kSenseMediumError = 0x03,
    kSenseIllegalRequest = 0x05,
    kSenseUnitAttention = 0x06,
    kAscMediumNotPresent = 0x3A,
    kAscMediumChanged = 0x28,
    kAscInvalidCommand = 0x20,
    kAscUnrecoveredRead = 0x11,
    kAscWriteError = 0x0C,
    kAscLbaOutOfRange = 0x21,
    kScsiSyncCache10 = 0x35,
};

extern "C" {
bool tud_msc_async_io_done(int32_t bytes_io, bool in_isr);
bool tud_msc_set_sense(uint8_t lun, uint8_t sense_key, uint8_t add_sense_code, uint8_t add_sense_qualifier);
}

USBCDC USBSerial;

static bool s_mscReady = false; // an SD card was mounted at boot
static uint32_t s_blockCount = 0;
static uint16_t s_blockSize = 0;

// Read by the USB task, written by the main task.
static std::atomic<bool> s_present{false};     // card handed to the host
static std::atomic<bool> s_attention{false};   // report "medium changed" once, then ready
static std::atomic<bool> s_ejected{false};     // the host sent START STOP UNIT (eject)
static std::atomic<uint8_t> s_ioFail{0};       // 0, or the ASC of the last failed IO

struct MscXfer {
    std::atomic<bool> pending{false};
    bool isWrite = false;
    uint32_t lba = 0;
    uint8_t *buf = nullptr;
    uint32_t len = 0;
    uint32_t queuedAt = 0;
};
static MscXfer s_xfer;
static SemaphoreHandle_t s_xferSem = nullptr; // given by the USB task when a transfer is queued

static UsbMscStats s_stats;

const UsbMscStats &usbMscStats() { return s_stats; }

static bool mediaReady() {
    return s_mscReady && s_present.load(std::memory_order_acquire) && !s_ejected.load(std::memory_order_acquire);
}

// ---- descriptor --------------------------------------------------------------------------------

// Same bytes as the core's USBMSC descriptor.
static uint16_t loadMscDescriptor(uint8_t *dst, uint8_t *itf) {
    const uint8_t strIndex = tinyusb_add_string_descriptor("TinyUSB MSC");
    const uint8_t ep = tinyusb_get_free_duplex_endpoint();
    if (!ep) return 0;
    const uint8_t desc[TUD_MSC_DESC_LEN] = {
        TUD_MSC_DESCRIPTOR(*itf, strIndex, ep, (uint8_t)(0x80 | ep), CFG_TUD_ENDPOINT_SIZE)};
    *itf += 1;
    memcpy(dst, desc, TUD_MSC_DESC_LEN);
    return TUD_MSC_DESC_LEN;
}

// ---- TinyUSB callbacks (USB task) --------------------------------------------------------------

// Copy without padding: TinyUSB has zeroed the fields, and these are the exact bytes USBMSC sent
// (Windows keys its device instance on them).
static void cstr(uint8_t *dst, const char *src, size_t n) { memcpy(dst, src, strnlen(src, n)); }

extern "C" {

uint8_t tud_msc_get_maxlun_cb(void) { return 1; }

void tud_msc_inquiry_cb(uint8_t lun, uint8_t vendor_id[8], uint8_t product_id[16], uint8_t product_rev[4]) {
    (void)lun;
    cstr(vendor_id, "LilyGo", 8);
    cstr(product_id, "T-Embed SD", 16);
    cstr(product_rev, "1.0", 4);
}

// The host polls this to find out whether there is a medium. The first poll after the card is
// handed over answers UNIT ATTENTION / MEDIUM MAY HAVE CHANGED, the way a real card reader does
// when a card goes in. Hosts that stopped polling after "medium not present" (Linux: "Media
// removed, stopped polling") pick the card up from that.
bool tud_msc_test_unit_ready_cb(uint8_t lun) {
    if (!mediaReady()) {
        tud_msc_set_sense(lun, kSenseNotReady, kAscMediumNotPresent, 0);
        return false;
    }
    if (s_attention.exchange(false, std::memory_order_acq_rel)) {
        tud_msc_set_sense(lun, kSenseUnitAttention, kAscMediumChanged, 0);
        return false;
    }
    return true;
}

void tud_msc_capacity_cb(uint8_t lun, uint32_t *block_count, uint16_t *block_size) {
    if (!mediaReady()) {
        tud_msc_set_sense(lun, kSenseNotReady, kAscMediumNotPresent, 0);
        *block_count = 0;
        *block_size = 0;
        return;
    }
    *block_count = s_blockCount;
    *block_size = s_blockSize;
}

bool tud_msc_is_writable_cb(uint8_t lun) {
    (void)lun;
    return true;
}

bool tud_msc_start_stop_cb(uint8_t lun, uint8_t power_condition, bool start, bool load_eject) {
    (void)lun;
    (void)power_condition;
    // "Eject" from the PC: stop offering the card until the next time USB mode is entered, so the
    // host does not remount it straight away.
    if (load_eject && !start) s_ejected.store(true, std::memory_order_release);
    return true;
}

bool tud_msc_prevent_allow_medium_removal_cb(uint8_t lun, uint8_t prohibit_removal, uint8_t control) {
    (void)lun;
    (void)prohibit_removal;
    (void)control;
    return true; // removal is up to the user's BACK press; nothing to lock
}

// TinyUSB sets MEDIUM NOT PRESENT for any failed READ/WRITE. Say MEDIUM ERROR instead when the
// card is there and the IO itself failed, so the host retries rather than dropping the disk.
int32_t tud_msc_request_sense_cb(uint8_t lun, void *buffer, uint16_t bufsize) {
    (void)lun;
    const uint8_t asc = s_ioFail.exchange(0, std::memory_order_acq_rel);
    uint8_t *b = (uint8_t *)buffer;
    // Only replace the sense TinyUSB set for the failed IO, never one we set on purpose (UNIT
    // ATTENTION, NOT READY while the card is not handed over).
    if (asc && bufsize >= 14 && mediaReady() && (b[2] & 0x0F) == kSenseNotReady && b[12] == kAscMediumNotPresent) {
        b[2] = kSenseMediumError;
        b[12] = asc;
        b[13] = 0;
    }
    return 18; // sizeof(scsi_sense_fixed_resp_t)
}

static int32_t queueXfer(bool isWrite, uint8_t lun, uint32_t lba, uint32_t offset, uint8_t *buf, uint32_t bufsize) {
    if (!mediaReady()) {
        // Fail instead of BUSY: BUSY makes TinyUSB re-issue the command forever.
        tud_msc_set_sense(lun, kSenseNotReady, kAscMediumNotPresent, 0);
        s_stats.rejected++;
        return kMscError;
    }
    // TinyUSB runs one command at a time and the buffer is whole sectors (4 KB, offset 0).
    if (offset || !s_blockSize || (bufsize % s_blockSize)) return kMscError;
    // TinyUSB does not check the range. A READ past the last sector leaves the card answering
    // nothing but errors until it is re-initialised, so refuse it here (LBA OUT OF RANGE).
    const uint32_t count = bufsize / s_blockSize;
    if (lba >= s_blockCount || count > s_blockCount - lba) {
        s_stats.outOfRange++;
        s_stats.lastOorLba = lba;
        tud_msc_set_sense(lun, kSenseIllegalRequest, kAscLbaOutOfRange, 0);
        return kMscError;
    }
    if (s_xfer.pending.load(std::memory_order_acquire)) {
        s_stats.busy++;
        return kMscBusy; // TinyUSB calls back with the same arguments
    }
    s_xfer.isWrite = isWrite;
    s_xfer.lba = lba;
    s_xfer.buf = buf;
    s_xfer.len = bufsize;
    s_xfer.queuedAt = millis();
    s_xfer.pending.store(true, std::memory_order_release);
    if (s_xferSem) xSemaphoreGive(s_xferSem);
    return kMscAsync;
}

int32_t tud_msc_read10_cb(uint8_t lun, uint32_t lba, uint32_t offset, void *buffer, uint32_t bufsize) {
    return queueXfer(false, lun, lba, offset, (uint8_t *)buffer, bufsize);
}

int32_t tud_msc_write10_cb(uint8_t lun, uint32_t lba, uint32_t offset, uint8_t *buffer, uint32_t bufsize) {
    return queueXfer(true, lun, lba, offset, buffer, bufsize);
}

// Everything TinyUSB does not handle itself (it handles TEST UNIT READY, INQUIRY, READ CAPACITY,
// READ FORMAT CAPACITY, MODE SENSE(6), REQUEST SENSE, START STOP UNIT, PREVENT ALLOW).
int32_t tud_msc_scsi_cb(uint8_t lun, uint8_t const scsi_cmd[16], void *buffer, uint16_t bufsize) {
    (void)buffer;
    (void)bufsize;
    if (!mediaReady()) {
        tud_msc_set_sense(lun, kSenseNotReady, kAscMediumNotPresent, 0);
        return -1;
    }
    switch (scsi_cmd[0]) {
    case kScsiSyncCache10:
        return 0; // writes go straight to the card; nothing is cached here
    default:
        tud_msc_set_sense(lun, kSenseIllegalRequest, kAscInvalidCommand, 0);
        return -1;
    }
}

} // extern "C"

// ---- sector IO (main task) ---------------------------------------------------------------------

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

static bool runSectors(bool isWrite, uint32_t lba, uint8_t *buf, uint32_t count) {
    for (uint32_t i = 0; i < count; ++i) {
        uint8_t *p = buf + i * s_blockSize;
        if (isWrite ? !rawWrite(p, lba + i) : !rawRead(p, lba + i)) return false;
    }
    return true;
}

static int32_t runXfer(bool isWrite, uint32_t lba, uint8_t *buf, uint32_t bufsize) {
    const uint32_t count = bufsize / s_blockSize;
    if (runSectors(isWrite, lba, buf, count)) return (int32_t)bufsize;
    // A card that got confused (it then fails every command at once) only comes back after a
    // re-init. Do it once and try again before reporting a medium error to the host.
    s_stats.reinits++;
    sdRemount();
    if (sdReady() && runSectors(isWrite, lba, buf, count)) return (int32_t)bufsize;
    return kMscError;
}

bool usbMscPump() {
    if (!s_xfer.pending.load(std::memory_order_acquire)) return false;

    const uint32_t wait = millis() - s_xfer.queuedAt;
    if (wait > s_stats.maxWaitMs) s_stats.maxWaitMs = wait;

    UsbMscStats::Req &r = s_stats.recent[s_stats.recentHead++ % UsbMscStats::kRecent];
    r.lba = s_xfer.lba;
    r.sectors = (uint16_t)(s_xfer.len / s_blockSize);
    r.write = s_xfer.isWrite;

    const uint32_t t0 = millis();
    const int32_t n = runXfer(s_xfer.isWrite, s_xfer.lba, s_xfer.buf, s_xfer.len);
    const uint32_t took = millis() - t0;
    r.ok = n >= 0;
    if (took > s_stats.maxIoMs) s_stats.maxIoMs = took;

    if (n < 0) {
        s_ioFail.store(s_xfer.isWrite ? kAscWriteError : kAscUnrecoveredRead, std::memory_order_release);
        s_stats.ioErrors++;
    } else if (s_xfer.isWrite) {
        s_stats.writes++;
    } else {
        s_stats.reads++;
    }

    // The command is queued on TinyUSB's side before our callback runs (it marks its IO pending,
    // then calls us), so by the time a transfer is visible here TinyUSB is waiting for it.
    // tud_msc_async_io_done() only returns false when TinyUSB is no longer waiting: a USB bus
    // reset wiped the command. Retrying cannot complete it then, and holding the slot would
    // answer BUSY to every command the host sends after the reset, which is a hang of its own.
    // The host re-sends the command after the reset, so dropping it is safe.
    if (!tud_msc_async_io_done(n, false)) s_stats.dropped++;

    // Clear only after the completion is queued: a command arriving in between sees BUSY and is
    // retried, instead of starting a second transfer into a buffer TinyUSB still owns.
    s_xfer.pending.store(false, std::memory_order_release);
    return true;
}

bool usbMscPending() { return s_xfer.pending.load(std::memory_order_acquire); }

uint32_t usbMscService(uint32_t idleMs, uint32_t maxMs) {
    if (!s_xferSem) return 0;
    uint32_t done = 0;
    const uint32_t t0 = millis();
    for (;;) {
        if (usbMscPump()) {
            ++done;
        } else {
            if (millis() - t0 >= maxMs) break;
            // Sleep until the USB task queues the next transfer, or the host goes quiet.
            if (xSemaphoreTake(s_xferSem, pdMS_TO_TICKS(idleMs)) != pdTRUE && !usbMscPending()) break;
        }
        if (millis() - t0 >= maxMs) {
            usbMscPump();
            break;
        }
    }
    return done;
}

// ---- setup / mode -----------------------------------------------------------------------------

void usbSetup() {
    USBSerial.begin();
    USBSerial.setTxTimeoutMs(0); // never let a console write block the app if the host isn't reading
    s_xferSem = xSemaphoreCreateBinary();
    // Always register the interface, card or not, so the device's descriptors never change (a
    // host that cached them, Windows in particular, would otherwise see a different device).
    tinyusb_enable_interface(USB_INTERFACE_MSC, TUD_MSC_DESC_LEN, loadMscDescriptor);
    if (sdInit()) {
        s_blockCount = (uint32_t)SD.numSectors();
        s_blockSize = (uint16_t)SD.sectorSize();
        s_mscReady = s_blockCount && s_blockSize;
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
    if (on) {
        s_handedToHost = true;
        s_ejected.store(false, std::memory_order_release);
        s_attention.store(true, std::memory_order_release);
        s_present.store(true, std::memory_order_release);
        return;
    }
    // From here every new READ/WRITE fails as "medium not present". A transfer already queued
    // still completes, so the host is never left waiting on it.
    s_present.store(false, std::memory_order_release);
    s_attention.store(false, std::memory_order_release);
    const uint32_t t0 = millis();
    while (millis() - t0 < 200) {
        if (!usbMscPump()) delay(2);
    }
    s_handedToHost = false;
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
    uint32_t lastIo = 0, lastDraw = 0;
    const uint32_t frameMs = (uint32_t)uiCatDelayMs(CAT_ID_SLEEP);
    for (;;) {
        // While the host is moving data, serve it back to back and leave the panel alone (the
        // panel and the card share SPI). Redraw only once it has been quiet for a moment.
        if (usbMscService(10, 150)) lastIo = millis();
        if (inputPoll() == EV_BACK) break;
        const uint32_t now = millis();
        if (now - lastIo < 500 || now - lastDraw < frameMs || usbMscPending()) continue;
        uiUsbScreen((int)((now - t0) / frameMs));
        lastDraw = millis();
    }

    usbDrivePresent(false); // finishes anything still queued
    delay(400);     // settle: let the host notice the medium is gone
    usbMscPump();
    sdInvalidate(); // mark stale; re-scans lazily on the next Install (no SD.end on this path)
    inputDrain();
    // No uiMessage here: the first SPI touch right after the drive drops can wedge if an SD op
    // is still winding down. Just return — mainMenu redraws, which is the natural "done" signal.
}
