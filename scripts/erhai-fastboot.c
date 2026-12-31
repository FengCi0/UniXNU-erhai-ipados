/* SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * erhai-fastboot.c — Lightweight chunked libusb Fastboot client for macOS 26/27 Apple Silicon.
 *
 * Bypasses Google platform-tools' legacy IOKit usb_osx.cpp backend, which calls
 * ClearPipeStallBothEnds() on open and issues large unchunked WritePipe() transfers that
 * stall Qualcomm SM8750 ABL Fastboot on macOS 26/27 (Google Issue #425995640 / e00002ed).
 *
 * Build on macOS (requires `brew install libusb`):
 *   clang -O2 -std=c11 -Wall -Wextra -Werror \
 *     -I"$(brew --prefix libusb)/include" \
 *     -L"$(brew --prefix libusb)/lib" -lusb-1.0 \
 *     scripts/erhai-fastboot.c -o build/erhai-fastboot
 *
 * Usage:
 *   erhai-fastboot [-s SERIAL] [-c CHUNK_BYTES] [-t TIMEOUT_MS] [--zlp] devices
 *   erhai-fastboot [-s SERIAL] getvar <name>
 *   erhai-fastboot [-s SERIAL] [-c 65536] boot <boot.img>
 *   erhai-fastboot [-s SERIAL] [-c 65536] [-S 268435456] flash <partition> <image>
 *   erhai-fastboot [-s SERIAL] reboot [bootloader]
 */

#if !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include <errno.h>
#include <inttypes.h>
#include <libusb-1.0/libusb.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#define FB_CLASS      0xFF
#define FB_SUBCLASS   0x42
#define FB_PROTOCOL   0x03

#define SPARSE_MAGIC      0xED26FF3Au
#define CHUNK_RAW         0xCAC1u
#define CHUNK_FILL        0xCAC2u
#define CHUNK_DONT_CARE   0xCAC3u
#define CHUNK_CRC32       0xCAC4u

typedef struct {
    libusb_device_handle *handle;
    int iface;
    uint8_t ep_in;
    uint8_t ep_out;
    uint16_t max_pkt_in;
    uint16_t max_pkt_out;
    int speed;
    char serial[128];
} fb_dev_t;

typedef struct {
    uint32_t magic;
    uint16_t major_version;
    uint16_t minor_version;
    uint16_t file_hdr_sz;
    uint16_t chunk_hdr_sz;
    uint32_t blk_sz;
    uint32_t total_blks;
    uint32_t total_chunks;
    uint32_t image_checksum;
} sparse_header_t;

typedef struct {
    uint16_t chunk_type;
    uint16_t reserved1;
    uint32_t chunk_sz;
    uint32_t total_sz;
} chunk_header_t;

static double now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static const char *speed_name(int speed) {
    switch (speed) {
    case LIBUSB_SPEED_LOW:        return "Low-Speed (1.5 Mbps)";
    case LIBUSB_SPEED_FULL:       return "Full-Speed (12 Mbps)";
    case LIBUSB_SPEED_HIGH:       return "High-Speed USB 2.0 (480 Mbps)";
    case LIBUSB_SPEED_SUPER:      return "SuperSpeed USB 3.0 (5 Gbps)";
    case LIBUSB_SPEED_SUPER_PLUS: return "SuperSpeed+ USB 3.1 (10 Gbps)";
    default:                      return "Unknown";
    }
}

