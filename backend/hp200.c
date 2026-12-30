/* SANE backend for the HP ScanJet 200 (USB 03f0:1c05).
 *
 * The scanner is a Genesys GL843U2/GL848+ with a GL847-style vendor control
 * request protocol.  Initialisation sequences and register defaults were
 * reconstructed from reverse engineering hpgt200.dll and the USB protocol
 * implementation in kropochev/scanjet200 (MIT).
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by the Free
 * Software Foundation; either version 2 of the License, or (at your option)
 * any later version.
 */

#include "../include/sane/config.h"

#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <libusb.h>

#include "../include/sane/sane.h"
#include "../include/sane/saneopts.h"
#include "../include/sane/sanei_backend.h"

#include "hp200_data.h"

#define HP200_VENDOR_ID   0x03f0
#define HP200_PRODUCT_ID  0x1c05

#define HP200_BED_WIDTH_MM   218.0
#define HP200_BED_HEIGHT_MM  297.0
#define HP200_USB_TIMEOUT_MS 5000

#define HP200_EP_BULK_IN   0x81
#define HP200_EP_BULK_OUT  0x02

#define HP200_NOPT 8

enum {
    OPT_NUM_OPTIONS = 0,
    OPT_MODE,
    OPT_RESOLUTION,
    OPT_TL_X,
    OPT_TL_Y,
    OPT_BR_X,
    OPT_BR_Y,
    OPT_CALIBRATE
};

typedef struct {
    int dpi;
    const Hp200Op *ops;
    size_t nops;
    const uint8_t *blob;
    size_t blob_len;
    uint32_t samples_per_line;
    uint32_t page_lines;
    uint32_t feed_lines;
    uint32_t chunk_bytes;
} Hp200Pass;

static const Hp200Pass hp200_passes[] = {
    { 300, hp200_ops_300, HP200_OPS_300_LEN, hp200_blob_300, HP200_BLOB_300_LEN,
      2580, 10524, 543, 196080 },
    { 600, hp200_ops_600, HP200_OPS_600_LEN, hp200_blob_600, HP200_BLOB_600_LEN,
      5160, 21048, 489, 1042320 },
    { 1200, hp200_ops_1200, HP200_OPS_1200_LEN, hp200_blob_1200, HP200_BLOB_1200_LEN,
      10320, 42096, 552, 1032000 },
    { 2400, hp200_ops_2400, HP200_OPS_2400_LEN, hp200_blob_2400, HP200_BLOB_2400_LEN,
      20640, 84168, 552, 1032000 },
};

#define HP200_NPASSES ((int)(sizeof(hp200_passes) / sizeof(hp200_passes[0])))

static const SANE_Word hp200_resolutions[] = {
    8, 75, 100, 150, 200, 300, 600, 1200, 2400
};

static const SANE_String_Const hp200_modes[] = {
    "Color", "Gray", NULL
};

static const SANE_Range hp200_x_range = {
    0, SANE_FIX(HP200_BED_WIDTH_MM), 0
};

static const SANE_Range hp200_y_range = {
    0, SANE_FIX(HP200_BED_HEIGHT_MM), 0
};

typedef struct {
    const Hp200Pass *pass;
    int scale;
    uint32_t samples_per_line;
    uint32_t crop_start;
    uint32_t crop_end;
    uint32_t out_w;
    uint32_t out_h;
    uint32_t skip_raw;
    uint32_t capture_rows;
    uint64_t total_bytes;
} Hp200Geometry;

typedef struct {
    int loaded;
    int valid;
    uint32_t width;
    uint16_t target;
    uint16_t dark_level;
    uint16_t *white;
    uint16_t *dark;
    int32_t *corr_dark;
    uint32_t *corr_gain;
} Hp200Shading;

typedef struct {
    libusb_device_handle *dev;
    int interface_claimed;

    char mode[16];
    SANE_Word resolution;
    SANE_Word geo[4];

    SANE_Parameters params;

    int active;
    int cancelled;
    int eof;

    Hp200Geometry geo_now;
    FILE *rawfp;
    uint8_t *chunkbuf;
    uint8_t *planes;
    uint32_t *acc;
    uint8_t *rowbuf;
    size_t rowbuf_len;
    size_t rowbuf_pos;
    size_t rowbuf_size;
    uint32_t out_row;
    uint8_t lut[65536];

    Hp200Shading shading[HP200_NPASSES];
} Hp200_Session;

static SANE_Option_Descriptor hp200_opts[HP200_NOPT];
static SANE_Device hp200_device = {
    "usb", "Hewlett-Packard", "ScanJet 200", "flatbed scanner"
};
static const SANE_Device *hp200_device_list[] = { &hp200_device, NULL };
static const SANE_Device *hp200_no_devices[] = { NULL };

static libusb_context *hp200_usb_ctx = NULL;
static int hp200_initialized = 0;
static Hp200_Session *hp200_open_session = NULL;

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static int hp200_init_usb(void)
{
    if (hp200_usb_ctx)
        return 0;
    if (libusb_init(&hp200_usb_ctx) != 0) {
        hp200_usb_ctx = NULL;
        return -1;
    }
    return 0;
}

static int hp200_device_present(void)
{
    libusb_device **list = NULL;
    ssize_t n, i;
    int found = 0;

    if (hp200_init_usb() < 0)
        return 0;

    n = libusb_get_device_list(hp200_usb_ctx, &list);
    if (n < 0)
        return 0;

    for (i = 0; i < n; i++) {
        struct libusb_device_descriptor desc;
        if (libusb_get_device_descriptor(list[i], &desc) != 0)
            continue;
        if (desc.idVendor == HP200_VENDOR_ID && desc.idProduct == HP200_PRODUCT_ID) {
            found = 1;
            break;
        }
    }
    libusb_free_device_list(list, 1);
    return found;
}

/* ------------------------------------------------------------------ */
/* USB transport                                                       */
/* ------------------------------------------------------------------ */

static int ctrl_out(libusb_device_handle *dev, uint8_t req, uint16_t value,
                    uint16_t index, const void *data, uint16_t len)
{
    int rc = libusb_control_transfer(dev,
                                     LIBUSB_ENDPOINT_OUT |
                                     LIBUSB_REQUEST_TYPE_VENDOR |
                                     LIBUSB_RECIPIENT_DEVICE,
                                     req, value, index, (unsigned char *)data,
                                     len, HP200_USB_TIMEOUT_MS);
    if (rc < 0) {
        DBG(2, "hp200: control OUT req 0x%02x value 0x%04x index 0x%04x failed: %s\n",
            req, value, index, libusb_error_name(rc));
        return -1;
    }
    if (rc != (int)len) {
        DBG(2, "hp200: short control OUT req 0x%02x value 0x%04x (%d/%u)\n",
            req, value, rc, len);
        return -1;
    }
    return 0;
}

static int ctrl_in(libusb_device_handle *dev, uint8_t req, uint16_t value,
                   uint16_t index, void *data, uint16_t len)
{
    int rc = libusb_control_transfer(dev,
                                     LIBUSB_ENDPOINT_IN |
                                     LIBUSB_REQUEST_TYPE_VENDOR |
                                     LIBUSB_RECIPIENT_DEVICE,
                                     req, value, index, (unsigned char *)data,
                                     len, HP200_USB_TIMEOUT_MS);
    return rc;
}

static int bulk_out(libusb_device_handle *dev, const uint8_t *data, size_t len)
{
    size_t done = 0;
    while (done < len) {
        int xfer = 0;
        int rc = libusb_bulk_transfer(dev, HP200_EP_BULK_OUT,
                                      (unsigned char *)(data + done),
                                      (int)(len - done), &xfer,
                                      HP200_USB_TIMEOUT_MS);
        if (rc != 0 || xfer <= 0) {
            DBG(2, "hp200: bulk OUT failed: %s (%d/%zu)\n",
                libusb_error_name(rc), xfer, len);
            return -1;
        }
        done += (size_t)xfer;
    }
    return 0;
}

static int write_reg(libusb_device_handle *dev, uint16_t addr, uint8_t value)
{
    uint8_t data[2];
    uint16_t usb_value = 0x83 | (addr > 0xff ? 0x100 : 0);
    data[0] = (uint8_t)(addr & 0xff);
    data[1] = value;
    return ctrl_out(dev, 0x04, usb_value, 0, data, 2);
}

static int read_reg(libusb_device_handle *dev, uint16_t addr, uint8_t *value)
{
    uint8_t data[2] = { 0, 0 };
    uint16_t usb_value = 0x8e | (addr > 0xff ? 0x100 : 0);
    uint16_t index = (uint16_t)(0x22 + ((addr & 0xff) << 8));
    int rc = ctrl_in(dev, 0x04, usb_value, index, data, 2);
    if (rc != 2 || data[1] != 0x55) {
        DBG(2, "hp200: register 0x%04x read failed rc=%d status=0x%02x\n",
            addr, rc, data[1]);
        return -1;
    }
    *value = data[0];
    return 0;
}

