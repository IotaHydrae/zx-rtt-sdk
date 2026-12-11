/*
 * PUD display path: decode a band and put it on the panel.
 *
 * The decode deliberately does not run in the EP1 completion callback.  The
 * RP2350 firmware reached the same conclusion in decoder_internal.h:
 *
 *   "JPEG decoding and the TFT flush must NOT run on the USB interrupt stack:
 *    ... holding the USB IRQ for tens of milliseconds wedges the USB
 *    controller and corrupts the interrupt stack.  The USB ISR therefore just
 *    copies the received frame into a slot and wakes a dedicated decoder task."
 *
 * That matches what this board measured directly: doing the NAND burn in the
 * callback cost 20.34 -> 1.37 MB/s, and running msh_exec there made the control
 * channel time out.  So the callback copies into a slot, and this task decodes.
 *
 * The panel is driven by the SoC's framebuffer layer, so "flush a band" is:
 * write pixels, clean the cache, pan.  The four steps come from the LVGL
 * port's fbdev_flush().
 */
#include <rtthread.h>
#include <rthw.h>
#include <stdbool.h>
#include <aic_core.h>
#include "zx_fb.h"
#include "mpp_fb.h"
#include "mpp_decoder.h"
#include "mpp_ge.h"
#include "msh.h"
#include "pud_vendor.h"
#include "pud_qoi.h"

void zxring_puts(const char *s);

/* (65536 - 12 - 16) / 3 + 1, the same bound the RP2350 build uses: one band
 * can hold this many decoded pixels, which is what a band-sized rect needs. */
#define ZX_BAND_MAX_PIXELS 21837
#define ZX_BAND_SLOTS 2
#define ZX_DISP_WAKE 1u
#define ZX_EP1_RETRY_MS 5
/* A band's *compressed* payload must fit one EP1 transfer: frame_max
 * minus the 12-byte header.  Uncompressed output is the bound above. */
/*
 * One band's compressed payload: the protocol requires 12 + payload <= the
 * frame_max the device reports in its capabilities, and this device reports
 * 65536 (pud_vendor.h's PUD_FRAME_MAX).  Spelled out here rather than included
 * because the application does not depend on the protocol header -- the same
 * boundary the flash channel keeps.  If PUD_FRAME_MAX changes, this changes
 * with it; the two are a documented pair.
 */
#if PUD_DISP_DECODER_TYPE == PUD_DECODER_JPEG
#define ZX_BAND_MAX_PAYLOAD (PUD_FRAME_MAX - 12)
#else
#define ZX_BAND_MAX_PAYLOAD 65524
#endif

struct zx_band {
    rt_uint16_t xs, ys, xe, ye;
    rt_uint32_t len;
    rt_uint8_t payload[ZX_BAND_MAX_PAYLOAD];
};

static struct zx_band zx_bands[ZX_BAND_SLOTS];
/* The USB IRQ advances the write index. Only the display task advances the
 * read index. The count includes the slot being decoded. */
static unsigned int zx_band_write;
static unsigned int zx_band_read;
static volatile unsigned int zx_bands_used;
static volatile bool zx_disp_running;
static struct rt_event zx_disp_event;
static struct rt_thread zx_disp_thread;
static char zx_disp_stack[8192];

/* Framebuffer geometry, read once at startup and printed into the log ring so
 * it is checkable without a console. */
static struct mpp_fb *zx_fb;
static struct aicfb_screeninfo zx_fb_info;
#if PUD_DISP_DECODER_TYPE != PUD_DECODER_JPEG
static rt_uint16_t zx_fb_buf[ZX_BAND_MAX_PIXELS];
#endif
static volatile rt_uint32_t zx_disp_submitted;
static volatile rt_uint32_t zx_disp_drawn;
static volatile rt_uint32_t zx_disp_dropped;
static volatile rt_uint32_t zx_disp_decode_failed;