static uint16_t rd_le16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void wr_le16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void wr_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static bool find_fastboot_iface(libusb_device *dev, int *iface_out,
                                uint8_t *ep_in_out, uint8_t *ep_out_out,
                                uint16_t *max_pkt_in_out, uint16_t *max_pkt_out_out) {
    struct libusb_config_descriptor *cfg = NULL;
    int rc = libusb_get_active_config_descriptor(dev, &cfg);
    if (rc != 0) {
        rc = libusb_get_config_descriptor(dev, 0, &cfg);
    }
    if (rc != 0 || !cfg) {
        return false;
    }
    bool found = false;
    for (uint8_t i = 0; i < cfg->bNumInterfaces && !found; i++) {
        const struct libusb_interface *intf = &cfg->interface[i];
        for (int a = 0; a < intf->num_altsetting && !found; a++) {
            const struct libusb_interface_descriptor *alt = &intf->altsetting[a];
            if (alt->bInterfaceClass != FB_CLASS ||
                alt->bInterfaceSubClass != FB_SUBCLASS ||
                alt->bInterfaceProtocol != FB_PROTOCOL) {
                continue;
            }
            uint8_t in_ep = 0, out_ep = 0;
            uint16_t in_mps = 512, out_mps = 512;
            for (uint8_t e = 0; e < alt->bNumEndpoints; e++) {
                const struct libusb_endpoint_descriptor *ep = &alt->endpoint[e];
                if ((ep->bmAttributes & LIBUSB_TRANSFER_TYPE_MASK) != LIBUSB_TRANSFER_TYPE_BULK) {
                    continue;
                }
                if (ep->bEndpointAddress & LIBUSB_ENDPOINT_IN) {
                    if (!in_ep) {
                        in_ep = ep->bEndpointAddress;
                        in_mps = ep->wMaxPacketSize ? ep->wMaxPacketSize : 512;
                    }
                } else {
                    if (!out_ep) {
                        out_ep = ep->bEndpointAddress;
                        out_mps = ep->wMaxPacketSize ? ep->wMaxPacketSize : 512;
                    }
                }
            }
            if (in_ep && out_ep) {
                *iface_out = alt->bInterfaceNumber;
                *ep_in_out = in_ep;
                *ep_out_out = out_ep;
                *max_pkt_in_out = in_mps;
                *max_pkt_out_out = out_mps;
                found = true;
            }
        }
    }
    libusb_free_config_descriptor(cfg);
    return found;
}

static int fb_list_or_open(libusb_context *ctx, const char *want_serial,
                           bool list_only, bool do_reset, fb_dev_t *out) {
    libusb_device **list = NULL;
    ssize_t cnt = libusb_get_device_list(ctx, &list);
    if (cnt < 0) {
        fprintf(stderr, "[ERROR] libusb_get_device_list failed: %s\n", libusb_error_name((int)cnt));
        return -1;
    }
    int matched = 0;
    for (ssize_t i = 0; i < cnt; i++) {
        libusb_device *dev = list[i];
        struct libusb_device_descriptor desc;
        if (libusb_get_device_descriptor(dev, &desc) != 0) {
            continue;
        }
        int iface = -1;
        uint8_t ep_in = 0, ep_out = 0;
        uint16_t in_mps = 512, out_mps = 512;
        if (!find_fastboot_iface(dev, &iface, &ep_in, &ep_out, &in_mps, &out_mps)) {
            continue;
        }
        libusb_device_handle *h = NULL;
        int rc = libusb_open(dev, &h);
        if (rc != 0) {
            fprintf(stderr, "[WARN] Found Fastboot USB %04x:%04x but libusb_open failed: %s\n",
                    desc.idVendor, desc.idProduct, libusb_error_name(rc));
            continue;
        }
        char serial[128] = {0};
        if (desc.iSerialNumber) {
            int n = libusb_get_string_descriptor_ascii(h, desc.iSerialNumber,
                                                       (unsigned char *)serial, sizeof(serial) - 1);
            if (n > 0) serial[n] = '\0';
        }
        int speed = libusb_get_device_speed(dev);
        if (list_only) {
            printf("%s\tfastboot\tvid=%04x pid=%04x iface=%d ep_in=0x%02x(mps=%u) ep_out=0x%02x(mps=%u) speed=\"%s\"\n",
                   serial[0] ? serial : "<no-serial>",
                   desc.idVendor, desc.idProduct, iface, ep_in, in_mps, ep_out, out_mps, speed_name(speed));
            matched++;
            libusb_close(h);
            continue;
        }
        if (want_serial && want_serial[0] && strcmp(serial, want_serial) != 0) {
            libusb_close(h);
            continue;
        }
        if (do_reset) {
            int rrc = libusb_reset_device(h);
            if (rrc != 0) {
                fprintf(stderr, "[WARN] libusb_reset_device returned %s\n", libusb_error_name(rrc));
            }
        }
        /* Intentionally DO NOT call libusb_clear_halt() on open (breaks macOS 26/27 + Qualcomm ABL). */
        rc = libusb_claim_interface(h, iface);
        if (rc != 0) {
            fprintf(stderr, "[ERROR] libusb_claim_interface(%d) failed: %s\n",
                    iface, libusb_error_name(rc));
            libusb_close(h);
            continue;
        }
        out->handle = h;
        out->iface = iface;
        out->ep_in = ep_in;
        out->ep_out = ep_out;
        out->max_pkt_in = in_mps;
        out->max_pkt_out = out_mps;
        out->speed = speed;
        snprintf(out->serial, sizeof(out->serial), "%s", serial);
        fprintf(stderr, "[USB] Opened %s (%04x:%04x) iface=%d ep_out=0x%02x(mps=%u) ep_in=0x%02x(mps=%u) speed=%s\n",
                out->serial[0] ? out->serial : "<no-serial>",
                desc.idVendor, desc.idProduct, iface, ep_out, out_mps, ep_in, in_mps, speed_name(speed));
        matched = 1;
        break;
    }
    libusb_free_device_list(list, 1);
    return matched;
}