static int write_0x8c(libusb_device_handle *dev, uint8_t index,
                      const uint8_t *data, uint8_t len)
{
    return ctrl_out(dev, 0x0c, 0x8c, index, data, len);
}

static int write_ahb(libusb_device_handle *dev, uint32_t addr,
                     const uint8_t *data, uint32_t len)
{
    uint8_t hdr[8];
    hdr[0] = (uint8_t)(addr & 0xff);
    hdr[1] = (uint8_t)((addr >> 8) & 0xff);
    hdr[2] = (uint8_t)((addr >> 16) & 0xff);
    hdr[3] = (uint8_t)((addr >> 24) & 0xff);
    hdr[4] = (uint8_t)(len & 0xff);
    hdr[5] = (uint8_t)((len >> 8) & 0xff);
    hdr[6] = (uint8_t)((len >> 16) & 0xff);
    hdr[7] = (uint8_t)((len >> 24) & 0xff);
    if (ctrl_out(dev, 0x04, 0x82, 0x01, hdr, 8) < 0)
        return -1;
    return bulk_out(dev, data, len);
}

static int begin_bulk_read(libusb_device_handle *dev, uint32_t size)
{
    uint8_t hdr[8];
    hdr[0] = 0x00;
    hdr[1] = 0x00;
    hdr[2] = 0x00;
    hdr[3] = 0x10;
    hdr[4] = (uint8_t)(size & 0xff);
    hdr[5] = (uint8_t)((size >> 8) & 0xff);
    hdr[6] = (uint8_t)((size >> 16) & 0xff);
    hdr[7] = (uint8_t)((size >> 24) & 0xff);
    return ctrl_out(dev, 0x04, 0x82, 0x00, hdr, 8);
}

/* ------------------------------------------------------------------ */
/* Initialisation and capture                                          */
/* ------------------------------------------------------------------ */

static int send_gamma(libusb_device_handle *dev)
{
    uint8_t table[512];
    int i, ch;
    for (i = 0; i < 256; i++) {
        table[i * 2] = (uint8_t)i;
        table[i * 2 + 1] = 0;
    }
    for (ch = 0; ch < 3; ch++) {
        if (write_ahb(dev, 0x01000000u + 0x200u * (uint32_t)ch,
                      table, sizeof(table)) < 0)
            return -1;
    }
    if (write_reg(dev, 0xbd, 0x00) < 0 || write_reg(dev, 0xbe, 0x07) < 0)
        return -1;
    return 0;
}

static int send_slope_tables(libusb_device_handle *dev)
{
    const uint8_t *slope = hp200_slope_table;
    const uint32_t len = (uint32_t)sizeof(hp200_slope_table);

    if (write_reg(dev, 0xa0, 0x08) < 0 || write_reg(dev, 0x3c, 0x0a) < 0)
        return -1;
    if (write_ahb(dev, 0x10000000u + 0x4000u * 0, slope, len) < 0 ||
        write_reg(dev, 0xa4, 0x00) < 0)
        return -1;
    if (write_ahb(dev, 0x10000000u + 0x4000u * 1, slope, len) < 0 ||
        write_reg(dev, 0xaa, 0x00) < 0)
        return -1;
    if (write_ahb(dev, 0x10000000u + 0x4000u * 2, slope, len) < 0 ||
        write_reg(dev, 0xac, 0x00) < 0)
        return -1;
    if (write_reg(dev, 0xa0, 0x00) < 0 || write_reg(dev, 0x3c, 0xaa) < 0)
        return -1;
    if (write_ahb(dev, 0x10000000u + 0x4000u * 3, slope, len) < 0 ||
        write_reg(dev, 0xae, 0x00) < 0)
        return -1;
    if (write_ahb(dev, 0x10000000u + 0x4000u * 4, slope, len) < 0 ||
        write_reg(dev, 0xb0, 0x00) < 0)
        return -1;
    return 0;
}

static int hp200_boot(libusb_device_handle *dev)
{
    size_t i;
    static const uint8_t d10[1] = { 0x0b };
    static const uint8_t d13[1] = { 0x0b };
    static const uint8_t d17[2] = { 0x8b, 0x09 };

    for (i = 0; i < sizeof(hp200_boot_regs) / sizeof(hp200_boot_regs[0]); i++) {
        if (write_reg(dev, hp200_boot_regs[i].addr, hp200_boot_regs[i].value) < 0)
            return -1;
    }
    if (write_0x8c(dev, 0x10, d10, sizeof(d10)) < 0 ||
        write_0x8c(dev, 0x13, d13, sizeof(d13)) < 0 ||
        write_0x8c(dev, 0x17, d17, sizeof(d17)) < 0)
        return -1;
    if (send_gamma(dev) < 0)
        return -1;
    if (send_slope_tables(dev) < 0)
        return -1;
    return 0;
}

static int wait_for_image_data(libusb_device_handle *dev, uint64_t timeout_ms)
{
    uint64_t deadline = now_ms() + timeout_ms;
    uint8_t status = 0, last = 0;

    do {
        if (read_reg(dev, 0x0100, &status) == 0) {
            last = status;
            if ((status & 0x01) && !(status & 0x80))
                return 0;
        }
        usleep(5000);
    } while (now_ms() < deadline);

    DBG(2, "hp200: timeout waiting for image data (0x100=0x%02x)\n", last);
    return -1;
}

static int wait_for_home(libusb_device_handle *dev, uint64_t timeout_ms)
{
    uint64_t deadline = now_ms() + timeout_ms;
    uint8_t status = 0;

    do {
        if (read_reg(dev, 0x0101, &status) == 0) {
            if ((status & 0x08) && !(status & 0x01))
                return 0;
        }
        usleep(20000);
    } while (now_ms() < deadline);
    DBG(2, "hp200: carriage did not reach home (0x101=0x%02x)\n", status);
    return -1;
}

static void hp200_park(libusb_device_handle *dev)
{
    int i;
    for (i = 0; i < 2; i++) {
        write_reg(dev, 0x0a, 0x40);
        write_reg(dev, 0x01, 0xc0);
    }
    if (wait_for_home(dev, 60000) < 0)
        DBG(1, "hp200: warning: carriage did not report home after parking\n");
}

static int patch_reg_24(uint8_t *blob, const Hp200Op *op, uint8_t base,
                        uint32_t value)
{
    uint32_t j;
    int found = 0;
    for (j = op->off; j + 1 < op->off + op->len; j += 2) {
        uint8_t reg = blob[j];
        if (reg >= base && reg < base + 3) {
            blob[j + 1] = (uint8_t)((value >> (8 * (base + 2 - reg))) & 0xff);
            found |= 1 << (reg - base);
        }
    }
    return found == 7 ? 0 : -1;
}

static int prepare_program(const Hp200Pass *pass, uint32_t line_count,
                           uint32_t feed_lines, int lamp_off,
                           uint8_t **blob_out, size_t *start_index)
{
    uint8_t *blob = NULL;
    size_t i, start = SIZE_MAX, line_op = SIZE_MAX, feed_op = SIZE_MAX;

    for (i = 0; i < pass->nops; i++) {
        const Hp200Op *op = &pass->ops[i];
        uint32_t j;
        if (op->kind != HP200_OP_CO || op->req != 0x04 || op->value != 0x83)
            continue;
        for (j = op->off; j + 1 < op->off + op->len; j += 2) {
            uint8_t reg = pass->blob[j];
            if (reg == 0x25)
                line_op = i;
            if (reg == 0x3d)
                feed_op = i;
            if (op->len == 2 && pass->blob[j] == 0x0f &&
                pass->blob[j + 1] == 0xff && start == SIZE_MAX)
                start = i;
        }
    }
    if (start == SIZE_MAX || line_op == SIZE_MAX || feed_op == SIZE_MAX) {
        DBG(0, "hp200: captured init sequence is missing geometry writes\n");
        return -1;
    }

    blob = malloc(pass->blob_len);
    if (!blob)
        return -1;
    memcpy(blob, pass->blob, pass->blob_len);

    if (patch_reg_24(blob, &pass->ops[line_op], 0x25, line_count) < 0 ||
        patch_reg_24(blob, &pass->ops[feed_op], 0x3d, feed_lines) < 0) {
        DBG(0, "hp200: failed to patch init geometry\n");
        free(blob);
        return -1;
    }

    if (lamp_off) {
        /* LAMPPWR (register 0x03 bit 4) off keeps the CIS LEDs dark for
         * the whole pass; the frame records the per-column black level. */
        for (i = 0; i <= start; i++) {
            const Hp200Op *op = &pass->ops[i];
            uint32_t j;
            if (op->kind != HP200_OP_CO || op->req != 0x04 ||
                op->value != 0x83)
                continue;
            for (j = op->off; j + 1 < op->off + op->len; j += 2) {
                if (blob[j] == 0x03)
                    blob[j + 1] = (uint8_t)(blob[j + 1] & ~0x10u);
            }
        }
    }

    *blob_out = blob;
    *start_index = start;
    return 0;
}