static int zx_fb_open(void)
{
    char msg[128];

    zx_fb = mpp_fb_open();
    if (!zx_fb)
        return -1;
    if (mpp_fb_ioctl(zx_fb, AICFB_GET_SCREENINFO, &zx_fb_info))
        return -1;

    /* width x stride is the layout with AICFB_ROTATE_90: width is the row
     * count and stride/2 is the pixels per row.  height x stride is not. */
    rt_snprintf(msg, sizeof(msg),
                "[zxdisp] fb %ux%u stride %u bpp %u smem %u\n",
                (unsigned)zx_fb_info.width, (unsigned)zx_fb_info.height,
                (unsigned)zx_fb_info.stride, (unsigned)zx_fb_info.bits_per_pixel,
                (unsigned)zx_fb_info.smem_len);
    zxring_puts(msg);
    return 0;
}

/* Copy a decoded rect into the framebuffer.  Rows are `stride` bytes apart and
 * hold pixels_per_row pixels -- not `width`, which is the row count here. */
#if PUD_DISP_DECODER_TYPE != PUD_DECODER_JPEG
static void zx_fb_blit(rt_uint16_t xs, rt_uint16_t ys, rt_uint16_t xe,
                       rt_uint16_t ye, const rt_uint16_t *px)
{
    rt_uint16_t *base = (rt_uint16_t *)zx_fb_info.framebuffer;
    rt_uint16_t w = xe - xs + 1;
    rt_uint32_t y;

    for (y = ys; y <= ye; y++) {
        rt_uint16_t *row = (rt_uint16_t *)((rt_uint8_t *)base + y * zx_fb_info.stride);

        rt_memcpy(row + xs, px, w * 2);
        px += w;
    }

    aicos_dcache_clean_invalid_range((ulong *)base,
                                     (ulong)ALIGN_UP(zx_fb_info.smem_len, CACHE_LINE_SIZE));
    {
        int index = 0;

        mpp_fb_ioctl(zx_fb, AICFB_PAN_DISPLAY, &index);
        mpp_fb_ioctl(zx_fb, AICFB_POWERON, 0);
        mpp_fb_ioctl(zx_fb, AICFB_WAIT_FOR_VSYNC, 0);
    }
}
#endif

static int zx_jpeg_decode(const rt_uint8_t *payload, rt_uint32_t len)
{
    struct decode_config config = {
        .pix_fmt = MPP_FMT_NV12,
        .bitstream_buffer_size = (int)((len + 1023u) & ~1023u),
        .packet_count = 1,
        .extra_frame_num = 0,
    };
    struct mpp_decoder *decoder;
    struct mpp_packet packet = {0};
    struct mpp_frame frame = {0};
    struct mpp_ge *ge;
    struct ge_bitblt blt = {0};
    int ret;

    decoder = mpp_decoder_create(MPP_CODEC_VIDEO_DECODER_MJPEG);
    if (!decoder)
        return -1;
    ret = mpp_decoder_init(decoder, &config);
    if (ret < 0)
        goto out_decoder;
    ret = mpp_decoder_get_packet(decoder, &packet, (int)len);
    if (ret < 0)
        goto out_decoder;
    rt_memcpy(packet.data, payload, len);
    packet.size = (int)len;
    packet.flag = PACKET_FLAG_EOS;
    ret = mpp_decoder_put_packet(decoder, &packet);
    if (ret < 0)
        goto out_decoder;
    ret = mpp_decoder_decode(decoder);
    if (ret < 0)
        goto out_decoder;
    ret = mpp_decoder_get_frame(decoder, &frame);
    if (ret < 0)
        goto out_decoder;

    ge = mpp_ge_open();
    if (!ge) {
        ret = -1;
        goto out_frame;
    }
    blt.src_buf = frame.buf;
    blt.dst_buf.buf_type = MPP_PHY_ADDR;
    blt.dst_buf.phy_addr[0] = (unsigned long)zx_fb_info.framebuffer;
    blt.dst_buf.format = zx_fb_info.format;
    blt.dst_buf.stride[0] = zx_fb_info.stride;
    blt.dst_buf.size.width = zx_fb_info.height;
    blt.dst_buf.size.height = zx_fb_info.width;
    blt.dst_buf.crop_en = 1;
    blt.dst_buf.crop.x = 0;
    blt.dst_buf.crop.y = 0;
    blt.dst_buf.crop.width = frame.buf.crop.width;
    blt.dst_buf.crop.height = frame.buf.crop.height;
    ret = mpp_ge_bitblt(ge, &blt);
    if (ret == 0)
        ret = mpp_ge_emit(ge);
    if (ret == 0)
        ret = mpp_ge_sync(ge);
    mpp_ge_close(ge);
    if (ret == 0) {
        int index = 0;

        aicos_dcache_clean_invalid_range(
            (ulong *)zx_fb_info.framebuffer,
            (ulong)ALIGN_UP(zx_fb_info.smem_len, CACHE_LINE_SIZE));
        mpp_fb_ioctl(zx_fb, AICFB_PAN_DISPLAY, &index);
        mpp_fb_ioctl(zx_fb, AICFB_POWERON, 0);
        mpp_fb_ioctl(zx_fb, AICFB_WAIT_FOR_VSYNC, 0);
    }

out_frame:
    mpp_decoder_put_frame(decoder, &frame);
out_decoder:
    mpp_decoder_destory(decoder);
    return ret;
}

