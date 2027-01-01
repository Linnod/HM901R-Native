#pragma once
// On-disk and warm-reset ABI. Both copies of capture are freestanding.
enum { J_MAGIC = 0x31474c4a,
       J_BOOT = 1, J_SAMPLE, J_FAULT, J_WARM, J_INDEX };
typedef struct {
    uint32_t magic, installation, seq, fault, kind, version, crc, slot, tick;
    uint32_t music, folder, track_no, task, op, head, lost;
    // For J_FAULT: exception..frame[8] hold CPU fault context.
    // For J_SAMPLE: exception = UTC seconds (0 if unsynced), sp = reference uptime ms.
    uint32_t exception, sp, exc_return, cfsr, hfsr, mmfar, bfar, frame[8];
    uint32_t events[24][4], checksum;
} JournalPage;
_Static_assert(sizeof(JournalPage)==512, "journal sector");