static int replay_program(libusb_device_handle *dev, const Hp200Pass *pass,
                          const uint8_t *blob, size_t start_index)
{
    uint8_t *drain = malloc(65536);
    size_t i;
    int result = 0;

    if (!drain)
        return -1;

    for (i = 0; i <= start_index; i++) {
        const Hp200Op *op = &pass->ops[i];
        if (op->kind == HP200_OP_CO) {
            if (op->req != 0x04 && op->req != 0x0c)
                continue;
            if (ctrl_out(dev, op->req, op->value, op->index,
                         blob + op->off, (uint16_t)op->len) < 0) {
                DBG(1, "hp200: replay op %zu failed (req=0x%02x value=0x%04x "
                    "index=0x%04x len=%u)\n", i, op->req, op->value,
                    op->index, op->len);
                result = -1;
                break;
            }
        } else if (op->kind == HP200_OP_CI) {
            if (op->req != 0x04 && op->req != 0x0c)
                continue;
            /* These are status/data drains; timeouts are expected and ignored. */
            ctrl_in(dev, op->req, op->value, op->index, drain,
                    (uint16_t)(op->len < 65536 ? op->len : 65535));
        } else if (op->kind == HP200_OP_BO) {
            if (bulk_out(dev, blob + op->off, op->len) < 0) {
                result = -1;
                break;
            }
        } else if (op->kind == HP200_OP_BI) {
            int xfer = 0;
            uint32_t len = op->len < 65536 ? op->len : 65536;
            /* Drain AHB replies; failure/timeout is harmless. */
            libusb_bulk_transfer(dev, HP200_EP_BULK_IN, drain, (int)len,
                                 &xfer, 2000);
        }
        usleep(1000);
    }
    free(drain);
    return result;
}

static int pass_index(const Hp200Pass *pass)
{
    return (int)(pass - hp200_passes);
}

static void choose_pass(SANE_Word resolution, const Hp200Pass **pass_out,
                        int *scale_out)
{
    int i;
    for (i = 0; i < HP200_NPASSES; i++) {
        if (hp200_passes[i].dpi % (int)resolution == 0) {
            int scale = hp200_passes[i].dpi / (int)resolution;
            if (scale <= 8) {
                *pass_out = &hp200_passes[i];
                *scale_out = scale;
                return;
            }
        }
    }
    *pass_out = &hp200_passes[0];
    *scale_out = 1;
}

static void free_shading(Hp200Shading *sh)
{
    free(sh->white);
    free(sh->dark);
    free(sh->corr_dark);
    free(sh->corr_gain);
    memset(sh, 0, sizeof(*sh));
}

static int build_shading_correction(Hp200Shading *sh, uint32_t width)
{
    size_t count = (size_t)width * 3u;
    size_t i;
    int64_t base = sh->dark_level;
    int64_t span = (int64_t)sh->target - base;

    free(sh->corr_dark);
    free(sh->corr_gain);
    sh->corr_dark = malloc(count * sizeof(int32_t));
    sh->corr_gain = malloc(count * sizeof(uint32_t));
    if (!sh->corr_dark || !sh->corr_gain) {
        free(sh->corr_dark);
        free(sh->corr_gain);
        sh->corr_dark = NULL;
        sh->corr_gain = NULL;
        return -1;
    }
    for (i = 0; i < count; i++) {
        int64_t black = sh->dark ? sh->dark[i] : 0;
        int64_t white = sh->white ? (int64_t)sh->white[i] - black : 0;
        if (sh->white && white > 256 && span > 0) {
            sh->corr_dark[i] = (int32_t)black;
            sh->corr_gain[i] = (uint32_t)((span << 16) / white);
        } else {
            sh->corr_dark[i] = (int32_t)base;
            sh->corr_gain[i] = 1u << 16;
        }
    }
    sh->width = width;
    sh->valid = 1;
    return 0;
}

static int make_dirs(const char *path)
{
    char *tmp = strdup(path);
    char *p;

    if (!tmp)
        return -1;
    for (p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
                free(tmp);
                return -1;
            }
            *p = '/';
        }
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
        free(tmp);
        return -1;
    }
    free(tmp);
    return 0;
}

static char *shading_directory(void)
{
    const char *env = getenv("SANE_HP200_SHADING_DIR");
    const char *xdg;
    const char *home;
    size_t len;
    char *out;

    if (env && env[0])
        return strdup(env);
    xdg = getenv("XDG_CONFIG_HOME");
    if (xdg && xdg[0]) {
        len = strlen(xdg) + sizeof("/sane/hp200");
        out = malloc(len);
        if (out)
            snprintf(out, len, "%s/sane/hp200", xdg);
        return out;
    }
    home = getenv("HOME");
    if (!home || !home[0])
        home = ".";
    len = strlen(home) + sizeof("/.config/sane/hp200");
    out = malloc(len);
    if (out)
        snprintf(out, len, "%s/.config/sane/hp200", home);
    return out;
}

static char *shading_profile_path(const Hp200Pass *pass)
{
    char *dir = shading_directory();
    size_t len;
    char *path;

    if (!dir)
        return NULL;
    len = strlen(dir) + 64;
    path = malloc(len);
    if (path)
        snprintf(path, len, "%s/shading-%d.bin", dir, pass->dpi);
    free(dir);
    return path;
}

static uint16_t get_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static int shading_load_path(const char *path, const Hp200Pass *pass,
                             Hp200Shading *sh)
{
    FILE *fp;
    long size;
    uint8_t *buf = NULL;
    uint32_t width;
    uint16_t target;
    size_t need, i, count;
    uint16_t *white = NULL, *dark = NULL;
    uint16_t dark_level = 0;

    fp = fopen(path, "rb");
    if (!fp)
        return 0;
    if (fseek(fp, 0, SEEK_END) != 0 || (size = ftell(fp)) < 8 ||
        fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        return 0;
    }
    buf = malloc((size_t)size);
    if (!buf || fread(buf, 1, (size_t)size, fp) != (size_t)size) {
        free(buf);
        fclose(fp);
        return 0;
    }
    fclose(fp);

    width = get_le16(buf + 4);
    target = get_le16(buf + 6);
    need = 8u + (size_t)width * 3u * 2u;
    if (memcmp(buf, "SJSH", 4) != 0 || width != pass->samples_per_line ||
        target == 0 || (size_t)size < need)
        goto bad;

    count = (size_t)width * 3u;
    white = malloc(count * sizeof(uint16_t));
    if (!white)
        goto bad;
    for (i = 0; i < count; i++)
        white[i] = get_le16(buf + 8 + i * 2);

    if ((size_t)size >= need + 6 + count * 2 &&
        memcmp(buf + need, "DARK", 4) == 0) {
        dark_level = get_le16(buf + need + 4);
        dark = malloc(count * sizeof(uint16_t));
        if (!dark)
            goto bad;
        for (i = 0; i < count; i++)
            dark[i] = get_le16(buf + need + 6 + i * 2);
    }

    sh->white = white;
    sh->dark = dark;
    sh->target = target;
    sh->dark_level = dark_level;
    sh->loaded = 1;
    if (build_shading_correction(sh, width) < 0) {
        free_shading(sh);
        goto bad;
    }
    free(buf);
    return 1;

bad:
    free(white);
    free(dark);
    free(buf);
    return 0;
}

static Hp200Shading *shading_ensure_loaded(Hp200_Session *s,
                                           const Hp200Pass *pass)
{
    int idx = pass_index(pass);
    Hp200Shading *sh = &s->shading[idx];
    char *path;

    if (sh->loaded)
        return sh;
    path = shading_profile_path(pass);
    sh->loaded = 1;
    if (path && access(path, R_OK) == 0) {
        if (shading_load_path(path, pass, sh))
            DBG(1, "hp200: loaded shading profile %s\n", path);
        else
            DBG(1, "hp200: invalid shading profile %s\n", path);
    } else {
        DBG(1, "hp200: no shading profile for %d dpi (%s); "
            "run calibration with a clean white sheet to remove banding\n",
            pass->dpi, path ? path : "?");
    }
    free(path);
    return sh;
}