static void zx_logo_word(const rt_uint8_t glyphs[3][7], unsigned x,
                         unsigned y, unsigned scale, rt_uint16_t color)
{
    unsigned letter, row, column, dx, dy;

    for (letter = 0; letter < 3; letter++) {
        for (row = 0; row < 7; row++) {
            for (column = 0; column < 5; column++) {
                if (!(glyphs[letter][row] & (1u << (4 - column))))
                    continue;
                for (dy = 0; dy < scale; dy++) {
                    rt_uint16_t *pixels = (rt_uint16_t *)
                        ((rt_uint8_t *)zx_fb_info.framebuffer +
                         (y + row * scale + dy) * zx_fb_info.stride);

                    for (dx = 0; dx < scale; dx++)
                        pixels[x + (letter * 6 + column) * scale + dx] = color;
                }
            }
        }
    }
}

static rt_uint16_t zx_logo_background(unsigned x, unsigned y,
                                      unsigned width, unsigned height)
{
    unsigned ref_x = x * 800 / width;
    unsigned ref_y = y * 480 / height;
    int dx = (int)ref_x - 400;
    int dy = (int)ref_y - 215;
    unsigned distance = dx * dx + dy * dy;
    unsigned glow = distance < 100000 ? (100000 - distance) / 2500 : 0;
    unsigned red = 6 + ref_y / 80;
    unsigned green = 10 + glow;
    unsigned blue = 24 + glow + ref_x / 40;

    /* Faint grid and diagonal traces frame the central mark. */
    if (ref_x % 40 == 0 || ref_y % 40 == 0) {
        green += 3;
        blue += 4;
    }
    if ((ref_x < 180 || ref_x > 620) && (ref_x + ref_y) % 160 < 2) {
        green += 22;
        blue += 28;
    }
    if ((ref_y == 36 || ref_y == 443) && ref_x >= 40 && ref_x < 760)
        return 0x1928;
    if (ref_y >= 36 && ref_y < 39 && ref_x >= 40 && ref_x < 110)
        return 0x05fa;
    if (ref_y >= 441 && ref_y < 444 && ref_x >= 690 && ref_x < 760)
        return 0x749f;

    /* A small monitor emblem above the title, with a luminous cyan outline. */
    if (ref_x >= 375 && ref_x < 425 && ref_y >= 81 && ref_y < 115) {
        if (ref_x < 378 || ref_x >= 422 || ref_y < 84 || ref_y >= 112)
            return 0x07ff;
        return 0x1148;
    }
    if ((ref_x >= 398 && ref_x < 402 && ref_y >= 115 && ref_y < 123) ||
        (ref_x >= 387 && ref_x < 413 && ref_y >= 123 && ref_y < 126))
        return 0x07ff;

    /* Thin accent line and connection indicator below the title. */
    if (ref_y >= 307 && ref_y < 309 && ref_x >= 270 && ref_x < 530)
        return ref_x < 400 ? 0x07ff : 0x749f;
    if (ref_y >= 353 && ref_y < 361 && ref_x >= 326 && ref_x < 334)
        return 0x07ff;

    return ((red >> 3) << 11) | ((green >> 2) << 5) | (blue >> 3);
}