static int fb_write_all(fb_dev_t *fb, const uint8_t *buf, size_t len,
                        size_t chunk_bytes, unsigned int timeout_ms,
                        bool progress, bool send_zlp) {
    size_t sent = 0;
    size_t last_log = 0;
    double t0 = now_sec();
    while (sent < len) {
        size_t want = len - sent;
        if (want > chunk_bytes) want = chunk_bytes;
        int xfer = 0;
        int rc = libusb_bulk_transfer(fb->handle, fb->ep_out,
                                      (unsigned char *)(buf + sent), (int)want,
                                      &xfer, timeout_ms);
        if (rc != 0) {
            fprintf(stderr, "\n[ERROR] bulk OUT failed at offset %zu / %zu bytes (chunk=%zu): %s (transferred=%d)\n",
                    sent, len, want, libusb_error_name(rc), xfer);
            return -1;
        }
        if (xfer <= 0) {
            fprintf(stderr, "\n[ERROR] bulk OUT zero progress at offset %zu / %zu bytes\n", sent, len);
            return -1;
        }
        sent += (size_t)xfer;
        if (progress && (sent - last_log >= (4u * 1024u * 1024u) || sent == len)) {
            double dt = now_sec() - t0;
            double mbs = dt > 0.0001 ? ((double)sent / (1024.0 * 1024.0)) / dt : 0.0;
            fprintf(stderr, "  sent %.2f / %.2f MiB (%.1f%%, %.1f MiB/s)\n",
                    (double)sent / (1024.0 * 1024.0), (double)len / (1024.0 * 1024.0),
                    (double)sent * 100.0 / (double)len, mbs);
            last_log = sent;
        }
    }
    if (send_zlp && len > 0 && (len % fb->max_pkt_out) == 0) {
        int xfer = 0;
        int rc = libusb_bulk_transfer(fb->handle, fb->ep_out, NULL, 0, &xfer, timeout_ms);
        if (rc != 0) {
            fprintf(stderr, "[WARN] ZLP write returned %s\n", libusb_error_name(rc));
        }
    }
    return 0;
}

typedef enum {
    FB_RESP_OKAY = 0,
    FB_RESP_DATA = 1,
    FB_RESP_FAIL = 2,
    FB_RESP_ERR  = -1,
} fb_resp_t;