static int write_le16(FILE *fp, uint16_t v)
{
    uint8_t b[2];
    b[0] = (uint8_t)(v & 0xff);
    b[1] = (uint8_t)(v >> 8);
    return fwrite(b, 1, 2, fp) == 2 ? 0 : -1;
}

static int shading_save(const Hp200Pass *pass, const uint16_t *white,
                        const uint16_t *dark, uint16_t target,
                        uint16_t dark_level)
{
    char *dir = shading_directory();
    char *path = NULL;
    char *tmp = NULL;
    FILE *fp = NULL;
    size_t count = (size_t)pass->samples_per_line * 3u;
    size_t i;
    int result = -1;

    if (!dir)
        return -1;
    if (make_dirs(dir) < 0)
        goto done;
    path = shading_profile_path(pass);
    if (!path)
        goto done;
    tmp = malloc(strlen(path) + 5);
    if (!tmp)
        goto done;
    sprintf(tmp, "%s.tmp", path);
    fp = fopen(tmp, "wb");
    if (!fp)
        goto done;
    if (fwrite("SJSH", 1, 4, fp) != 4 ||
        write_le16(fp, (uint16_t)pass->samples_per_line) < 0 ||
        write_le16(fp, target) < 0)
        goto done;
    for (i = 0; i < count; i++) {
        if (write_le16(fp, white[i]) < 0)
            goto done;
    }
    if (fwrite("DARK", 1, 4, fp) != 4 || write_le16(fp, dark_level) < 0)
        goto done;
    for (i = 0; i < count; i++) {
        if (write_le16(fp, dark[i]) < 0)
            goto done;
    }
    if (fclose(fp) != 0) {
        fp = NULL;
        goto done;
    }
    fp = NULL;
    if (rename(tmp, path) != 0)
        goto done;
    DBG(1, "hp200: saved shading profile %s\n", path);
    result = 0;

done:
    if (fp)
        fclose(fp);
    if (result < 0 && tmp)
        unlink(tmp);
    free(tmp);
    free(path);
    free(dir);
    return result;
}

static void compute_lut(Hp200_Session *s, const uint32_t *hist,
                        const Hp200Shading *sh)
{
    uint64_t total = 0, cum = 0;
    uint32_t low = 0, high = 65535;
    int i, calibrated = sh && sh->valid;
    uint64_t target_low, target_high = 0;

    for (i = 0; i < 65536; i++)
        total += hist[i];
    if (total == 0) {
        for (i = 0; i < 65536; i++)
            s->lut[i] = (uint8_t)(i >> 8);
        return;
    }
    if (calibrated) {
        /* With a white reference, white is fixed and black follows the
         * measured dark floor (about 10% of white). */
        target_low = total / 200;
        if (target_low == 0)
            target_low = 1;
        cum = 0;
        for (i = 0; i < 65536; i++) {
            cum += hist[i];
            if (cum >= target_low) {
                low = (uint32_t)i;
                break;
            }
        }
        if (low > sh->target / 10)
            low = sh->target / 10;
        high = sh->target;
    } else {
        target_low = total * 2 / 100;
        target_high = total * 98 / 100;
        cum = 0;
        for (i = 0; i < 65536; i++) {
            cum += hist[i];
            if (cum >= target_low) {
                low = (uint32_t)i;
                break;
            }
        }
        cum = 0;
        for (i = 0; i < 65536; i++) {
            cum += hist[i];
            if (cum >= target_high) {
                high = (uint32_t)i;
                break;
            }
        }
    }
    if (high <= low)
        high = low + 1;

    for (i = 0; i < 65536; i++) {
        double lin;
        double enc;
        if (i <= (int)low) {
            s->lut[i] = 0;
            continue;
        }
        lin = (double)(i - (int)low) / (double)(high - low);
        if (lin > 1.0)
            lin = 1.0;
        if (lin <= 0.0031308)
            enc = lin * 12.92;
        else
            enc = 1.055 * pow(lin, 1.0 / 2.4) - 0.055;
        if (enc < 0.0)
            enc = 0.0;
        if (enc > 1.0)
            enc = 1.0;
        s->lut[i] = (uint8_t)floor(enc * 255.0 + 0.5);
    }
    DBG(3, "hp200: levels low=%u high=%u%s\n", low, high,
        calibrated ? " (calibrated)" : "");
}

static inline uint16_t apply_shading(const Hp200Shading *sh, int channel,
                                     uint32_t sensor, uint16_t raw,
                                     uint32_t width)
{
    size_t idx = (size_t)channel * width + sensor;
    int64_t v = (int64_t)sh->corr_dark[idx] +
                (((int64_t)raw - sh->corr_dark[idx]) *
                 (int64_t)sh->corr_gain[idx] >> 16);
    if (v < 0)
        v = 0;
    else if (v > 65535)
        v = 65535;
    return (uint16_t)v;
}

static void free_scan_buffers(Hp200_Session *s)
{
    if (s->rawfp) {
        fclose(s->rawfp);
        s->rawfp = NULL;
    }
    free(s->chunkbuf);
    s->chunkbuf = NULL;
    free(s->planes);
    s->planes = NULL;
    free(s->acc);
    s->acc = NULL;
    free(s->rowbuf);
    s->rowbuf = NULL;
    s->rowbuf_len = s->rowbuf_pos = s->rowbuf_size = 0;
}

static void set_geometry_from_session(Hp200_Session *s, Hp200Geometry *g)
{
    int scale = 1;
    const Hp200Pass *pass = NULL;
    double tl_x, tl_y, br_x, br_y;
    uint32_t page_rows, skip_raw, out_h;
    uint64_t total;

    memset(g, 0, sizeof(*g));
    choose_pass(s->resolution, &pass, &scale);
    g->pass = pass;
    g->scale = scale;
    g->samples_per_line = pass->samples_per_line;

    tl_x = SANE_UNFIX(s->geo[0]);
    tl_y = SANE_UNFIX(s->geo[1]);
    br_x = SANE_UNFIX(s->geo[2]);
    br_y = SANE_UNFIX(s->geo[3]);
    if (tl_x < 0) tl_x = 0;
    if (tl_y < 0) tl_y = 0;
    if (br_x > HP200_BED_WIDTH_MM) br_x = HP200_BED_WIDTH_MM;
    if (br_y > HP200_BED_HEIGHT_MM) br_y = HP200_BED_HEIGHT_MM;
    if (br_x <= tl_x) br_x = tl_x + 0.1;
    if (br_y <= tl_y) br_y = tl_y + 0.1;

    g->crop_start = (uint32_t)floor(tl_x / HP200_BED_WIDTH_MM *
                                    pass->samples_per_line + 0.5);
    g->crop_end = (uint32_t)floor(br_x / HP200_BED_WIDTH_MM *
                                  pass->samples_per_line + 0.5);
    if (g->crop_end <= g->crop_start)
        g->crop_end = g->crop_start + 1;
    if (g->crop_end > pass->samples_per_line)
        g->crop_end = pass->samples_per_line;
    if (g->crop_start >= g->crop_end)
        g->crop_start = g->crop_end - 1;
    g->out_w = (g->crop_end - g->crop_start) / (uint32_t)scale;
    if (g->out_w < 1)
        g->out_w = 1;

    page_rows = pass->page_lines / 3;
    skip_raw = (uint32_t)floor(page_rows * tl_y / HP200_BED_HEIGHT_MM + 0.5);
    skip_raw = (skip_raw / (uint32_t)scale) * (uint32_t)scale;
    if (skip_raw >= page_rows)
        skip_raw = ((page_rows - 1) / (uint32_t)scale) * (uint32_t)scale;
    g->skip_raw = skip_raw;

    {
        uint32_t max_out = (page_rows - skip_raw) / (uint32_t)scale;
        double wanted = page_rows * (br_y - tl_y) / HP200_BED_HEIGHT_MM /
                        (double)scale;
        out_h = (uint32_t)floor(wanted + 0.5);
        if (out_h < 1)
            out_h = 1;
        if (out_h > max_out)
            out_h = max_out;
    }
    g->out_h = out_h;
    g->capture_rows = skip_raw + out_h * (uint32_t)scale;
    total = (uint64_t)g->capture_rows * 3u * pass->samples_per_line * 2u;
    g->total_bytes = total;
}