static int zx_show_bootlogo(void)
{
    static const rt_uint8_t pud[3][7] = {
        {30, 17, 17, 30, 16, 16, 16}, /* P */
        {17, 17, 17, 17, 17, 17, 14}, /* U */
        {30, 17, 17, 17, 17, 17, 30}, /* D */
    };
    static const rt_uint8_t usb[3][7] = {
        {17, 17, 17, 17, 17, 17, 14}, /* U */
        {15, 16, 16, 14, 1, 1, 30},  /* S */
        {30, 17, 17, 30, 17, 17, 30}, /* B */
    };
    unsigned width = zx_fb_info.height;
    unsigned height = zx_fb_info.width;
    unsigned scale, left, top, x, y;
    int index = 0;
    int ret;

    /* This PUD target uses the rotated RGB565 layout, not panel coordinates. */
    if (!zx_fb_info.framebuffer || zx_fb_info.format != MPP_FMT_RGB_565 ||
        zx_fb_info.bits_per_pixel != 16 || width < 80 || height < 80 ||
        zx_fb_info.stride < width * 2 ||
        height > zx_fb_info.smem_len / zx_fb_info.stride)
        return -RT_EINVAL;

    scale = width / 50;
    if (scale > height / 24)
        scale = height / 24;
    left = (width - 17 * scale) / 2;
    top = (height - 9 * scale) / 2;
    for (y = 0; y < height; y++) {
        rt_uint16_t *pixels = (rt_uint16_t *)
            ((rt_uint8_t *)zx_fb_info.framebuffer + y * zx_fb_info.stride);

        for (x = 0; x < width; x++)
            pixels[x] = zx_logo_background(x, y, width, height);
    }
    zx_logo_word(pud, left + 2, top + 2, scale, 0x126d);
    zx_logo_word(pud, left, top, scale, 0xefbf);
    zx_logo_word(usb, (width - 17 * (scale / 3)) / 2,
                 height * 7 / 10, scale / 3, 0x8e9e);

    aicos_dcache_clean_invalid_range(
        (ulong *)zx_fb_info.framebuffer,
        (ulong)ALIGN_UP(zx_fb_info.smem_len, CACHE_LINE_SIZE));
    ret = mpp_fb_ioctl(zx_fb, AICFB_PAN_DISPLAY, &index);
    if (ret == 0)
        ret = mpp_fb_ioctl(zx_fb, AICFB_POWERON, 0);
    if (ret == 0)
        ret = mpp_fb_ioctl(zx_fb, AICFB_WAIT_FOR_VSYNC, 0);
    return ret;
}

static void zx_disp_task(void *arg)
{
    (void)arg;

    /* The display task owns both startup painting and subsequent USB frames. */
    if (zx_show_bootlogo() == 0)
        zxring_puts("[zxdisp] bootlogo shown\n");
    else
        zxring_puts("[zxdisp] bootlogo failed\n");

    zx_disp_running = true;

    for (;;) {
        rt_int32_t timeout = RT_WAITING_FOREVER;
        const struct zx_band *band;
        rt_base_t level;

#ifdef LPKG_CHERRYUSB_DEVICE_PUD
        if (!pud_ep1_resume())
            timeout = rt_tick_from_millisecond(ZX_EP1_RETRY_MS);
#endif
        /* Two submissions can share one wake event. Drain the FIFO before waiting. */
        if (!zx_bands_used) {
            rt_event_recv(&zx_disp_event, ZX_DISP_WAKE,
                          RT_EVENT_FLAG_OR | RT_EVENT_FLAG_CLEAR, timeout, RT_NULL);
            continue;
        }

        band = &zx_bands[zx_band_read];

#if PUD_DISP_DECODER_TYPE == PUD_DECODER_JPEG
        if (band->xs == 0 && band->ys == 0 &&
            band->xe == zx_fb_info.height - 1 && band->ye == zx_fb_info.width - 1 &&
            zx_jpeg_decode(band->payload, band->len) == 0) {
            zx_disp_drawn++;
        } else {
            zx_disp_decode_failed++;
            zxring_puts("[zxdisp] jpeg decode failed\n");
        }
#else
        size_t got = rgb565_qoi_decompress(band->payload, band->len, zx_fb_buf,
                                          ZX_BAND_MAX_PIXELS);

        if (got == (size_t)(band->xe - band->xs + 1) * (band->ye - band->ys + 1)) {
            zx_fb_blit(band->xs, band->ys, band->xe, band->ye, zx_fb_buf);
            zx_disp_drawn++;
        } else {
            zx_disp_decode_failed++;
            zxring_puts("[zxdisp] qoi decode failed\n");
        }
#endif

        /* Keep the slot owned by the task until it has finished using it. */
        level = rt_hw_interrupt_disable();
        zx_band_read = (zx_band_read + 1) % ZX_BAND_SLOTS;
        zx_bands_used--;
        rt_hw_interrupt_enable(level);
    }
}

