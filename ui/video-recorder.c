/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Video recorder and screenshot helper for QEMU UI.
 *
 * Records the contents of a QemuConsole to an uncompressed AVI file
 * and captures single-frame screenshots as PNG or PPM.
 */
#include "qemu/osdep.h"
#include "qemu/timer.h"
#include "ui/video-recorder.h"
#include "ui/console.h"
#include "ui/surface.h"
#include "qapi/error.h"
#include "qemu/error-report.h"

#include <png.h>

#define VIDEO_RECORDER_DEFAULT_FPS 10

struct VideoRecorder {
    QemuConsole *con;
    QEMUTimer *timer;
    int fps;
    int frame_count;
    int width;
    int height;
    FILE *fp;
    char *filename;
    bool active;
    uint64_t movi_start;
    uint64_t movi_size_pos;
    uint64_t riff_size_pos;
};

static void write_le32(FILE *fp, uint32_t v)
{
    uint8_t b[4] = {
        v & 0xff, (v >> 8) & 0xff, (v >> 16) & 0xff, (v >> 24) & 0xff
    };
    fwrite(b, 1, 4, fp);
}

static void write_le16(FILE *fp, uint16_t v)
{
    uint8_t b[2] = { v & 0xff, (v >> 8) & 0xff };
    fwrite(b, 1, 2, fp);
}

static void write_fourcc(FILE *fp, const char *cc)
{
    fwrite(cc, 1, 4, fp);
}

static void write_avi_header(VideoRecorder *vr)
{
    FILE *fp = vr->fp;
    int width = vr->width;
    int height = vr->height;
    uint32_t usec_per_frame = 1000000 / vr->fps;
    uint32_t frame_size = width * height * 3;
    uint32_t max_bytes_per_sec = frame_size * vr->fps;

    write_fourcc(fp, "RIFF");
    vr->riff_size_pos = ftell(fp);
    write_le32(fp, 0);
    write_fourcc(fp, "AVI ");

    write_fourcc(fp, "LIST");
    write_le32(fp, 4 + (8 + 56) + (8 + 4 + (8 + 56) + (8 + 40)));
    write_fourcc(fp, "hdrl");

    write_fourcc(fp, "avih");
    write_le32(fp, 56);
    write_le32(fp, usec_per_frame);
    write_le32(fp, max_bytes_per_sec);
    write_le32(fp, 0);
    write_le32(fp, 0x10);
    write_le32(fp, 0);
    write_le32(fp, 0);
    write_le32(fp, 1);
    write_le32(fp, frame_size);
    write_le32(fp, width);
    write_le32(fp, height);
    write_le32(fp, 0);
    write_le32(fp, 0);
    write_le32(fp, 0);
    write_le32(fp, 0);

    write_fourcc(fp, "LIST");
    write_le32(fp, 4 + (8 + 56) + (8 + 40));
    write_fourcc(fp, "strl");

    write_fourcc(fp, "strh");
    write_le32(fp, 56);
    write_fourcc(fp, "vids");
    write_fourcc(fp, "DIB ");
    write_le32(fp, 0);
    write_le32(fp, 0);
    write_le32(fp, 0);
    write_le32(fp, 1);
    write_le32(fp, vr->fps);
    write_le32(fp, 0);
    write_le32(fp, 0);
    write_le32(fp, 0xffffffff);
    write_le32(fp, frame_size);
    write_le16(fp, 0);
    write_le16(fp, 0);
    write_le16(fp, 0);
    write_le16(fp, 0);
    write_le16(fp, 0);
    write_le16(fp, 0);
    write_le16(fp, width & 0xffff);
    write_le16(fp, height & 0xffff);

    write_fourcc(fp, "strf");
    write_le32(fp, 40);
    write_le32(fp, width);
    write_le32(fp, height);
    write_le16(fp, 1);
    write_le16(fp, 24);
    write_le32(fp, 0);
    write_le32(fp, frame_size);
    write_le32(fp, 0);
    write_le32(fp, 0);
    write_le32(fp, 0);
    write_le32(fp, 0);

    write_fourcc(fp, "LIST");
    vr->movi_size_pos = ftell(fp);
    write_le32(fp, 0);
    write_fourcc(fp, "movi");
    vr->movi_start = ftell(fp);
}

static void write_avi_trailer(VideoRecorder *vr)
{
    FILE *fp = vr->fp;
    long end = ftell(fp);
    long movi_data_size = end - vr->movi_start;

    if (vr->frame_count == 0) {
        return;
    }

    fseek(fp, vr->movi_size_pos, SEEK_SET);
    write_le32(fp, movi_data_size);

    fseek(fp, vr->riff_size_pos, SEEK_SET);
    write_le32(fp, end - 8);

    fseek(fp, end, SEEK_SET);
}

