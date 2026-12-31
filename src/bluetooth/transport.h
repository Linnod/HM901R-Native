#pragma once
#include <stdint.h>

// Radio notifications work independently of SYNC. Return the last valid
// input transition in this batch (0 unchanged, 1 stop, otherwise format).
// RepSOC is Q8.8 or negative when unavailable.
unsigned transport_poll(unsigned now_ms, int rep_soc);
void transport_disconnect(void);
int transport_busy(void);
unsigned transport_space(void);
int transport_event(const uint8_t *message, unsigned length);
void transport_reply(unsigned length);

// Complete, validated command windows in order, including the command byte.
// Only the last (offset+n == total) may trigger execution. Call transport_reply
// with the entire response size when ready, synchronously or in a later poll.
void api_command(const uint8_t *p, unsigned n, unsigned offset, unsigned total);
// The same result must remain readable for repairs, without re-execution.
// Read n <= 54 bytes, including command and status at offsets 0 and 1.
int api_read(uint8_t *p, unsigned offset, unsigned n);
// Release the draft or snapshot. Do not roll back an executed command.
void api_cancel(void);

struct TransportStats {
    uint32_t rx_bytes, tx_bytes, uart_errors, dropped;
    uint32_t invalid, checks, repairs, duplicates, events_lost;
};
extern volatile struct TransportStats transport_stats;

// The foreground fills one frame, then transfers ownership to UART2.
uint8_t *radio_output(void);
void radio_publish(unsigned length);
int radio_pending(void);