static fb_resp_t fb_read_response(fb_dev_t *fb, unsigned int timeout_ms,
                                  char *payload_out, size_t payload_cap,
                                  uint32_t *data_len_out) {
    if (payload_out && payload_cap) payload_out[0] = '\0';
    if (data_len_out) *data_len_out = 0;
    int read_len = fb->max_pkt_in;
    if (read_len < 64) read_len = 512;
    if (read_len > 1024) read_len = 1024;
    for (;;) {
        unsigned char raw[1025];
        int xfer = 0;
        int rc = libusb_bulk_transfer(fb->handle, fb->ep_in, raw, read_len, &xfer, timeout_ms);
        if (rc != 0) {
            fprintf(stderr, "[ERROR] bulk IN failed (len=%d): %s (transferred=%d)\n",
                    read_len, libusb_error_name(rc), xfer);
            return FB_RESP_ERR;
        }
        if (xfer < 4) {
            fprintf(stderr, "[ERROR] short fastboot packet (%d bytes)\n", xfer);
            return FB_RESP_ERR;
        }
        raw[xfer] = '\0';
        const char *body = (const char *)(raw + 4);
        if (memcmp(raw, "INFO", 4) == 0) {
            printf("(bootloader) %s\n", body);
            fflush(stdout);
            continue;
        }
        if (memcmp(raw, "TEXT", 4) == 0) {
            printf("%s", body);
            fflush(stdout);
            continue;
        }
        if (memcmp(raw, "OKAY", 4) == 0) {
            if (payload_out && payload_cap) {
                snprintf(payload_out, payload_cap, "%s", body);
            }
            return FB_RESP_OKAY;
        }
        if (memcmp(raw, "DATA", 4) == 0) {
            if (data_len_out) {
                *data_len_out = (uint32_t)strtoul(body, NULL, 16);
            }
            if (payload_out && payload_cap) {
                snprintf(payload_out, payload_cap, "%s", body);
            }
            return FB_RESP_DATA;
        }
        if (memcmp(raw, "FAIL", 4) == 0) {
            fprintf(stderr, "[FAIL] remote: %s\n", body);
            if (payload_out && payload_cap) {
                snprintf(payload_out, payload_cap, "%s", body);
            }
            return FB_RESP_FAIL;
        }
        fprintf(stderr, "[ERROR] unexpected fastboot response: %.*s\n", xfer, (const char *)raw);
        return FB_RESP_ERR;
    }
}

static fb_resp_t fb_command(fb_dev_t *fb, const char *cmd, unsigned int timeout_ms,
                            char *payload_out, size_t payload_cap, uint32_t *data_len_out) {
    size_t n = strlen(cmd);
    if (fb_write_all(fb, (const uint8_t *)cmd, n, 512, timeout_ms, false, false) != 0) {
        return FB_RESP_ERR;
    }
    return fb_read_response(fb, timeout_ms, payload_out, payload_cap, data_len_out);
}

static int fb_download_buf(fb_dev_t *fb, const uint8_t *buf, uint32_t len,
                           size_t chunk_bytes, unsigned int timeout_ms, bool zlp) {
    char cmd[32];
    snprintf(cmd, sizeof(cmd), "download:%08x", len);
    uint32_t remote_len = 0;
    fb_resp_t r = fb_command(fb, cmd, timeout_ms, NULL, 0, &remote_len);
    if (r != FB_RESP_DATA || remote_len != len) {
        fprintf(stderr, "[ERROR] %s rejected (resp=%d, remote_len=0x%x)\n", cmd, r, remote_len);
        return -1;
    }
    double t0 = now_sec();
    fprintf(stderr, "Sending %u bytes (%.2f MiB, chunk=%zu B)...\n",
            len, (double)len / (1024.0 * 1024.0), chunk_bytes);
    if (fb_write_all(fb, buf, len, chunk_bytes, timeout_ms, true, zlp) != 0) {
        return -1;
    }
    char reply[256];
    r = fb_read_response(fb, timeout_ms > 30000 ? timeout_ms : 30000, reply, sizeof(reply), NULL);
    if (r != FB_RESP_OKAY) {
        fprintf(stderr, "[ERROR] download completion failed (resp=%d)\n", r);
        return -1;
    }
    fprintf(stderr, "OKAY [ %.3fs ]%s%s\n", now_sec() - t0, reply[0] ? " " : "", reply);
    return 0;
}

static uint8_t *slurp_file(const char *path, size_t *size_out) {
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        fprintf(stderr, "[ERROR] cannot open %s: %s\n", path, strerror(errno));
        return NULL;
    }
    struct stat st;
    if (fstat(fileno(fp), &st) != 0 || st.st_size <= 0) {
        fprintf(stderr, "[ERROR] invalid file size for %s\n", path);
        fclose(fp);
        return NULL;
    }
    size_t sz = (size_t)st.st_size;
    uint8_t *buf = (uint8_t *)malloc(sz);
    if (!buf) {
        fprintf(stderr, "[ERROR] out of memory allocating %zu bytes\n", sz);
        fclose(fp);
        return NULL;
    }
    size_t got = fread(buf, 1, sz, fp);
    fclose(fp);
    if (got != sz) {
        fprintf(stderr, "[ERROR] short read on %s (%zu/%zu)\n", path, got, sz);
        free(buf);
        return NULL;
    }
    *size_out = sz;
    return buf;
}