static int convert_surface_to_bgr24(QemuConsole *con, uint8_t *dst,
                                     int width, int height)
{
    DisplaySurface *surface = qemu_console_surface(con);
    if (!surface) {
        return -1;
    }

    int src_stride = surface_stride(surface);
    const uint8_t *src = surface_data(surface);
    pixman_format_code_t fmt = surface_format(surface);
    int bpp = surface_bytes_per_pixel(surface);

    for (int y = 0; y < height; y++) {
        const uint8_t *srow = src + y * src_stride;
        uint8_t *drow = dst + (height - 1 - y) * width * 3;
        for (int x = 0; x < width; x++) {
            uint32_t pixel = 0;
            switch (bpp) {
            case 1:
                pixel = srow[x];
                break;
            case 2:
                pixel = ((const uint16_t *)srow)[x];
                break;
            case 4:
                pixel = ((const uint32_t *)srow)[x];
                break;
            default:
                return -1;
            }
            uint8_t r, g, b;
            switch (fmt) {
            case PIXMAN_a8r8g8b8:
            case PIXMAN_x8r8g8b8:
                r = (pixel >> 16) & 0xff;
                g = (pixel >> 8) & 0xff;
                b = pixel & 0xff;
                break;
            case PIXMAN_a8b8g8r8:
            case PIXMAN_x8b8g8r8:
            case PIXMAN_b8g8r8a8:
            case PIXMAN_b8g8r8x8:
                r = pixel & 0xff;
                g = (pixel >> 8) & 0xff;
                b = (pixel >> 16) & 0xff;
                break;
            case PIXMAN_r5g6b5:
                r = ((pixel >> 11) & 0x1f) << 3;
                g = ((pixel >> 5) & 0x3f) << 2;
                b = (pixel & 0x1f) << 3;
                break;
            default:
                return -1;
            }
            drow[x * 3 + 0] = b;
            drow[x * 3 + 1] = g;
            drow[x * 3 + 2] = r;
        }
    }
    return 0;
}

static void video_recorder_timer_cb(void *opaque)
{
    VideoRecorder *vr = opaque;
    QemuConsole *con = vr->con;
    int width = vr->width;
    int height = vr->height;
    uint8_t *frame_buf;

    if (!vr->active || !vr->fp) {
        return;
    }

    frame_buf = g_malloc(width * height * 3);
    if (convert_surface_to_bgr24(con, frame_buf, width, height) == 0) {
        write_fourcc(vr->fp, "00db");
        write_le32(vr->fp, width * height * 3);
        fwrite(frame_buf, 1, width * height * 3, vr->fp);
        if ((width * height * 3) & 1) {
            uint8_t pad = 0;
            fwrite(&pad, 1, 1, vr->fp);
        }
        vr->frame_count++;
    }
    g_free(frame_buf);

    timer_mod(vr->timer,
              qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + 1000 / vr->fps);
}

VideoRecorder *video_recorder_create(QemuConsole *con)
{
    VideoRecorder *vr = g_new0(VideoRecorder, 1);
    vr->con = con;
    object_ref(OBJECT(con));
    return vr;
}

void video_recorder_free(VideoRecorder *vr)
{
    if (!vr) {
        return;
    }
    if (vr->active) {
        video_recorder_stop(vr);
    }
    if (vr->timer) {
        timer_free(vr->timer);
    }
    object_unref(OBJECT(vr->con));
    g_free(vr->filename);
    g_free(vr);
}

bool video_recorder_is_active(VideoRecorder *vr)
{
    return vr && vr->active;
}

int video_recorder_start(VideoRecorder *vr, const char *filename,
                         int fps, Error **errp)
{
    DisplaySurface *surface;

    if (vr->active) {
        error_setg(errp, "Video recording already active");
        return -1;
    }

    if (fps <= 0) {
        fps = VIDEO_RECORDER_DEFAULT_FPS;
    }

    surface = qemu_console_surface(vr->con);
    if (!surface) {
        error_setg(errp, "No display surface available for recording");
        return -1;
    }

    vr->width = surface_width(surface);
    vr->height = surface_height(surface);
    vr->fps = fps;
    vr->frame_count = 0;

    vr->fp = fopen(filename, "wb");
    if (!vr->fp) {
        error_setg(errp, "Could not open '%s' for writing: %s",
                   filename, strerror(errno));
        return -1;
    }

    g_free(vr->filename);
    vr->filename = g_strdup(filename);

    write_avi_header(vr);

    vr->timer = timer_new_ms(QEMU_CLOCK_REALTIME,
                             video_recorder_timer_cb, vr);
    timer_mod(vr->timer,
              qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + 1000 / fps);

    vr->active = true;
    return 0;
}