static int hp200_ensure_home(libusb_device_handle *dev)
{
    uint8_t status = 0;

    if (read_reg(dev, 0x0101, &status) < 0) {
        DBG(0, "hp200: cannot read carriage status\n");
        return -1;
    }
    if ((status & 0x08) && !(status & 0x01))
        return 0;

    if (status & 0x01) {
        DBG(1, "hp200: carriage moving (0x101=0x%02x), waiting for home\n", status);
        if (wait_for_home(dev, 60000) == 0)
            return 0;
    }

    DBG(1, "hp200: carriage not home (0x101=0x%02x), parking\n", status);
    hp200_park(dev);
    if (read_reg(dev, 0x0101, &status) == 0 &&
        (status & 0x08) && !(status & 0x01))
        return 0;

    /* The controller has no separate "go home" command.  A short dummy
     * scan starts the motor and lets the pass return the carriage home. */
    DBG(1, "hp200: carriage stuck (0x101=0x%02x), dummy pass\n", status);
    {
        const Hp200Pass *quick = &hp200_passes[0];
        uint8_t *work = NULL;
        size_t start_index = 0;

        if (prepare_program(quick, 120, quick->feed_lines, 0,
                            &work, &start_index) == 0) {
            if (replay_program(dev, quick, work, start_index) == 0)
                wait_for_image_data(dev, 10000);
            free(work);
        }
    }
    hp200_park(dev);
    if (read_reg(dev, 0x0101, &status) < 0)
        return -1;
    if ((status & 0x08) && !(status & 0x01))
        return 0;
    DBG(0, "hp200: carriage is not at home (0x101=0x%02x)\n", status);
    return -1;
}

typedef int (*Hp200ChunkSink)(void *ctx, const uint8_t *data, uint32_t len);

static int capture_pass_to_sink(Hp200_Session *s, const Hp200Pass *pass,
                                uint32_t capture_rows, int lamp_off,
                                Hp200ChunkSink sink, void *sink_ctx)
{
    libusb_device_handle *dev = s->dev;
    uint8_t *work = NULL;
    uint8_t *chunk = NULL;
    size_t start_index = 0;
    uint64_t total_bytes = (uint64_t)capture_rows * 3u *
                           pass->samples_per_line * 2u;
    uint64_t received = 0;
    int started = 0;
    int result = -1;

    if (hp200_boot(dev) < 0) {
        DBG(0, "hp200: scanner boot failed\n");
        goto done;
    }
    if (hp200_ensure_home(dev) < 0)
        goto done;
    if (prepare_program(pass, capture_rows * 3u, pass->feed_lines, lamp_off,
                        &work, &start_index) < 0)
        goto done;

    started = 1;
    if (replay_program(dev, pass, work, start_index) < 0) {
        DBG(0, "hp200: init sequence replay failed\n");
        goto done;
    }
    if (wait_for_image_data(dev, 15000) < 0) {
        DBG(0, "hp200: scanner did not start producing image data\n");
        goto done;
    }

    chunk = malloc(pass->chunk_bytes);
    if (!chunk) {
        DBG(0, "hp200: out of memory\n");
        goto done;
    }

    while (received < total_bytes) {
        uint32_t want;
        uint32_t got = 0;

        if (wait_for_image_data(dev, 15000) < 0) {
            DBG(0, "hp200: image data stopped at %llu/%llu bytes\n",
                (unsigned long long)received,
                (unsigned long long)total_bytes);
            goto done;
        }
        want = (uint32_t)((total_bytes - received) < pass->chunk_bytes ?
                          (total_bytes - received) : pass->chunk_bytes);
        if (begin_bulk_read(dev, want) < 0) {
            DBG(0, "hp200: bulk read header failed\n");
            goto done;
        }
        {
            uint64_t chunk_deadline = now_ms() + 30000;
            while (got < want) {
                int xfer = 0;
                int rc = libusb_bulk_transfer(dev, HP200_EP_BULK_IN,
                                              chunk + got, (int)(want - got),
                                              &xfer, 30000);
                if (xfer > 0)
                    got += (uint32_t)xfer;
                if (rc == 0) {
                    if (xfer == 0)
                        break;
                    continue;
                }
                if (rc == LIBUSB_ERROR_TIMEOUT) {
                    if (xfer > 0)
                        continue;
                    if (now_ms() < chunk_deadline)
                        continue;
                }
                DBG(0, "hp200: bulk IN failed at %u/%u: %s\n",
                    got, want, libusb_error_name(rc));
                goto done;
            }
        }
        if (got != want) {
            DBG(0, "hp200: short bulk chunk (%u/%u bytes)\n", got, want);
            goto done;
        }
        if (sink && sink(sink_ctx, chunk, want) < 0) {
            DBG(0, "hp200: frame sink failed\n");
            goto done;
        }
        received += want;
        DBG(3, "hp200: captured %llu/%llu bytes\n",
            (unsigned long long)received,
            (unsigned long long)total_bytes);
    }
    result = 0;

done:
    free(chunk);
    free(work);
    if (started)
        hp200_park(dev);
    return result;
}

typedef struct {
    FILE *fp;
    uint32_t *hist;
    uint64_t sample_every;
    uint64_t word_index;
} FrameSink;

static int frame_sink_write(void *ctx, const uint8_t *data, uint32_t len)
{
    FrameSink *fs = ctx;
    uint32_t i;

    if (fwrite(data, 1, len, fs->fp) != len) {
        DBG(0, "hp200: writing raw frame failed: %s\n", strerror(errno));
        return -1;
    }
    for (i = 0; i + 1 < len; i += 2) {
        if ((fs->word_index % fs->sample_every) == 0) {
            uint32_t v = ((uint32_t)data[i] << 8) | data[i + 1];
            fs->hist[v]++;
        }
        fs->word_index++;
    }
    return 0;
}

typedef struct {
    const Hp200Pass *pass;
    uint32_t width;
    uint32_t total_rows;
    uint32_t min_row;
    uint32_t max_row;
    uint32_t current_row;
    uint32_t count;
    size_t row_bytes;
    uint8_t *carry;
    size_t carry_len;
    uint64_t *sums;
} Hp200ColumnAccum;

static void accum_free(Hp200ColumnAccum *a)
{
    free(a->carry);
    free(a->sums);
    memset(a, 0, sizeof(*a));
}

static int accum_init(Hp200ColumnAccum *a, const Hp200Pass *pass,
                      uint32_t total_rows, uint32_t min_row, uint32_t max_row)
{
    memset(a, 0, sizeof(*a));
    a->pass = pass;
    a->width = pass->samples_per_line;
    a->total_rows = total_rows;
    a->min_row = min_row;
    a->max_row = max_row;
    a->row_bytes = (size_t)a->width * 2u * 3u;
    a->carry = calloc(1, a->row_bytes);
    a->sums = calloc((size_t)a->width * 3u, sizeof(uint64_t));
    if (!a->carry || !a->sums) {
        accum_free(a);
        return -1;
    }
    return 0;
}

static int accum_sink(void *ctx, const uint8_t *data, uint32_t len)
{
    Hp200ColumnAccum *a = ctx;

    while (len > 0) {
        size_t need = a->row_bytes - a->carry_len;
        size_t take = len < need ? len : need;
        memcpy(a->carry + a->carry_len, data, take);
        a->carry_len += take;
        data += take;
        len -= (uint32_t)take;
        if (a->carry_len == a->row_bytes) {
            uint32_t row = a->current_row;
            if (row >= a->min_row && row < a->max_row) {
                uint32_t ch, x;
                for (ch = 0; ch < 3; ch++) {
                    const uint8_t *p = a->carry +
                                       (size_t)ch * a->width * 2u;
                    uint64_t *dst = a->sums + (size_t)ch * a->width;
                    for (x = 0; x < a->width; x++) {
                        dst[x] += ((uint64_t)p[x * 2u] << 8) | p[x * 2u + 1u];
                    }
                }
                a->count++;
            }
            a->carry_len = 0;
            a->current_row++;
        }
    }
    return 0;
}

static int accum_means(const Hp200ColumnAccum *a, uint16_t *out)
{
    size_t i, count = (size_t)a->width * 3u;

    if (a->count == 0)
        return -1;
    for (i = 0; i < count; i++) {
        uint64_t v = a->sums[i] / a->count;
        out[i] = (uint16_t)(v > 65535u ? 65535u : v);
    }
    return 0;
}

static int cmp_u16(const void *pa, const void *pb)
{
    uint16_t a = *(const uint16_t *)pa;
    uint16_t b = *(const uint16_t *)pb;
    return a < b ? -1 : (a > b ? 1 : 0);
}

static uint16_t median_channel(const uint16_t *arr, uint32_t width, int ch)
{
    uint16_t *tmp = malloc((size_t)width * sizeof(uint16_t));
    uint16_t med = 0;

    if (!tmp)
        return 0;
    memcpy(tmp, arr + (size_t)ch * width, (size_t)width * sizeof(uint16_t));
    qsort(tmp, width, sizeof(uint16_t), cmp_u16);
    med = tmp[width / 2];
    free(tmp);
    return med;
}