static int parse_sparse_header(const uint8_t hdr[28], sparse_header_t *out) {
    out->magic = rd_le32(hdr + 0);
    if (out->magic != SPARSE_MAGIC) return 0;
    out->major_version = rd_le16(hdr + 4);
    out->minor_version = rd_le16(hdr + 6);
    out->file_hdr_sz   = rd_le16(hdr + 8);
    out->chunk_hdr_sz  = rd_le16(hdr + 10);
    out->blk_sz        = rd_le32(hdr + 12);
    out->total_blks    = rd_le32(hdr + 16);
    out->total_chunks  = rd_le32(hdr + 20);
    out->image_checksum = rd_le32(hdr + 24);
    return (out->major_version == 1 && out->file_hdr_sz >= 28 && out->chunk_hdr_sz >= 12);
}

static void encode_sparse_header(uint8_t out[28], const sparse_header_t *h, uint32_t chunks) {
    wr_le32(out + 0, SPARSE_MAGIC);
    wr_le16(out + 4, 1);
    wr_le16(out + 6, 0);
    wr_le16(out + 8, 28);
    wr_le16(out + 10, 12);
    wr_le32(out + 12, h->blk_sz);
    wr_le32(out + 16, h->total_blks);
    wr_le32(out + 20, chunks);
    wr_le32(out + 24, 0);
}

static void encode_dont_care(uint8_t out[12], uint32_t blks) {
    wr_le16(out + 0, CHUNK_DONT_CARE);
    wr_le16(out + 2, 0);
    wr_le32(out + 4, blks);
    wr_le32(out + 8, 12);
}

