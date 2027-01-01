#pragma once
#include "../storage/sd_bus.h"
#include "../storage/storage_layout.h"

// Skip the historical 0022 TRIM probe, even for a request spanning it.
enum { USB_SECTORS=4096*SECTORS_PER_MIB, USB_SPLIT=0x800000-0x560000,
       USB_GAP=0x864000-0x800000 };
_Static_assert(STORAGE_ORIGIN+STORAGE_RESERVE==0x560000,"USB disk moved");
_Static_assert(STORAGE_RESERVE+USB_SECTORS+USB_GAP<=BATTERY_HISTORY_BASE,"USB disk overlaps battery history");

// Append only. PC names are in tools/diagnostics/journal.py.
enum UsbStage {
    USB_VBUS, USB_HOST, USB_SAVED, USB_SD, USB_LOADED, USB_EMMC, USB_ATTACH,
    USB_RESET, USB_CONFIG, USB_MAX_REQUEST, USB_MAX_SENT, USB_LUN0, USB_LUN1,
    USB_READ0, USB_READ1, USB_FORMAT_BEGIN, USB_FORMAT_END, USB_REJECT,
    USB_PROBE_READY, USB_PROBE_FAILED, USB_PROBE_RETRY,
    USB_LONG_SD, USB_LONG_MMC, USB_DONE_SD, USB_DONE_MMC,
    USB_LAST_SD, USB_LAST_MMC, USB_SD_WIDE, USB_SD_NARROW,
    USB_MMC8, USB_MMC4, USB_MMC1,
    USB_SD_HS, USB_SD_NORMAL, USB_OVERLAP, USB_SD_BEFORE_MMC,
    USB_MMC_HS, USB_SD_DMA, USB_MMC_DMA,
    USB_SD_DMA_FAIL, USB_MMC_DMA_FAIL, USB_SD_HS_RESTORED, USB_MMC_HS_RESTORED,
    USB_SD_WRITE, USB_MMC_WRITE, USB_SD_WRITTEN, USB_MMC_WRITTEN,
    USB_OUT_WAIT, USB_OUT_ABORT, USB_WR_ERROR,
    USB_OUT_CAPS, USB_OUT_SIZE, USB_OUT_CTL, USB_OUT_PROGRESS,
    USB_OUT_SINGLE, USB_OUT_RESUMED,
    USB_SD_PREERASE, USB_SD_NO_HINT, USB_SD_RX_US, USB_SD_FEED_US,
    USB_SD_FINISH_US, USB_SD_SAMPLES, USB_SD_STREAM_US, USB_SD_BUFFER_US,
    USB_MMC_RX_US, USB_MMC_FEED_US, USB_MMC_FINISH_US,
    USB_MMC_SAMPLES, USB_MMC_STREAM_US, // ID 68 retained for older journals
    USB_MMC_BUFFER_US, USB_STAGE_COUNT
};
_Static_assert(USB_STAGE_COUNT<=255,"USB stage exceeds journal argument");
void usb_mark(unsigned stage);
int probe_usb(void);
void park_usb(void);
int usb_reset_pending(void);
void usb_detach(void);
void release_usb(void);
extern unsigned usb_cid;
unsigned usb_pll_mhz(void);

enum { USB_WRITE_SECTORS=128, LOCAL_INDEX_SECTORS=32,
       LOCAL_REPLY_BYTES=(LOCAL_INDEX_SECTORS+1)*512, PRELOAD_BYTES=231*512 };
// Local foreground only. Invalid during MSC and large TrackInfo replies.
unsigned char *preload_buffer(void);
typedef struct {
    unsigned (*card)(void);
    int (*sector)(unsigned lun,unsigned lba,unsigned write,void *data);
    unsigned (*ticks)(void);
    void (*mark)(unsigned stage);
    const unsigned *cid;
    int (*command)(volatile unsigned *,unsigned flags,unsigned arg);
    int (*clock)(volatile unsigned *,unsigned divider);
    unsigned (*divisor)(void);
    int (*source)(volatile unsigned *,unsigned value);
    const SdBus *sd;
    SdProbeResult (*probe_sd)(unsigned lba,void *scratch,SdMode target);
    int (*narrow_sd)(SdMode target);
    int (*sd_app)(unsigned cmd,unsigned arg);
    int (*start_sd)(void);
    int (*reset_mmc)(void);
    void (*trace)(unsigned stage,unsigned value);
    unsigned char (*write_bank)[USB_WRITE_SECTORS*512];
} UsbServices;
enum { MSC_OPEN, MSC_POLL, MSC_CLOSE, MSC_IDLE };
typedef int (*UsbEntry)(unsigned op,const UsbServices *services);
int usb_sector(unsigned lun,unsigned lba,unsigned write,void *data);
extern const UsbServices usb_services;
static inline unsigned usb_mmc_lba(unsigned lba)
{
    return STORAGE_ORIGIN+STORAGE_RESERVE+lba+(lba>=USB_SPLIT ? USB_GAP : 0);
}
int msc_run(unsigned op);