static int calibrate_shading(Hp200_Session *s)
{
    const Hp200Pass *pass = NULL;
    int scale = 1;
    uint32_t width, page_rows, dark_rows, white_rows;
    uint16_t *dark_mean = NULL, *white_mean = NULL;
    uint16_t dark_level = 0, target = 0;
    Hp200ColumnAccum acc;
    int result = -1;
    int idx;
    Hp200Shading *sh;
    uint32_t active_end, x;
    uint64_t low_signal = 0, total_samples = 0;

    memset(&acc, 0, sizeof(acc));
    choose_pass(s->resolution, &pass, &scale);
    width = pass->samples_per_line;
    page_rows = pass->page_lines / 3u;
    dark_rows = (uint32_t)floor(page_rows * 10.0 / HP200_BED_HEIGHT_MM + 0.5);
    white_rows = (uint32_t)floor(page_rows * 20.0 / HP200_BED_HEIGHT_MM + 0.5);
    if (dark_rows < 128)
        dark_rows = 128;
    if (dark_rows > page_rows)
        dark_rows = page_rows;
    if (white_rows < 256)
        white_rows = 256;
    if (white_rows > page_rows)
        white_rows = page_rows;
    if (dark_rows <= 20 || white_rows <= 100) {
        DBG(0, "hp200: calibration frame is too short\n");
        return -1;
    }

    DBG(1, "hp200: calibrating %d dpi: place a clean white A4 sheet on the "
        "glass and close the lid\n", pass->dpi);

    /* Dark reference: CIS LEDs off, skip the first rows while the AFE
     * settles. */
    if (accum_init(&acc, pass, dark_rows, 20, dark_rows) < 0)
        goto done;
    if (capture_pass_to_sink(s, pass, dark_rows, 1, accum_sink, &acc) < 0) {
        DBG(0, "hp200: dark calibration pass failed\n");
        goto done;
    }
    dark_mean = malloc((size_t)width * 3u * sizeof(uint16_t));
    if (!dark_mean || accum_means(&acc, dark_mean) < 0) {
        DBG(0, "hp200: out of memory in dark calibration\n");
        goto done;
    }
    accum_free(&acc);
    dark_level = median_channel(dark_mean, width, 1);
    if (dark_level >= 16384) {
        DBG(0, "hp200: dark calibration failed: lamp did not switch off "
            "(median %u)\n", dark_level);
        goto done;
    }
    DBG(2, "hp200: dark level %u\n", dark_level);

    /* White reference: average the middle rows of a short white pass. */
    if (accum_init(&acc, pass, white_rows, white_rows / 5,
                   white_rows * 4 / 5) < 0)
        goto done;
    if (capture_pass_to_sink(s, pass, white_rows, 0, accum_sink, &acc) < 0) {
        DBG(0, "hp200: white calibration pass failed\n");
        goto done;
    }
    white_mean = malloc((size_t)width * 3u * sizeof(uint16_t));
    if (!white_mean || accum_means(&acc, white_mean) < 0) {
        DBG(0, "hp200: out of memory in white calibration\n");
        goto done;
    }
    accum_free(&acc);
    target = median_channel(white_mean, width, 1);
    if (target <= (dark_level * 2u > 4096u ? dark_level * 2u : 4096u)) {
        DBG(0, "hp200: white calibration failed: sheet is too dark "
            "(target %u, dark %u)\n", target, dark_level);
        goto done;
    }

    /* The default 210 mm scan area must be covered by white.  A small
     * inactive border at the sensor edge is tolerated. */
    active_end = (uint32_t)floor(210.0 / HP200_BED_WIDTH_MM *
                                 (double)width + 0.5);
    if (active_end == 0 || active_end > width)
        active_end = width;
    for (x = 0; x < active_end; x++) {
        uint32_t sensor = width - 1u - x;
        int ch;
        for (ch = 0; ch < 3; ch++) {
            int diff = (int)white_mean[(size_t)ch * width + sensor] -
                       (int)dark_mean[(size_t)ch * width + sensor];
            if (diff < 2048)
                low_signal++;
            total_samples++;
        }
    }
    if (total_samples == 0 || low_signal * 100u > total_samples) {
        DBG(0, "hp200: white paper does not cover the full sensor width\n");
        goto done;
    }

    idx = pass_index(pass);
    sh = &s->shading[idx];
    free_shading(sh);
    sh->white = white_mean;
    sh->dark = dark_mean;
    white_mean = NULL;
    dark_mean = NULL;
    sh->target = target;
    sh->dark_level = dark_level;
    if (build_shading_correction(sh, width) < 0) {
        DBG(0, "hp200: out of memory building shading correction\n");
        free_shading(sh);
        goto done;
    }
    sh->loaded = 1;
    if (shading_save(pass, sh->white, sh->dark, target, dark_level) < 0) {
        DBG(0, "hp200: calibration succeeded but could not save profile\n");
        goto done;
    }
    DBG(1, "hp200: calibration complete for %d dpi (target %u, dark %u)\n",
        pass->dpi, target, dark_level);
    result = 0;

done:
    accum_free(&acc);
    free(dark_mean);
    free(white_mean);
    return result;
}

static int capture_frame(Hp200_Session *s)
{
    Hp200Geometry *g = &s->geo_now;
    uint32_t *hist = NULL;
    FrameSink fs;
    Hp200Shading *sh;
    int result = -1;

    sh = shading_ensure_loaded(s, g->pass);

    s->rawfp = tmpfile();
    if (!s->rawfp) {
        DBG(0, "hp200: cannot create temporary raw file: %s\n", strerror(errno));
        goto done;
    }
    hist = calloc(65536, sizeof(uint32_t));
    if (!hist) {
        DBG(0, "hp200: out of memory\n");
        goto done;
    }
    fs.fp = s->rawfp;
    fs.hist = hist;
    fs.sample_every = (g->total_bytes / 2u) / 150000u;
    if (fs.sample_every < 1)
        fs.sample_every = 1;
    fs.word_index = 0;

    if (capture_pass_to_sink(s, g->pass, g->capture_rows, 0,
                             frame_sink_write, &fs) < 0)
        goto done;

    compute_lut(s, hist, sh);

    /* Set up row decoding. */
    s->chunkbuf = NULL;
    s->planes = malloc((size_t)g->samples_per_line * 3u * 2u);
    s->acc = calloc((size_t)g->out_w * 3u, sizeof(uint32_t));
    s->rowbuf = malloc((size_t)g->out_w * 3u);
    if (!s->planes || !s->acc || !s->rowbuf) {
        DBG(0, "hp200: out of memory allocating decode buffers\n");
        goto done;
    }
    {
        size_t row_bytes = (size_t)g->samples_per_line * 2u * 3u;
        off_t skip_bytes = (off_t)g->skip_raw * (off_t)row_bytes;
        if (fseeko(s->rawfp, skip_bytes, SEEK_SET) != 0) {
            DBG(0, "hp200: seeking raw frame failed: %s\n", strerror(errno));
            goto done;
        }
    }
    s->out_row = 0;
    s->rowbuf_pos = 0;
    s->rowbuf_len = 0;
    result = 0;

done:
    free(hist);
    if (result < 0)
        free_scan_buffers(s);
    return result;
}