static int fb_flash_sparse_file(fb_dev_t *fb, const char *part, const char *path,
                                size_t max_dl, size_t chunk_bytes,
                                unsigned int timeout_ms, bool zlp) {
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        fprintf(stderr, "[ERROR] cannot open %s: %s\n", path, strerror(errno));
        return -1;
    }
    uint8_t hdr_raw[28];
    if (fread(hdr_raw, 1, 28, fp) != 28) {
        fclose(fp);
        return -1;
    }
    sparse_header_t sh;
    if (!parse_sparse_header(hdr_raw, &sh)) {
        fclose(fp);
        return -1;
    }
    if (sh.file_hdr_sz > 28 && fseek(fp, (long)(sh.file_hdr_sz - 28), SEEK_CUR) != 0) {
        fclose(fp);
        return -1;
    }
    if (max_dl < 16u * 1024u * 1024u) {
        fprintf(stderr, "[ERROR] sparse max download too small (%zu)\n", max_dl);
        fclose(fp);
        return -1;
    }
    uint8_t *piece = (uint8_t *)malloc(max_dl);
    if (!piece) {
        fprintf(stderr, "[ERROR] failed to allocate sparse piece buffer (%zu bytes)\n", max_dl);
        fclose(fp);
        return -1;
    }

    char flash_cmd[96];
    snprintf(flash_cmd, sizeof(flash_cmd), "flash:%s", part);

    uint32_t cur_blk = 0;
    uint32_t piece_idx = 0;
    size_t piece_len = 28;
    uint32_t piece_chunks = 0;
    uint32_t piece_end_blk = 0;

    for (uint32_t c = 0; c < sh.total_chunks; c++) {
        uint8_t ch_raw[12];
        if (fread(ch_raw, 1, 12, fp) != 12) {
            fprintf(stderr, "[ERROR] truncated sparse chunk header #%u\n", c);
            free(piece);
            fclose(fp);
            return -1;
        }
        chunk_header_t ch;
        ch.chunk_type = rd_le16(ch_raw + 0);
        ch.reserved1  = rd_le16(ch_raw + 2);
        ch.chunk_sz   = rd_le32(ch_raw + 4);
        ch.total_sz   = rd_le32(ch_raw + 8);
        if (ch.total_sz < sh.chunk_hdr_sz) {
            fprintf(stderr, "[ERROR] invalid sparse chunk #%u total_sz=%u\n", c, ch.total_sz);
            free(piece);
            fclose(fp);
            return -1;
        }
        size_t data_sz = (size_t)(ch.total_sz - sh.chunk_hdr_sz);
        size_t out_chunk_sz = 12u + data_sz;
        if (sh.chunk_hdr_sz > 12 && fseek(fp, (long)(sh.chunk_hdr_sz - 12), SEEK_CUR) != 0) {
            free(piece);
            fclose(fp);
            return -1;
        }
        if (28u + 12u + out_chunk_sz + 12u > max_dl) {
            fprintf(stderr, "[ERROR] single sparse chunk (%zu B) exceeds -S limit (%zu B)\n",
                    out_chunk_sz, max_dl);
            free(piece);
            fclose(fp);
            return -1;
        }

        /* Flush current piece if adding this chunk (+ trailing DONT_CARE) would overflow max_dl. */
        if (piece_chunks > 0 && piece_len + out_chunk_sz + 12u > max_dl) {
            if (piece_end_blk < sh.total_blks) {
                encode_dont_care(piece + piece_len, sh.total_blks - piece_end_blk);
                piece_len += 12u;
                piece_chunks++;
            }
            encode_sparse_header(piece, &sh, piece_chunks);
            piece_idx++;
            fprintf(stderr, "==> Sparse piece #%u (blocks ..%u / %u, %zu bytes)\n",
                    piece_idx, piece_end_blk, sh.total_blks, piece_len);
            if (fb_download_buf(fb, piece, (uint32_t)piece_len, chunk_bytes, timeout_ms, zlp) != 0) {
                free(piece);
                fclose(fp);
                return -1;
            }
            char reply[256];
            if (fb_command(fb, flash_cmd, 120000, reply, sizeof(reply), NULL) != FB_RESP_OKAY) {
                free(piece);
                fclose(fp);
                return -1;
            }
            fprintf(stderr, "Writing '%s' piece #%u OKAY%s%s\n",
                    part, piece_idx, reply[0] ? " " : "", reply);
            piece_len = 28u;
            piece_chunks = 0;
        }

        if (piece_chunks == 0 && cur_blk > 0) {
            encode_dont_care(piece + piece_len, cur_blk);
            piece_len += 12u;
            piece_chunks++;
        }

        wr_le16(piece + piece_len + 0, ch.chunk_type);
        wr_le16(piece + piece_len + 2, 0);
        wr_le32(piece + piece_len + 4, ch.chunk_sz);
        wr_le32(piece + piece_len + 8, (uint32_t)out_chunk_sz);
        piece_len += 12u;
        if (data_sz > 0) {
            if (fread(piece + piece_len, 1, data_sz, fp) != data_sz) {
                fprintf(stderr, "[ERROR] truncated sparse chunk payload #%u\n", c);
                free(piece);
                fclose(fp);
                return -1;
            }
            piece_len += data_sz;
        }
        piece_chunks++;
        cur_blk += ch.chunk_sz;
        piece_end_blk = cur_blk;
    }

    if (piece_chunks > 0) {
        if (piece_end_blk < sh.total_blks) {
            encode_dont_care(piece + piece_len, sh.total_blks - piece_end_blk);
            piece_len += 12u;
            piece_chunks++;
        }
        encode_sparse_header(piece, &sh, piece_chunks);
        piece_idx++;
        fprintf(stderr, "==> Sparse piece #%u FINAL (blocks ..%u / %u, %zu bytes)\n",
                piece_idx, piece_end_blk, sh.total_blks, piece_len);
        if (fb_download_buf(fb, piece, (uint32_t)piece_len, chunk_bytes, timeout_ms, zlp) != 0) {
            free(piece);
            fclose(fp);
            return -1;
        }
        char reply[256];
        if (fb_command(fb, flash_cmd, 120000, reply, sizeof(reply), NULL) != FB_RESP_OKAY) {
            free(piece);
            fclose(fp);
            return -1;
        }
        fprintf(stderr, "Writing '%s' piece #%u FINAL OKAY%s%s\n",
                part, piece_idx, reply[0] ? " " : "", reply);
    }

    free(piece);
    fclose(fp);
    fprintf(stderr, "PASS: flashed sparse image to '%s' in %u piece(s)\n", part, piece_idx);
    return 0;
}

