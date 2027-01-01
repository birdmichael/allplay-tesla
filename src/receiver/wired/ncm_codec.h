/* From DashPlay (GPL-3.0), see NOTICE.md. */
#ifndef CARPLAY_NCM_CODEC_H
#define CARPLAY_NCM_CODEC_H

#include <stddef.h>
#include <stdint.h>

#define CARPLAY_CONFIGURATION 6
#define MAX_NCM_FUNCTIONS 4
#define USBMUX_READ_CHUNK 16384
#define NCM_READ_CHUNK 65536
#define USBMUX_FRAME_MAX (1u << 20)

typedef struct {
    uint8_t control_if;
    uint8_t data_if;
    uint8_t mac_str_idx;
    uint8_t in_ep;
    uint8_t out_ep;
    uint8_t status_ep; /* 0 if absent */
} ncm_function_t;

typedef struct {
    int has_mux;
    uint8_t mux_if;
    uint8_t mux_in_ep;
    uint8_t mux_out_ep;
    int ncm_count;
    ncm_function_t ncm[MAX_NCM_FUNCTIONS];
} carplay_usb_layout_t;

typedef void (*ntb_frame_cb)(const uint8_t *frame, size_t len, void *ctx);

/* Parse raw sysfs USB descriptors for CarPlay configuration (6): USBMUX + CDC NCM functions. */
int parse_carplay_descriptors(const uint8_t *raw, size_t len, carplay_usb_layout_t *out);

/* Iterate Ethernet frames contained in an NTB16 transfer block. Returns number of frames emitted. */
int ntb16_parse(const uint8_t *block, size_t len, ntb_frame_cb cb, void *ctx);

/* Build an NTB16 block containing a single Ethernet frame (8-byte aligned at offset 32, avoiding 512-byte ZLP).
 * Returns total block length in bytes, or 0 if out_cap is too small. */
size_t ntb16_build_single(uint8_t *out, size_t out_cap, const uint8_t *frame, size_t frame_len, uint16_t sequence);

/* Format a USB string descriptor (UTF-16LE 12-hex-digit MAC) into "aa:bb:cc:dd:ee:ff" (18 bytes incl NUL).
 * Returns 0 on success, -1 on invalid descriptor. */
int format_utf16le_mac(const uint8_t *desc, size_t desc_len, char out[18]);

#endif