static int decode_next_row(Hp200_Session *s)
{
    Hp200Geometry *g = &s->geo_now;
    int color = strcmp(s->mode, "Color") == 0;
    int scale = g->scale;
    uint32_t spl = g->samples_per_line;
    size_t plane_bytes = (size_t)spl * 2u;
    size_t row_bytes = plane_bytes * 3u;
    uint32_t channels = color ? 3u : 1u;
    uint32_t acc_n = g->out_w * channels;
    uint32_t divisor = (uint32_t)(scale * scale);
    uint32_t ox;
    int r, c, k;
    Hp200Shading *sh = &s->shading[pass_index(g->pass)];
    int use_shading = sh->valid && sh->width == spl;

    if (s->out_row >= g->out_h) {
        s->eof = 1;
        return 0;
    }
    memset(s->acc, 0, (size_t)acc_n * sizeof(uint32_t));
    for (r = 0; r < scale; r++) {
        if (fread(s->planes, 1, row_bytes, s->rawfp) != row_bytes) {
            DBG(1, "hp200: raw frame ended early at output row %u\n", s->out_row);
            return -1;
        }
        for (ox = 0; ox < g->out_w; ox++) {
            uint32_t start_sample = g->crop_start + ox * (uint32_t)scale;
            if (!color) {
                uint32_t sum = 0;
                for (k = 0; k < scale; k++) {
                    uint32_t xs = start_sample + (uint32_t)k;
                    uint32_t sensor, rv, gv, bv;
                    if (xs >= g->crop_end)
                        break;
                    sensor = spl - 1u - xs;
                    rv = ((uint32_t)s->planes[sensor * 2] << 8) |
                         s->planes[sensor * 2 + 1];
                    gv = ((uint32_t)s->planes[plane_bytes + sensor * 2] << 8) |
                         s->planes[plane_bytes + sensor * 2 + 1];
                    bv = ((uint32_t)s->planes[2 * plane_bytes + sensor * 2] << 8) |
                         s->planes[2 * plane_bytes + sensor * 2 + 1];
                    if (use_shading) {
                        rv = apply_shading(sh, 0, sensor, (uint16_t)rv, spl);
                        gv = apply_shading(sh, 1, sensor, (uint16_t)gv, spl);
                        bv = apply_shading(sh, 2, sensor, (uint16_t)bv, spl);
                    }
                    sum += (rv * 77u + gv * 150u + bv * 29u) >> 8;
                }
                s->acc[ox] += sum;
            } else {
                for (k = 0; k < scale; k++) {
                    uint32_t xs = start_sample + (uint32_t)k;
                    uint32_t sensor;
                    if (xs >= g->crop_end)
                        break;
                    sensor = spl - 1u - xs;
                    for (c = 0; c < 3; c++) {
                        const uint8_t *p = s->planes + (size_t)c * plane_bytes +
                                           (size_t)sensor * 2u;
                        uint32_t v = ((uint32_t)p[0] << 8) | p[1];
                        if (use_shading) {
                            v = apply_shading(sh, c, sensor, (uint16_t)v, spl);
                        }
                        s->acc[ox * 3u + (uint32_t)c] += v;
                    }
                }
            }
        }
    }
    for (ox = 0; ox < acc_n; ox++) {
        uint32_t v = s->acc[ox] / divisor;
        if (v > 65535u)
            v = 65535u;
        s->rowbuf[ox] = s->lut[v];
    }
    s->rowbuf_len = (size_t)acc_n;
    s->rowbuf_pos = 0;
    s->out_row++;
    return 1;
}

/* ------------------------------------------------------------------ */
/* SANE API                                                            */
/* ------------------------------------------------------------------ */

static void init_options(void)
{
    int i;
    static const char *names[HP200_NOPT] = {
        SANE_NAME_NUM_OPTIONS,
        SANE_NAME_SCAN_MODE,
        SANE_NAME_SCAN_RESOLUTION,
        SANE_NAME_SCAN_TL_X,
        SANE_NAME_SCAN_TL_Y,
        SANE_NAME_SCAN_BR_X,
        SANE_NAME_SCAN_BR_Y,
        "calibrate"
    };
    static const char *titles[HP200_NOPT] = {
        SANE_I18N("Number of options"),
        SANE_I18N("Scan mode"),
        SANE_I18N("Resolution"),
        SANE_I18N("Top-left x"),
        SANE_I18N("Top-left y"),
        SANE_I18N("Bottom-right x"),
        SANE_I18N("Bottom-right y"),
        SANE_I18N("Calibrate")
    };
    static const char *descs[HP200_NOPT] = {
        SANE_I18N("Number of options"),
        SANE_I18N("Scan mode"),
        SANE_I18N("Resolution"),
        SANE_I18N("Top-left x"),
        SANE_I18N("Top-left y"),
        SANE_I18N("Bottom-right x"),
        SANE_I18N("Bottom-right y"),
        SANE_I18N("Calibrate shading with a clean white A4 sheet on the glass")
    };
    for (i = 0; i < HP200_NOPT; i++) {
        memset(&hp200_opts[i], 0, sizeof(hp200_opts[i]));
        hp200_opts[i].name = names[i];
        hp200_opts[i].title = titles[i];
        hp200_opts[i].desc = descs[i];
        hp200_opts[i].cap = SANE_CAP_SOFT_SELECT | SANE_CAP_SOFT_DETECT;
        hp200_opts[i].size = sizeof(SANE_Word);
    }
    hp200_opts[OPT_NUM_OPTIONS].type = SANE_TYPE_INT;
    hp200_opts[OPT_NUM_OPTIONS].cap = SANE_CAP_SOFT_DETECT;
    hp200_opts[OPT_MODE].type = SANE_TYPE_STRING;
    hp200_opts[OPT_MODE].size = sizeof(((Hp200_Session *)0)->mode);
    hp200_opts[OPT_MODE].constraint_type = SANE_CONSTRAINT_STRING_LIST;
    hp200_opts[OPT_MODE].constraint.string_list = hp200_modes;
    hp200_opts[OPT_RESOLUTION].type = SANE_TYPE_INT;
    hp200_opts[OPT_RESOLUTION].unit = SANE_UNIT_DPI;
    hp200_opts[OPT_RESOLUTION].constraint_type = SANE_CONSTRAINT_WORD_LIST;
    hp200_opts[OPT_RESOLUTION].constraint.word_list = hp200_resolutions;
    for (i = OPT_TL_X; i <= OPT_BR_Y; i++) {
        hp200_opts[i].type = SANE_TYPE_FIXED;
        hp200_opts[i].unit = SANE_UNIT_MM;
        hp200_opts[i].constraint_type = SANE_CONSTRAINT_RANGE;
        hp200_opts[i].constraint.range =
            ((i - OPT_TL_X) % 2) ? &hp200_y_range : &hp200_x_range;
    }
    hp200_opts[OPT_CALIBRATE].type = SANE_TYPE_BUTTON;
    hp200_opts[OPT_CALIBRATE].unit = SANE_UNIT_NONE;
    hp200_opts[OPT_CALIBRATE].size = sizeof(SANE_Word);
    hp200_opts[OPT_CALIBRATE].constraint_type = SANE_CONSTRAINT_NONE;
}

SANE_Status sane_init(SANE_Int *version_code, SANE_Auth_Callback authorize)
{
    (void)authorize;
    DBG_INIT();
    DBG(1, "hp200: SANE backend for HP ScanJet 200\n");
    if (version_code)
        *version_code = SANE_VERSION_CODE(SANE_CURRENT_MAJOR, SANE_CURRENT_MINOR, 1);
    init_options();
    if (hp200_init_usb() < 0) {
        DBG(0, "hp200: libusb initialisation failed\n");
        return SANE_STATUS_IO_ERROR;
    }
    hp200_initialized = 1;
    return SANE_STATUS_GOOD;
}

void sane_exit(void)
{
    if (hp200_open_session) {
        sane_close(hp200_open_session);
    }
    if (hp200_usb_ctx) {
        libusb_exit(hp200_usb_ctx);
        hp200_usb_ctx = NULL;
    }
    hp200_initialized = 0;
}

SANE_Status sane_get_devices(const SANE_Device ***device_list, SANE_Bool local_only)
{
    (void)local_only;
    if (!device_list)
        return SANE_STATUS_INVAL;
    if (!hp200_initialized && hp200_init_usb() < 0) {
        *device_list = hp200_no_devices;
        return SANE_STATUS_GOOD;
    }
    *device_list = hp200_device_present() ? hp200_device_list : hp200_no_devices;
    return SANE_STATUS_GOOD;
}

static void update_params(Hp200_Session *s)
{
    int color = strcmp(s->mode, "Color") == 0;
    set_geometry_from_session(s, &s->geo_now);
    memset(&s->params, 0, sizeof(s->params));
    s->params.format = color ? SANE_FRAME_RGB : SANE_FRAME_GRAY;
    s->params.last_frame = SANE_TRUE;
    s->params.bytes_per_line = (SANE_Int)(s->geo_now.out_w * (color ? 3u : 1u));
    s->params.pixels_per_line = (SANE_Int)s->geo_now.out_w;
    s->params.lines = (SANE_Int)s->geo_now.out_h;
    s->params.depth = 8;
}