static void usage(const char *prog) {
    fprintf(stderr,
            "Usage: %s [options] <command> [args...]\n"
            "Options:\n"
            "  -s SERIAL       Target USB serial number\n"
            "  -c BYTES        Bulk OUT chunk size (default: 65536)\n"
            "  -t MS           Per-transfer USB timeout in ms (default: 10000)\n"
            "  -S BYTES        Max sparse download piece size (default: 268435456 = 256 MiB)\n"
            "  --probe         Send getvar:product in-session before download\n"
            "  --zlp           Send ZLP when download length is a multiple of wMaxPacketSize\n"
            "  --reset-device  Call libusb_reset_device before claiming interface\n"
            "Commands:\n"
            "  devices\n"
            "  getvar <name>\n"
            "  boot <boot.img>\n"
            "  flash <partition> <image>\n"
            "  reboot [bootloader]\n",
            prog);
}

int main(int argc, char **argv) {
    const char *serial = NULL;
    size_t chunk_bytes = 65536;
    unsigned int timeout_ms = 10000;
    size_t max_sparse = 256u * 1024u * 1024u;
    bool probe_first = false;
    bool zlp = false;
    bool do_reset = false;

    int i = 1;
    while (i < argc && argv[i][0] == '-') {
        if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) {
            serial = argv[++i];
        } else if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) {
            chunk_bytes = (size_t)strtoull(argv[++i], NULL, 0);
        } else if (strcmp(argv[i], "-t") == 0 && i + 1 < argc) {
            timeout_ms = (unsigned int)strtoul(argv[++i], NULL, 0);
        } else if (strcmp(argv[i], "-S") == 0 && i + 1 < argc) {
            max_sparse = (size_t)strtoull(argv[++i], NULL, 0);
        } else if (strcmp(argv[i], "--probe") == 0) {
            probe_first = true;
        } else if (strcmp(argv[i], "--zlp") == 0) {
            zlp = true;
        } else if (strcmp(argv[i], "--reset-device") == 0) {
            do_reset = true;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "[ERROR] unknown option: %s\n", argv[i]);
            usage(argv[0]);
            return 2;
        }
        i++;
    }
    if (i >= argc || chunk_bytes < 512) {
        usage(argv[0]);
        return 2;
    }
    const char *cmd = argv[i++];

    libusb_context *ctx = NULL;
    int rc = libusb_init(&ctx);
    if (rc != 0) {
        fprintf(stderr, "[ERROR] libusb_init failed: %s\n", libusb_error_name(rc));
        return 1;
    }

    if (strcmp(cmd, "devices") == 0) {
        int n = fb_list_or_open(ctx, NULL, true, false, NULL);
        libusb_exit(ctx);
        return n >= 0 ? 0 : 1;
    }

    fb_dev_t fb;
    memset(&fb, 0, sizeof(fb));
    if (fb_list_or_open(ctx, serial, false, do_reset, &fb) != 1) {
        fprintf(stderr, "[ERROR] no matching Fastboot device found\n");
        libusb_exit(ctx);
        return 1;
    }

    int ret = 1;
    if (probe_first && (strcmp(cmd, "boot") == 0 || strcmp(cmd, "flash") == 0)) {
        char preply[256];
        fprintf(stderr, "[PROBE] Sending getvar:product...\n");
        if (fb_command(&fb, "getvar:product", timeout_ms, preply, sizeof(preply), NULL) != FB_RESP_OKAY) {
            fprintf(stderr, "[ERROR] In-session getvar:product probe failed (unplug/replug USB or Restart Bootloader to exit any stuck download state)\n");
            goto out;
        }
        fprintf(stderr, "[PROBE] product = %s (OKAY)\n", preply);
    }
    if (strcmp(cmd, "getvar") == 0) {
        if (i >= argc) { usage(argv[0]); goto out; }
        char req[128], reply[256];
        snprintf(req, sizeof(req), "getvar:%s", argv[i]);
        if (fb_command(&fb, req, timeout_ms, reply, sizeof(reply), NULL) == FB_RESP_OKAY) {
            printf("%s: %s\n", argv[i], reply);
            ret = 0;
        }
    } else if (strcmp(cmd, "boot") == 0) {
        if (i >= argc) { usage(argv[0]); goto out; }
        size_t sz = 0;
        uint8_t *buf = slurp_file(argv[i], &sz);
        if (!buf) goto out;
        if (sz > UINT32_MAX) {
            fprintf(stderr, "[ERROR] boot image exceeds 4 GiB\n");
            free(buf);
            goto out;
        }
        if (fb_download_buf(&fb, buf, (uint32_t)sz, chunk_bytes, timeout_ms, zlp) == 0) {
            char reply[256];
            double t0 = now_sec();
            fprintf(stderr, "Booting...\n");
            if (fb_command(&fb, "boot", 30000, reply, sizeof(reply), NULL) == FB_RESP_OKAY) {
                fprintf(stderr, "Booting OKAY [ %.3fs ]%s%s\n",
                        now_sec() - t0, reply[0] ? " " : "", reply);
                ret = 0;
            }
        }
        free(buf);
    } else if (strcmp(cmd, "flash") == 0) {
        if (i + 1 >= argc) { usage(argv[0]); goto out; }
        const char *part = argv[i];
        const char *path = argv[i + 1];
        struct stat st;
        if (stat(path, &st) != 0 || st.st_size <= 0) {
            fprintf(stderr, "[ERROR] cannot stat %s\n", path);
            goto out;
        }
        FILE *probe = fopen(path, "rb");
        uint8_t hdr_raw[28] = {0};
        bool is_sparse = false;
        if (probe) {
            if (fread(hdr_raw, 1, 28, probe) == 28) {
                sparse_header_t sh;
                is_sparse = parse_sparse_header(hdr_raw, &sh) != 0;
            }
            fclose(probe);
        }
        if (is_sparse && (size_t)st.st_size > max_sparse) {
            if (fb_flash_sparse_file(&fb, part, path, max_sparse, chunk_bytes, timeout_ms, zlp) == 0) {
                ret = 0;
            }
        } else {
            size_t sz = 0;
            uint8_t *buf = slurp_file(path, &sz);
            if (!buf) goto out;
            if (sz > UINT32_MAX) {
                fprintf(stderr, "[ERROR] raw image exceeds 4 GiB (convert to Android sparse first)\n");
                free(buf);
                goto out;
            }
            if (fb_download_buf(&fb, buf, (uint32_t)sz, chunk_bytes, timeout_ms, zlp) == 0) {
                char flash_cmd[96], reply[256];
                snprintf(flash_cmd, sizeof(flash_cmd), "flash:%s", part);
                double t0 = now_sec();
                fprintf(stderr, "Writing '%s'...\n", part);
                if (fb_command(&fb, flash_cmd, 120000, reply, sizeof(reply), NULL) == FB_RESP_OKAY) {
                    fprintf(stderr, "Writing '%s' OKAY [ %.3fs ]%s%s\n",
                            part, now_sec() - t0, reply[0] ? " " : "", reply);
                    ret = 0;
                }
            }
            free(buf);
        }
    } else if (strcmp(cmd, "reboot") == 0) {
        const char *wire = (i < argc && strcmp(argv[i], "bootloader") == 0) ? "reboot-bootloader" : "reboot";
        char reply[256];
        if (fb_command(&fb, wire, timeout_ms, reply, sizeof(reply), NULL) == FB_RESP_OKAY) {
            fprintf(stderr, "%s OKAY\n", wire);
            ret = 0;
        }
    } else {
        fprintf(stderr, "[ERROR] unknown command: %s\n", cmd);
        usage(argv[0]);
    }

out:
    libusb_release_interface(fb.handle, fb.iface);
    libusb_close(fb.handle);
    libusb_exit(ctx);
    return ret;
}