void video_recorder_stop(VideoRecorder *vr)
{
    if (!vr->active) {
        return;
    }
    vr->active = false;

    if (vr->timer) {
        timer_free(vr->timer);
        vr->timer = NULL;
    }

    if (vr->fp) {
        write_avi_trailer(vr);
        fclose(vr->fp);
        vr->fp = NULL;
        error_report("Video recording stopped: %s (%d frames)",
                     vr->filename, vr->frame_count);
    }
}

static bool save_png(QemuConsole *con, const char *filename, Error **errp)
{
    DisplaySurface *surface = qemu_console_surface(con);
    if (!surface) {
        error_setg(errp, "No display surface available");
        return false;
    }

    int width = surface_width(surface);
    int height = surface_height(surface);
    int stride = surface_stride(surface);
    pixman_format_code_t fmt = surface_format(surface);

    if (fmt != PIXMAN_a8r8g8b8 && fmt != PIXMAN_x8r8g8b8) {
        error_setg(errp, "Unsupported surface format for PNG: %d", fmt);
        return false;
    }

    FILE *fp = fopen(filename, "wb");
    if (!fp) {
        error_setg(errp, "Could not open '%s': %s", filename, strerror(errno));
        return false;
    }

    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING,
                                               NULL, NULL, NULL);
    if (!png) {
        fclose(fp);
        error_setg(errp, "png_create_write_struct failed");
        return false;
    }
    png_infop info = png_create_info_struct(png);
    if (!info) {
        png_destroy_write_struct(&png, NULL);
        fclose(fp);
        error_setg(errp, "png_create_info_struct failed");
        return false;
    }
    if (setjmp(png_jmpbuf(png))) {
        png_destroy_write_struct(&png, &info);
        fclose(fp);
        error_setg(errp, "PNG write failed");
        return false;
    }
    png_init_io(png, fp);
    png_set_IHDR(png, info, width, height, 8, PNG_COLOR_TYPE_RGB,
                 PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT,
                 PNG_FILTER_TYPE_DEFAULT);
    png_write_info(png, info);

    uint8_t *row = g_malloc(width * 3);
    const uint8_t *data = surface_data(surface);
    for (int y = 0; y < height; y++) {
        const uint32_t *srow = (const uint32_t *)(data + y * stride);
        for (int x = 0; x < width; x++) {
            uint32_t p = srow[x];
            row[x * 3 + 0] = (p >> 16) & 0xff;
            row[x * 3 + 1] = (p >> 8) & 0xff;
            row[x * 3 + 2] = p & 0xff;
        }
        png_write_row(png, row);
    }
    g_free(row);
    png_write_end(png, NULL);
    png_destroy_write_struct(&png, &info);
    fclose(fp);
    return true;
}

int video_recorder_screenshot(QemuConsole *con, const char *filename,
                              Error **errp)
{
    const char *dot = strrchr(filename, '.');
    bool is_png = dot && strcmp(dot, ".png") == 0;

    if (is_png) {
        if (save_png(con, filename, errp)) {
            return 0;
        }
        return -1;
    }

    DisplaySurface *surface = qemu_console_surface(con);
    if (!surface) {
        error_setg(errp, "No display surface available");
        return -1;
    }

    int width = surface_width(surface);
    int height = surface_height(surface);
    int stride = surface_stride(surface);
    pixman_format_code_t fmt = surface_format(surface);

    FILE *fp = fopen(filename, "wb");
    if (!fp) {
        error_setg(errp, "Could not open '%s': %s", filename, strerror(errno));
        return -1;
    }

    fprintf(fp, "P6\n%d %d\n255\n", width, height);
    const uint8_t *data = surface_data(surface);
    for (int y = 0; y < height; y++) {
        const uint8_t *srow = data + y * stride;
        for (int x = 0; x < width; x++) {
            uint8_t rgb[3];
            if (fmt == PIXMAN_a8r8g8b8 || fmt == PIXMAN_x8r8g8b8) {
                const uint32_t *p = (const uint32_t *)srow;
                rgb[0] = (p[x] >> 16) & 0xff;
                rgb[1] = (p[x] >> 8) & 0xff;
                rgb[2] = p[x] & 0xff;
            } else if (fmt == PIXMAN_a8b8g8r8 || fmt == PIXMAN_x8b8g8r8) {
                const uint32_t *p = (const uint32_t *)srow;
                rgb[0] = p[x] & 0xff;
                rgb[1] = (p[x] >> 8) & 0xff;
                rgb[2] = (p[x] >> 16) & 0xff;
            } else {
                fclose(fp);
                error_setg(errp, "Unsupported surface format: %d", fmt);
                return -1;
            }
            fwrite(rgb, 1, 3, fp);
        }
    }
    fclose(fp);
    return 0;
}
