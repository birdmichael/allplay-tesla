/* From DashPlay (GPL-3.0), see NOTICE.md. */
#include "ncm_codec.h"

#include <ctype.h>
#include <string.h>

static inline uint16_t read_le16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline void write_le16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
}

int parse_carplay_descriptors(const uint8_t *raw, size_t len, carplay_usb_layout_t *out) {
    memset(out, 0, sizeof(*out));
    int config = -1;
    int cur_if = -1;
    int cur_alt = -1;
    int cur_cls = -1;
    int cur_sub = -1;

    int in_ncm = 0;
    ncm_function_t cur_ncm;
    int has_data_if = 0;
    int has_in = 0;
    int has_out = 0;

    size_t off = 0;
    while (off + 2 <= len) {
        uint8_t dlen = raw[off];
        uint8_t dtype = raw[off + 1];
        if (dlen < 2 || off + dlen > len) break;
        const uint8_t *d = raw + off;

        if (dtype == 2 && dlen >= 6) {
            config = d[5];
            in_ncm = 0;
            cur_if = -1;
        } else if (config == CARPLAY_CONFIGURATION && dtype == 4 && dlen >= 9) {
            cur_if = d[2];
            cur_alt = d[3];
            cur_cls = d[5];
            cur_sub = d[6];
            if (cur_cls == 0x02 && cur_sub == 0x0d) {
                memset(&cur_ncm, 0, sizeof(cur_ncm));
                cur_ncm.control_if = (uint8_t)cur_if;
                in_ncm = 1;
                has_data_if = 0;
                has_in = 0;
                has_out = 0;
            } else if (cur_cls == 0xff && cur_sub == 0xfe && !out->has_mux) {
                out->mux_if = (uint8_t)cur_if;
                out->has_mux = 1;
            }
        } else if (config == CARPLAY_CONFIGURATION && dtype == 0x24 && in_ncm && dlen >= 4) {
            if (d[2] == 0x06 && dlen >= 5) {
                cur_ncm.data_if = d[4];
                has_data_if = 1;
            } else if (d[2] == 0x0f && dlen >= 4) {
                cur_ncm.mac_str_idx = d[3];
            }
        } else if (config == CARPLAY_CONFIGURATION && dtype == 5 && dlen >= 7) {
            uint8_t ep = d[2];
            uint8_t attr = d[3] & 0x03u;
            if (cur_cls == 0xff && cur_sub == 0xfe && out->has_mux && cur_if == out->mux_if && attr == 2) {
                if (ep & 0x80u) out->mux_in_ep = ep;
                else out->mux_out_ep = ep;
            } else if (in_ncm && cur_if == cur_ncm.control_if) {
                if ((ep & 0x80u) && attr == 3) {
                    cur_ncm.status_ep = ep;
                }
            } else if (in_ncm && has_data_if && cur_if == cur_ncm.data_if && cur_alt == 1 && attr == 2) {
                if (ep & 0x80u) {
                    cur_ncm.in_ep = ep;
                    has_in = 1;
                } else {
                    cur_ncm.out_ep = ep;
                    has_out = 1;
                }
                if (has_in && has_out) {
                    if (out->ncm_count < MAX_NCM_FUNCTIONS) {
                        out->ncm[out->ncm_count++] = cur_ncm;
                    }
                    in_ncm = 0;
                }
            }
        }
        off += dlen;
    }

    if (!out->has_mux || !out->mux_in_ep || !out->mux_out_ep || out->ncm_count == 0) {
        return -1;
    }
    return 0;
}

int ntb16_parse(const uint8_t *block, size_t len, ntb_frame_cb cb, void *ctx) {
    if (len < 12 || memcmp(block, "NCMH", 4) != 0) return 0;
    size_t block_len = read_le16(block + 8);
    if (block_len == 0 || block_len > len) block_len = len;
    size_t ndp = read_le16(block + 10);
    int emitted = 0;
    int seen = 0;

    while (ndp >= 12 && ndp + 8 < block_len && seen < 16) {
        seen++;
        if (memcmp(block + ndp, "NCM", 3) != 0) break;
        size_t table_len = read_le16(block + ndp + 4);
        size_t next_ndp = read_le16(block + ndp + 6);
        size_t table_end = ndp + table_len;
        if (table_end > block_len) table_end = block_len;
        for (size_t entry = ndp + 8; entry + 4 <= table_end; entry += 4) {
            size_t index = read_le16(block + entry);
            size_t size = read_le16(block + entry + 2);
            if (index == 0 || size == 0) break;
            if (index + size <= block_len) {
                cb(block + index, size, ctx);
                emitted++;
            }
        }
        ndp = next_ndp;
    }
    return emitted;
}

size_t ntb16_build_single(uint8_t *out, size_t out_cap, const uint8_t *frame, size_t frame_len, uint16_t sequence) {
    if (frame_len == 0 || frame_len > 65000) return 0;
    size_t total = 32 + frame_len;
    size_t pad = (total % 512 == 0) ? 1 : 0;
    total += pad;
    if (total > out_cap || total > 65535) return 0;

    /* NTH16 (12 bytes) */
    memcpy(out, "NCMH", 4);
    write_le16(out + 4, 12);
    write_le16(out + 6, sequence);
    write_le16(out + 8, (uint16_t)total);
    write_le16(out + 10, 12);

    /* NDP16 (16 bytes at offset 12) */
    memcpy(out + 12, "NCM0", 4);
    write_le16(out + 16, 16);
    write_le16(out + 18, 0);
    write_le16(out + 20, 32);
    write_le16(out + 22, (uint16_t)frame_len);
    write_le16(out + 24, 0);
    write_le16(out + 26, 0);

    /* 4-byte alignment padding before offset 32 */
    memset(out + 28, 0, 4);
    memcpy(out + 32, frame, frame_len);
    if (pad) out[32 + frame_len] = 0;
    return total;
}

int format_utf16le_mac(const uint8_t *desc, size_t desc_len, char out[18]) {
    if (desc_len < 2) return -1;
    size_t slen = desc[0];
    if (slen > desc_len || slen < 2 + 24) return -1;
    char hex[12];
    for (int i = 0; i < 12; i++) {
        uint8_t lo = desc[2 + i * 2];
        uint8_t hi = desc[2 + i * 2 + 1];
        if (hi != 0 || !isxdigit(lo)) return -1;
        hex[i] = (char)tolower(lo);
    }
    int pos = 0;
    for (int i = 0; i < 6; i++) {
        if (i > 0) out[pos++] = ':';
        out[pos++] = hex[i * 2];
        out[pos++] = hex[i * 2 + 1];
    }
    out[pos] = '\0';
    return 0;
}