SANE_Status sane_open(SANE_String_Const name, SANE_Handle *handle)
{
    Hp200_Session *s;
    libusb_device **list = NULL;
    libusb_device *target = NULL;
    ssize_t n, i;
    int rc, cfg = 0;

    if (!handle)
        return SANE_STATUS_INVAL;
    if (name && name[0] && strncmp(name, "hp200", 5) != 0 &&
        strncmp(name, "usb", 3) != 0)
        return SANE_STATUS_INVAL;
    if (hp200_open_session)
        return SANE_STATUS_DEVICE_BUSY;
    if (hp200_init_usb() < 0)
        return SANE_STATUS_IO_ERROR;

    n = libusb_get_device_list(hp200_usb_ctx, &list);
    if (n < 0)
        return SANE_STATUS_IO_ERROR;
    for (i = 0; i < n; i++) {
        struct libusb_device_descriptor desc;
        if (libusb_get_device_descriptor(list[i], &desc) != 0)
            continue;
        if (desc.idVendor == HP200_VENDOR_ID && desc.idProduct == HP200_PRODUCT_ID) {
            target = libusb_ref_device(list[i]);
            break;
        }
    }
    libusb_free_device_list(list, 1);
    if (!target)
        return SANE_STATUS_INVAL;

    s = calloc(1, sizeof(*s));
    if (!s) {
        libusb_unref_device(target);
        return SANE_STATUS_NO_MEM;
    }
    rc = libusb_open(target, &s->dev);
    libusb_unref_device(target);
    if (rc != 0 || !s->dev) {
        DBG(1, "hp200: libusb_open failed: %s\n", libusb_error_name(rc));
        free(s);
        return SANE_STATUS_ACCESS_DENIED;
    }
    libusb_set_auto_detach_kernel_driver(s->dev, 1);
    if (libusb_get_configuration(s->dev, &cfg) == 0 && cfg != 1)
        libusb_set_configuration(s->dev, 1);
    rc = libusb_claim_interface(s->dev, 0);
    if (rc != 0) {
        DBG(1, "hp200: cannot claim interface 0: %s\n", libusb_error_name(rc));
        libusb_close(s->dev);
        free(s);
        return SANE_STATUS_DEVICE_BUSY;
    }
    s->interface_claimed = 1;

    strcpy(s->mode, "Color");
    s->resolution = 300;
    s->geo[0] = SANE_FIX(0.0);
    s->geo[1] = SANE_FIX(0.0);
    s->geo[2] = SANE_FIX(210.0);
    s->geo[3] = SANE_FIX(297.0);
    update_params(s);

    hp200_open_session = s;
    *handle = s;
    return SANE_STATUS_GOOD;
}

const SANE_Option_Descriptor *
sane_get_option_descriptor(SANE_Handle handle, SANE_Int option)
{
    Hp200_Session *s = handle;
    if (!s || s != hp200_open_session || option < 0 || option >= HP200_NOPT)
        return NULL;
    return &hp200_opts[option];
}

SANE_Status sane_control_option(SANE_Handle handle, SANE_Int option,
                                SANE_Action action, void *value, SANE_Word *info)
{
    Hp200_Session *s = handle;
    if (info)
        *info = 0;
    if (!s || s != hp200_open_session || !value || option < 0 || option >= HP200_NOPT)
        return SANE_STATUS_INVAL;

    if (action == SANE_ACTION_GET_VALUE) {
        switch (option) {
        case OPT_NUM_OPTIONS:
            *(SANE_Word *)value = HP200_NOPT;
            return SANE_STATUS_GOOD;
        case OPT_MODE:
            strcpy((char *)value, s->mode);
            return SANE_STATUS_GOOD;
        case OPT_RESOLUTION:
            *(SANE_Word *)value = s->resolution;
            return SANE_STATUS_GOOD;
        case OPT_CALIBRATE:
            *(SANE_Word *)value = 0;
            return SANE_STATUS_GOOD;
        default:
            *(SANE_Word *)value = s->geo[option - OPT_TL_X];
            return SANE_STATUS_GOOD;
        }
    }
    if (action != SANE_ACTION_SET_VALUE || option == OPT_NUM_OPTIONS)
        return SANE_STATUS_INVAL;
    if (s->active)
        return SANE_STATUS_DEVICE_BUSY;

    switch (option) {
    case OPT_CALIBRATE:
        return calibrate_shading(s) == 0 ? SANE_STATUS_GOOD : SANE_STATUS_IO_ERROR;
    case OPT_MODE: {
        const char *m = (const char *)value;
        if (strcmp(m, "Color") != 0 && strcmp(m, "Gray") != 0)
            return SANE_STATUS_INVAL;
        strncpy(s->mode, m, sizeof(s->mode) - 1);
        s->mode[sizeof(s->mode) - 1] = '\0';
        break;
    }
    case OPT_RESOLUTION: {
        SANE_Word r = *(SANE_Word *)value;
        int i, ok = 0;
        for (i = 1; i <= (int)hp200_resolutions[0]; i++) {
            if (hp200_resolutions[i] == r) {
                ok = 1;
                break;
            }
        }
        if (!ok)
            return SANE_STATUS_INVAL;
        s->resolution = r;
        break;
    }
    default: {
        int gi = option - OPT_TL_X;
        const SANE_Range *range = hp200_opts[option].constraint.range;
        SANE_Word v = *(SANE_Word *)value;
        SANE_Word next[4];
        if (v < range->min || v > range->max)
            return SANE_STATUS_INVAL;
        memcpy(next, s->geo, sizeof(next));
        next[gi] = v;
        if (next[2] <= next[0] || next[3] <= next[1])
            return SANE_STATUS_INVAL;
        memcpy(s->geo, next, sizeof(next));
        break;
    }
    }
    update_params(s);
    if (info)
        *info |= SANE_INFO_RELOAD_PARAMS;
    return SANE_STATUS_GOOD;
}

SANE_Status sane_get_parameters(SANE_Handle handle, SANE_Parameters *params)
{
    Hp200_Session *s = handle;
    if (!s || s != hp200_open_session || !params)
        return SANE_STATUS_INVAL;
    update_params(s);
    *params = s->params;
    return SANE_STATUS_GOOD;
}

SANE_Status sane_start(SANE_Handle handle)
{
    Hp200_Session *s = handle;
    if (!s || s != hp200_open_session)
        return SANE_STATUS_INVAL;
    if (s->active)
        return SANE_STATUS_DEVICE_BUSY;

    free_scan_buffers(s);
    s->active = 1;
    s->cancelled = 0;
    s->eof = 0;
    update_params(s);

    if (capture_frame(s) < 0) {
        s->active = 0;
        return SANE_STATUS_IO_ERROR;
    }
    return SANE_STATUS_GOOD;
}

SANE_Status sane_read(SANE_Handle handle, SANE_Byte *buf, SANE_Int maxlen,
                      SANE_Int *len)
{
    Hp200_Session *s = handle;
    SANE_Int copied = 0;

    if (len)
        *len = 0;
    if (!s || s != hp200_open_session || !buf || !len || maxlen <= 0)
        return SANE_STATUS_INVAL;
    if (!s->active)
        return SANE_STATUS_INVAL;
    if (s->cancelled) {
        s->active = 0;
        return SANE_STATUS_CANCELLED;
    }
    if (s->eof) {
        s->active = 0;
        return SANE_STATUS_EOF;
    }

    while (copied < maxlen) {
        size_t avail;
        if (s->rowbuf_pos >= s->rowbuf_len) {
            int rc;
            if (s->out_row >= s->geo_now.out_h) {
                s->eof = 1;
                break;
            }
            rc = decode_next_row(s);
            if (rc < 0) {
                s->active = 0;
                return SANE_STATUS_IO_ERROR;
            }
            if (rc == 0) {
                s->eof = 1;
                break;
            }
        }
        avail = s->rowbuf_len - s->rowbuf_pos;
        {
            size_t take = (size_t)(maxlen - copied);
            if (take > avail)
                take = avail;
            memcpy(buf + copied, s->rowbuf + s->rowbuf_pos, take);
            copied += (SANE_Int)take;
            s->rowbuf_pos += take;
        }
    }
    *len = copied;
    if (copied > 0)
        return SANE_STATUS_GOOD;
    if (s->eof) {
        s->active = 0;
        return SANE_STATUS_EOF;
    }
    return SANE_STATUS_GOOD;
}

void sane_cancel(SANE_Handle handle)
{
    Hp200_Session *s = handle;
    if (!s || s != hp200_open_session)
        return;
    s->cancelled = 1;
}

SANE_Status sane_set_io_mode(SANE_Handle handle, SANE_Bool non_blocking)
{
    Hp200_Session *s = handle;
    if (!s || s != hp200_open_session)
        return SANE_STATUS_INVAL;
    if (non_blocking)
        return SANE_STATUS_UNSUPPORTED;
    return SANE_STATUS_GOOD;
}

SANE_Status sane_get_select_fd(SANE_Handle handle, SANE_Int *fd)
{
    Hp200_Session *s = handle;
    (void)fd;
    if (!s || s != hp200_open_session)
        return SANE_STATUS_INVAL;
    return SANE_STATUS_UNSUPPORTED;
}

void sane_close(SANE_Handle handle)
{
    Hp200_Session *s = handle;
    if (!s || s != hp200_open_session)
        return;
    free_scan_buffers(s);
    {
        int i;
        for (i = 0; i < HP200_NPASSES; i++)
            free_shading(&s->shading[i]);
    }
    if (s->dev) {
        if (s->interface_claimed)
            libusb_release_interface(s->dev, 0);
        libusb_close(s->dev);
        s->dev = NULL;
    }
    hp200_open_session = NULL;
    free(s);
}