bool zx_pud_disp_slot_available(void)
{
    return zx_disp_running && zx_bands_used < ZX_BAND_SLOTS;
}

void zx_pud_disp_wake(void)
{
    rt_event_send(&zx_disp_event, ZX_DISP_WAKE);
}

/* Called from the EP1 completion callback: copy and hand over, nothing else. */
void zx_pud_disp_submit(rt_uint16_t xs, rt_uint16_t ys, rt_uint16_t xe,
                        rt_uint16_t ye, const rt_uint8_t *payload, rt_uint32_t len)
{
    struct zx_band *band = &zx_bands[zx_band_write];
#if PUD_DISP_DECODER_TYPE != PUD_DECODER_JPEG
    rt_uint32_t width;
    rt_uint32_t height;
#endif

#if PUD_DISP_DECODER_TYPE == PUD_DECODER_JPEG
    if (xs != 0 || ys != 0 || xe != zx_fb_info.height - 1 ||
        ye != zx_fb_info.width - 1) {
        zx_disp_dropped++;
        return;
    }
#else
    if (xe < xs || ye < ys ||
        xe >= zx_fb_info.height || ye >= zx_fb_info.width) {
        zx_disp_dropped++;
        return;
    }

    width = (rt_uint32_t)xe - xs + 1;
    height = (rt_uint32_t)ye - ys + 1;
    if (width * height > ZX_BAND_MAX_PIXELS) {
        zx_disp_dropped++;
        return;
    }
#endif
    if (!zx_pud_disp_slot_available() || len > sizeof(band->payload)) {
        zx_disp_dropped++;
        return;
    }
    band->xs = xs;
    band->ys = ys;
    band->xe = xe;
    band->ye = ye;
    band->len = len;
    rt_memcpy(band->payload, payload, len);
    zx_band_write = (zx_band_write + 1) % ZX_BAND_SLOTS;
    zx_bands_used++;
    zx_disp_submitted++;
    zx_pud_disp_wake();
}

static int zx_disp_stats(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    rt_kprintf("submitted %u drawn %u dropped %u decode_failed %u\n",
               (unsigned)zx_disp_submitted, (unsigned)zx_disp_drawn,
               (unsigned)zx_disp_dropped, (unsigned)zx_disp_decode_failed);
    return 0;
}
MSH_CMD_EXPORT_ALIAS(zx_disp_stats, zxdisp_stats, display decoder counters);

static int zx_pud_disp_init(void)
{
    char msg[96];
    rt_err_t err;

    if (zx_fb_open()) {
        zxring_puts("[zxdisp] framebuffer open failed\n");
        return -1;
    }
    err = rt_event_init(&zx_disp_event, "zxdisp", RT_IPC_FLAG_FIFO);
    if (err != RT_EOK) {
        zxring_puts("[zxdisp] wake event init failed\n");
        return err;
    }

    err = rt_thread_init(&zx_disp_thread, "zxdisp", zx_disp_task, RT_NULL,
                         zx_disp_stack, sizeof(zx_disp_stack), 21, 10);
    if (err != RT_EOK) {
        rt_event_detach(&zx_disp_event);
        rt_snprintf(msg, sizeof(msg), "[zxdisp] thread init failed: %d\n", err);
        zxring_puts(msg);
        return -1;
    }
    err = rt_thread_startup(&zx_disp_thread);
    rt_snprintf(msg, sizeof(msg), "[zxdisp] started (startup=%d)\n", err);
    zxring_puts(msg);
    return err;
}
INIT_APP_EXPORT(zx_pud_disp_init);
