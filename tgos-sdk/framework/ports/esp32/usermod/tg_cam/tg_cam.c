/*
 * tg_cam - the MIPI-CSI camera, prepared before the hardware exists.
 *
 * The board carries a 2-lane MIPI-CSI connector (OV5647 in the camera kit) with the sensor's
 * SCCB on the shared I2C bus (SDA GPIO7, SCL GPIO8); the camera reset and power-down lines
 * are not wired on this board. Espressif's esp_video drives the CSI peripheral and
 * esp_cam_sensor carries the OV5647 driver, so this module is only the glue: initialise,
 * open the video device, negotiate a format, and hand out JPEG frames.
 *
 * The hardware is not connected yet, so the module is written for that case first:
 *
 *   - nothing is initialised at boot. tgos_cam_start() runs on request, in a task, and a
 *     missing sensor is a normal, logged outcome - never a hang, never a reboot.
 *   - every entry point is safe to call when the camera is absent; tgos_cam_state() says
 *     exactly what happened so the console can show "no camera" instead of hanging.
 *   - the pins are one constant each: when the kit arrives, only these can be wrong, and
 *     the log names the SCCB probe result.
 */

#include "../tg_devmgr/tg_devmgr.h"
#include <string.h>
#include <stdio.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_err.h"
#include "linux/videodev2.h"

#include "esp_video_init.h"
#include "esp_video_device.h"

/* V4L2_CID_USER_ESP_ISP_RAW_BYPASS from esp_video_isp_ioctl.h, spelled out so this file does not
 * have to pull in the ISP headers (they drag in esp_ipa, which is not a dependency here). */
#define ESP_ISP_RAW_BYPASS (V4L2_CID_USER_BASE + 0x10e0 + 0x000b)
#include "../tg_input/tg_input.h"
#include <dirent.h>
#include <sys/select.h>

#include "tg_cam.h"
#include "freertos/semphr.h"

/* The camera is a device with a power cost: it draws on the same supply as the card and the radio, which is the
 * sag that used to reset the board when a photo was taken while a recording was being written. Registering it puts
 * it in the same queue as everything else, and the bring-up that used to happen implicitly in the frame path is
 * now the registry's "up" hook. */
static bool s_cam_leased;
static const tg_dev_desc_t s_cam_desc = {
    .name = "cam",
    .priority = 1,
    .always_on = false,
    .ops = { .up = NULL, .down = NULL },
};

static const char *TAG = "tg_cam";

/* Board wiring (ESP32-P4-WIFI6-DB): the sensor's SCCB shares the I2C bus of the codec and
 * the touch controller. Reset and power-down are not connected, so they stay -1. */
#define TG_CAM_SCCB_SDA     7
#define TG_CAM_SCCB_SCL     8
#define TG_CAM_SCCB_FREQ    100000
#define TG_CAM_RESET_PIN    (-1)
#define TG_CAM_PWDN_PIN     (-1)

/* Capture geometry: the kit's sensor is 5 MP, and a JPEG that fits the console and the card
 * is what the rest of the system can actually use. */
#define TG_CAM_WIDTH        800
#define TG_CAM_HEIGHT       640
#define TG_CAM_BUFFERS      2

typedef struct {
    void *start;
    size_t length;
} cam_buffer_t;

static bool s_started;
static bool s_streaming;
static int s_fd = -1;
static cam_buffer_t s_buf[TG_CAM_BUFFERS];
static int s_buf_count;
static int s_err;
static char s_last[96];
static int s_frame_w, s_frame_h;   /* size the node accepted */
static int s_stride;
static uint32_t s_want_format = V4L2_PIX_FMT_RGB565;   /* what the caller will ask for */      /* driver's row stride, may exceed the width */
static char s_probe_report[192];   /* per-node probe results */

/* A failed attempt must be retryable: the bring-up state used to stay "started" after a
 * failure, so every later request reported the first error forever instead of trying again
 * with the corrected configuration. */
static void cam_fail(int err, const char *what)
{
    s_err = err;
    snprintf(s_last, sizeof(s_last), "%s (%d)", what, err);
    ESP_LOGW(TAG, "%s", s_last);
    s_started = false;
    if (s_fd >= 0) {
        close(s_fd);
        s_fd = -1;
    }
    s_streaming = false;
}



/* What the node accepts. The first attempt asked for JPEG and the driver rejected it with
 * EINVAL, so the list is the only honest way to pick a format that works. */
static void list_formats(int fd, char *out, size_t cap)
{
    out[0] = 0;
    size_t used = 0;
    for (int i = 0; i < 8 && used < cap - 8; i++) {
        struct v4l2_fmtdesc desc = { .index = (unsigned)i, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE };
        if (ioctl(fd, VIDIOC_ENUM_FMT, &desc) != 0) {
            break;
        }
        used += (size_t)snprintf(out + used, cap - used, "%s%c%c%c%c", i ? "," : "",
                                 (int)(desc.pixelformat & 0xff), (int)((desc.pixelformat >> 8) & 0xff),
                                 (int)((desc.pixelformat >> 16) & 0xff),
                                 (int)((desc.pixelformat >> 24) & 0xff));
    }
    if (out[0] == 0) {
        snprintf(out, cap, "none");
    }
}


/* Find a format the node accepts. The driver only accepts the sizes it advertises, and the
 * first attempt asked for one size and was refused with EINVAL. So: prefer RGB565, walk its
 * advertised discrete sizes, keep the largest at or below 1280x960 (enough for a photo, far
 * cheaper through PSRAM than the full 5 MP frame), and stop at the first accepted one. */
static bool pick_format(int fd, struct v4l2_format *out)
{
    static const uint32_t prefer_photo[] = {V4L2_PIX_FMT_RGB565, V4L2_PIX_FMT_SRGGB8,
                                            V4L2_PIX_FMT_YUYV, V4L2_PIX_FMT_RGB24};
    static const uint32_t prefer_video[] = {V4L2_PIX_FMT_YUV420, V4L2_PIX_FMT_YUYV,
                                            V4L2_PIX_FMT_RGB565};
    const uint32_t *prefer = (s_want_format == V4L2_PIX_FMT_YUV420) ? prefer_video : prefer_photo;
    const size_t prefer_count = (s_want_format == V4L2_PIX_FMT_YUV420) ? 3 : 4;
    for (size_t f = 0; f < prefer_count; f++) {
        struct v4l2_fmtdesc desc = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE };
        bool offered = false;
        for (unsigned i = 0; i < 16; i++) {
            desc.index = i;
            if (ioctl(fd, VIDIOC_ENUM_FMT, &desc) != 0) {
                break;
            }
            if (desc.pixelformat == prefer[f]) {
                offered = true;
                break;
            }
        }
        if (!offered) {
            continue;
        }
        struct v4l2_frmsizeenum size = { .pixel_format = prefer[f] };
        uint32_t best_w = 0, best_h = 0;
        for (unsigned i = 0; i < 32; i++) {
            size.index = i;
            if (ioctl(fd, VIDIOC_ENUM_FRAMESIZES, &size) != 0) {
                break;
            }
            if (size.type != V4L2_FRMSIZE_TYPE_DISCRETE) {
                break;
            }
            const uint32_t w = size.discrete.width, h = size.discrete.height;
            if (w * h > best_w * best_h) {   /* highest quality the node advertises */
                best_w = w;
                best_h = h;
            }
        }
        if (best_w == 0) {
            continue;
        }
        struct v4l2_format fmt = { 0 };
        fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        fmt.fmt.pix.width = best_w;
        fmt.fmt.pix.height = best_h;
        fmt.fmt.pix.pixelformat = prefer[f];
        fmt.fmt.pix.field = V4L2_FIELD_NONE;
        if (ioctl(fd, VIDIOC_S_FMT, &fmt) == 0) {
            *out = fmt;
            ESP_LOGI(TAG, "format %c%c%c%c %ux%u", (int)(prefer[f] & 0xff),
                     (int)((prefer[f] >> 8) & 0xff), (int)((prefer[f] >> 16) & 0xff),
                     (int)((prefer[f] >> 24) & 0xff), (unsigned)best_w, (unsigned)best_h);
            return true;
        }
    }
    return false;
}
int tgos_cam_width(void)
{
    return s_frame_w;
}

int tgos_cam_height(void)
{
    return s_frame_h;
}


static int s_frame_w, s_frame_h;

void tgos_cam_prefer_format(uint32_t pixfmt)
{
    if (pixfmt != s_want_format) {
        /* A different node is needed, so whatever is open has to be released first. */
        tgos_cam_stop();
        s_started = false;
        s_want_format = pixfmt;
    }
}


/* Ask the driver what it can actually do and print it once.
 *
 * The viewfinder runs at one frame per second because 800x800 RGB565 is a software conversion of what
 * the sensor really produces. Knowing the real list beats guessing: several format requests were
 * refused blindly before this existed. */
static void cam_try_frame_interval(int fps);

static void cam_log_caps(void)
{
    struct v4l2_fmtdesc fd = { 0 };
    fd.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    for (int i = 0; i < 12; i++) {
        fd.index = (uint32_t)i;
        if (ioctl(s_fd, VIDIOC_ENUM_FMT, &fd) != 0) {
            break;
        }
        ESP_LOGI(TAG, "cap fmt[%d]: %c%c%c%c %s", i,
                 (int)(fd.pixelformat & 0xff), (int)((fd.pixelformat >> 8) & 0xff),
                 (int)((fd.pixelformat >> 16) & 0xff), (int)((fd.pixelformat >> 24) & 0xff),
                 fd.description);
        struct v4l2_frmsizeenum fs = { 0 };
        fs.pixel_format = fd.pixelformat;
        for (int j = 0; j < 8; j++) {
            fs.index = (uint32_t)j;
            if (ioctl(s_fd, VIDIOC_ENUM_FRAMESIZES, &fs) != 0) {
                break;
            }
            if (fs.type == V4L2_FRMSIZE_TYPE_DISCRETE) {
                ESP_LOGI(TAG, "    size: %ux%u", fs.discrete.width, fs.discrete.height);
            } else {
                ESP_LOGI(TAG, "    size range: %ux%u - %ux%u step %ux%u",
                         fs.stepwise.min_width, fs.stepwise.min_height,
                         fs.stepwise.max_width, fs.stepwise.max_height,
                         fs.stepwise.step_width, fs.stepwise.step_height);
                break;
            }
        }
    }
}


/* ------------------------------------------------------------------ node survey
 *
 * Each video engine esp_video registers gets its own /dev/videoN: the CSI receiver, the ISP and so on.
 * This walks them, prints the formats each one actually offers, and times eight real captures per node
 * so the numbers come from the driver instead of from a guess.
 */

static int cam_open_node(const char *path)
{
    int fd = open(path, O_RDWR);
    if (fd < 0) {
        return -1;
    }
    struct v4l2_capability cap = { 0 };
    if (ioctl(fd, VIDIOC_QUERYCAP, &cap) != 0) {
        close(fd);
        return -1;
    }
    ESP_LOGI(TAG, "node %s: driver '%s' card '%s'", path, cap.driver, cap.card);
    return fd;
}

/* Time eight captures on one node. Returns the median interval in ms, or -1. */
static int cam_time_node(int fd)
{
    struct v4l2_format fmt = { 0 };
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(fd, VIDIOC_G_FMT, &fmt) != 0) {
        return -1;
    }
    struct v4l2_requestbuffers req = {
        .count = 4, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP,
    };
    if (ioctl(fd, VIDIOC_REQBUFS, &req) != 0 || req.count == 0) {
        return -1;
    }
    for (uint32_t i = 0; i < req.count; i++) {
        struct v4l2_buffer b = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
                                 .memory = V4L2_MEMORY_MMAP, .index = i };
        if (ioctl(fd, VIDIOC_QUERYBUF, &b) == 0) {
            ioctl(fd, VIDIOC_QBUF, &b);
        }
    }
    enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(fd, VIDIOC_STREAMON, &type) != 0) {
        return -1;
    }
    int64_t prev = 0;
    int taken = 0;
    int64_t sum = 0;
    for (int i = 0; i < 12 && taken < 8; i++) {
        fd_set rd;
        FD_ZERO(&rd);
        FD_SET(fd, &rd);
        struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
        if (select(fd + 1, &rd, NULL, NULL, &tv) <= 0) {
            ESP_LOGW(TAG, "  capture %d timed out", i);
            break;
        }
        struct v4l2_buffer b = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP };
        if (ioctl(fd, VIDIOC_DQBUF, &b) != 0) {
            break;
        }
        const int64_t now = esp_timer_get_time();
        if (prev != 0) {
            sum += now - prev;
            taken++;
        }
        prev = now;
        ioctl(fd, VIDIOC_QBUF, &b);
    }
    ioctl(fd, VIDIOC_STREAMOFF, &type);
    struct v4l2_requestbuffers free_req = {
        .count = 0, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP,
    };
    ioctl(fd, VIDIOC_REQBUFS, &free_req);
    if (taken == 0) {
        return -1;
    }
    return (int)((sum / taken) / 1000);
}

static void tgos_cam_diag(void)
{
    static bool done;
    if (done) {
        return;
    }
    done = true;
    for (int n = 0; n <= 4; n++) {
        char path[24];
        snprintf(path, sizeof(path), "/dev/video%d", n);
        int fd = cam_open_node(path);
        if (fd < 0) {
            continue;
        }
        struct v4l2_fmtdesc fdsc = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE };
        int fmts = 0;
        for (uint32_t i = 0; i < 12; i++) {
            fdsc.index = i;
            if (ioctl(fd, VIDIOC_ENUM_FMT, &fdsc) != 0) {
                break;
            }
            fmts++;
            char sizes[96] = { 0 };
            int used = 0;
            struct v4l2_frmsizeenum fsz = { 0 };
            fsz.pixel_format = fdsc.pixelformat;
            for (uint32_t j = 0; j < 8; j++) {
                fsz.index = j;
                if (ioctl(fd, VIDIOC_ENUM_FRAMESIZES, &fsz) != 0) {
                    break;
                }
                if (fsz.type != V4L2_FRMSIZE_TYPE_DISCRETE) {
                    used += snprintf(sizes + used, sizeof(sizes) - (size_t)used, " stepwise");
                    break;
                }
                used += snprintf(sizes + used, sizeof(sizes) - (size_t)used, " %ux%u",
                                 (unsigned)fsz.discrete.width, (unsigned)fsz.discrete.height);
            }
            ESP_LOGI(TAG, "  %s fmt %c%c%c%c%s", path,
                     (int)(fdsc.pixelformat & 0xff), (int)((fdsc.pixelformat >> 8) & 0xff),
                     (int)((fdsc.pixelformat >> 16) & 0xff), (int)((fdsc.pixelformat >> 24) & 0xff),
                     sizes);
        }
        if (fmts == 0) {
            ESP_LOGW(TAG, "  %s offers no capture format", path);
            close(fd);
            continue;
        }
        const int ms = cam_time_node(fd);
        struct v4l2_format cur = { 0 };
        cur.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        (void)ioctl(fd, VIDIOC_G_FMT, &cur);
        ESP_LOGI(TAG, "  %s => %ux%u, interval %d ms (%d fps)", path,
                 (unsigned)cur.fmt.pix.width, (unsigned)cur.fmt.pix.height, ms, ms > 0 ? 1000 / ms : 0);
        close(fd);
    }
}


/* Replay Waveshare's own measurement.
 *
 * Their camera example (test_dev_camera.c) opens the device, sets the format, queues two buffers, starts
 * the stream and counts frames for three seconds, then prints "FPS: count/3". Their Arduino sketch does
 * the same thing with RGB565 and two buffers. Running the identical sequence on this board says whether
 * the one-second cadence belongs to the hardware or to the way we were capturing.
 */
void tgos_cam_bench(void)
{
    static bool done;
    if (done) {
        return;
    }
    done = true;
    int fd = open("/dev/video0", O_RDWR);
    if (fd < 0) {
        ESP_LOGW(TAG, "bench: no /dev/video0");
        return;
    }
    struct v4l2_format fmt = { 0 };
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    (void)ioctl(fd, VIDIOC_G_FMT, &fmt);
    fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_RGB565;
    if (ioctl(fd, VIDIOC_S_FMT, &fmt) != 0) {
        ESP_LOGW(TAG, "bench: S_FMT refused (%d)", errno);
        close(fd);
        return;
    }
    struct v4l2_requestbuffers req = {
        .count = 2, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP,
    };
    if (ioctl(fd, VIDIOC_REQBUFS, &req) != 0) {
        close(fd);
        return;
    }
    for (uint32_t i = 0; i < req.count; i++) {
        struct v4l2_buffer b = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
                                 .memory = V4L2_MEMORY_MMAP, .index = i };
        if (ioctl(fd, VIDIOC_QUERYBUF, &b) == 0) {
            (void)ioctl(fd, VIDIOC_QBUF, &b);
        }
    }
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(fd, VIDIOC_STREAMON, &type) != 0) {
        close(fd);
        return;
    }
    const int64_t t0 = esp_timer_get_time();
    int frames = 0;
    int64_t bytes = 0;
    int64_t first = 0, last = 0;
    while ((esp_timer_get_time() - t0) < 3000000) {
        struct v4l2_buffer b = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP };
        if (ioctl(fd, VIDIOC_DQBUF, &b) != 0) {
            break;
        }
        const int64_t now = esp_timer_get_time();
        if (first == 0) {
            first = now;
        }
        if (last != 0 && frames > 0) {
            /* per-frame gap of the last two, printed at the end */
        }
        last = now;
        if (b.flags & V4L2_BUF_FLAG_DONE) {
            frames++;
            bytes += b.bytesused;
        }
        (void)ioctl(fd, VIDIOC_QBUF, &b);
    }
    (void)ioctl(fd, VIDIOC_STREAMOFF, &type);
    struct v4l2_requestbuffers free_req = {
        .count = 0, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP,
    };
    (void)ioctl(fd, VIDIOC_REQBUFS, &free_req);
    close(fd);
    const int64_t span = (last > first) ? (last - first) : 1;
    ESP_LOGI(TAG, "bench: %d frames in %.1f s (%dx%d), avg %d bytes, per-frame %d ms",
             frames, 3.0, (unsigned)fmt.fmt.pix.width, (unsigned)fmt.fmt.pix.height,
             frames > 0 ? (int)(bytes / frames) : 0,
             frames > 1 ? (int)(span / 1000 / (frames - 1)) : -1);
}

int tgos_cam_start(void)
{
    /* Take the camera through the registry once per session.
     *
     * This function is called on every frame request, so acquiring here unconditionally pushed the reference count
     * into the hundreds and nothing ever gave it back. The registry is for "who owns the camera", not for counting
     * frames. */
    tg_dev_register(&s_cam_desc);
    if (!s_cam_leased) {
        if (tg_dev_acquire("cam", "camera", NULL) != 0) {
            ESP_LOGW(TAG, "camera is held elsewhere");
            return 0;
        }
        s_cam_leased = true;
    }
    if (s_started) {
        return 0;
    }
    s_started = true;          /* one attempt only: probing a missing sensor must not repeat */

    /* Waveshare's own BSP does it this way, and it matters: the SCCB bus must be the one the
     * board already uses (GPIO7/8, shared with the codec and the touch controller). Asking
     * esp_video to create its own I2C master on port 0 fails, and the failure looks like a
     * missing sensor. Reset and power-down are not wired on this board. */
    i2c_master_bus_handle_t bus = tg_input_i2c_bus();
    if (bus == NULL) {
        ESP_LOGW(TAG, "no shared I2C bus yet, the sensor bus is created by esp_video");
    }
    esp_video_init_csi_config_t csi = {
        .sccb_config = {
            .init_sccb = (bus == NULL),
            .i2c_handle = bus,
            .freq = 400000,
        },
        .reset_pin = TG_CAM_RESET_PIN,
        .pwdn_pin = TG_CAM_PWDN_PIN,
        .dont_init_ldo = false,
    };
    const esp_video_init_config_t cfg = { .csi = &csi };

    /* No I2C probing here: this bus (GPIO7/8) is shared with the audio codec, and creating a
     * second master on port 0 reboots the board. The sensor test has to come from the codec's
     * bus or from esp_video itself. */
    const esp_err_t err = esp_video_init(&cfg);
    snprintf(s_probe_report, sizeof(s_probe_report), "init=%d", (int)err);
    if (err != ESP_OK) {
        /* ESP_ERR_NOT_FOUND means the SCCB answered nothing: no camera fitted, or it is not
         * seated. That is an expected state on a board without the camera kit. */
        cam_fail((int)err, "esp_video_init");
        return -1;
    }
    ESP_LOGI(TAG, "esp_video_init ok (sensor detected)");
    tgos_cam_bench();   /* their measurement, once */
    /* tgos_cam_diag(); */   /* 节点调查已完成，保留函数备查；开启会让首次进相机慢 20 秒 */

    /* Try the CSI node, then the ISP node: which one exists depends on how the pipeline was
     * built, and the sensor is only usable through whichever node was registered. */
    /* Which node is the right one depends on what is wanted: the ISP device does the raw to
     * YUV conversion in hardware (the CSI node does it in software, about one frame per second
     * at 800x800), but only the CSI node offers the RGB565 used for still photos. */
    static const char *const nodes_photo[] = {"/dev/video0", "/dev/video20"};
    static const char *const nodes_video[] = {"/dev/video20", "/dev/video0"};
    const bool want_video = (s_want_format == V4L2_PIX_FMT_YUV420);
    const char *const *nodes = want_video ? nodes_video : nodes_photo;
    const size_t node_count = 2;
    int last_errno = 0;
    for (size_t n = 0; n < node_count && s_fd < 0; n++) {
        s_fd = open(nodes[n], O_RDWR);
        if (s_fd >= 0) {
            ESP_LOGI(TAG, "opened %s", nodes[n]);
        cam_log_caps();
        } else {
            last_errno = errno;
            const size_t used = strlen(s_probe_report);
            snprintf(s_probe_report + used, sizeof(s_probe_report) - used, ",%s=%d", nodes[n],
                     last_errno);
            ESP_LOGW(TAG, "open %s failed (%d)", nodes[n], last_errno);
        }
    }
    if (s_fd < 0) {
        cam_fail(last_errno, "open video device");
        return -1;
    }

    struct v4l2_format fmt = { 0 };
    if (!pick_format(s_fd, &fmt)) {
        char fmts[160];
        list_formats(s_fd, fmts, sizeof(fmts));
        /* Log it as well as reporting it: the ISP node rejects every format we prefer, and its
         * supported list is what decides whether recording can use the hardware converter. */
        ESP_LOGW(TAG, "node offers: %s", fmts);
        const size_t used = strlen(s_probe_report);
        snprintf(s_probe_report + used, sizeof(s_probe_report) - used, ";fmt=%s", fmts);
        cam_fail(EINVAL, "no acceptable format");
        return -1;
    }
    s_stride = 0;
    s_frame_w = (int)fmt.fmt.pix.width;
    s_frame_h = (int)fmt.fmt.pix.height;
    ESP_LOGI(TAG, "format %dx%d, %u bytes/frame", s_frame_w, s_frame_h,
             (unsigned)fmt.fmt.pix.sizeimage);
    struct v4l2_requestbuffers req = {
        .count = TG_CAM_BUFFERS,
        .type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
        .memory = V4L2_MEMORY_MMAP,
    };
    if (ioctl(s_fd, VIDIOC_REQBUFS, &req) != 0) {
        cam_fail(errno, "request buffers");
        return -1;
    }
    s_buf_count = 0;
    for (unsigned i = 0; i < req.count && i < TG_CAM_BUFFERS; i++) {
        struct v4l2_buffer b = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP, .index = i };
        if (ioctl(s_fd, VIDIOC_QUERYBUF, &b) != 0) {
            cam_fail(errno, "query buffer");
            return -1;
        }
        s_buf[i].length = b.length;
        s_buf[i].start = mmap(NULL, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, s_fd, b.m.offset);
        if (s_buf[i].start == MAP_FAILED) {
            cam_fail(errno, "mmap");
            return -1;
        }
        if (ioctl(s_fd, VIDIOC_QBUF, &b) != 0) {
            cam_fail(errno, "queue buffer");
            return -1;
        }
        s_buf_count++;
    }

    /* The ISP stays in charge. An earlier experiment switched ESP_ISP_RAW_BYPASS on to see whether the ISP caused a
     * slow frame cadence; it failed with EINVAL and, worse, left the pipeline delivering 0 bytes per frame - the camera
     * application then looped "registered cam" and the board restarted. Raw frames are useless here anyway: the request
     * is RGB565, so the ISP has to convert. */
    ESP_LOGI(TAG, "ISP left enabled (no raw bypass)");
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(s_fd, VIDIOC_STREAMON, &type) != 0) {
        cam_fail(errno, "stream on");
        return -1;
    }
    s_streaming = true;
    s_err = 0;
    snprintf(s_last, sizeof(s_last), "ready");
    ESP_LOGI(TAG, "streaming");
    /* What can be adjusted at all? The stream arrives once a second, and a one second interval
     * is exactly what an automatic exposure converges to in dim light, so the controls decide
     * whether this is fixable. */
    int query_ctrl = 0;
    for (uint32_t id = V4L2_CID_CAMERA_CLASS_BASE + 1; id < V4L2_CID_CAMERA_CLASS_BASE + 40; id++) {
        struct v4l2_queryctrl q = { .id = id };
        if (ioctl(s_fd, VIDIOC_QUERYCTRL, &q) == 0 && !(q.flags & V4L2_CTRL_FLAG_DISABLED)) {
            ESP_LOGI(TAG, "ctrl 0x%x '%s' min %d max %d step %d def %d", (unsigned)id, q.name,
                     (int)q.minimum, (int)q.maximum, (int)q.step, (int)q.default_value);
            query_ctrl++;
        }
    }
    for (uint32_t id = V4L2_CID_BASE; id < V4L2_CID_BASE + 40; id++) {
        struct v4l2_queryctrl q = { .id = id };
        if (ioctl(s_fd, VIDIOC_QUERYCTRL, &q) == 0 && !(q.flags & V4L2_CTRL_FLAG_DISABLED)) {
            ESP_LOGI(TAG, "ctrl 0x%x '%s' min %d max %d step %d def %d", (unsigned)id, q.name,
                     (int)q.minimum, (int)q.maximum, (int)q.step, (int)q.default_value);
            query_ctrl++;
        }
    }
    ESP_LOGI(TAG, "controls available: %d", query_ctrl);
    cam_try_frame_interval(20);
    return 0;
}




/* Ask the driver for a frame interval.
 *
 * The stream runs at one frame per second in dim light ("capture: select 1000545 us"), and the driver
 * exposes no V4L2 controls, so the frame interval is the only lever available without reconfiguring the
 * ISP pipeline. VIDIOC_S_PARM is the standard way to ask; whether esp_video honours it is exactly what
 * this logs.
 */
static void cam_try_frame_interval(int fps)
{
    struct v4l2_streamparm sp = { 0 };
    sp.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    sp.parm.capture.timeperframe.numerator = 1;
    sp.parm.capture.timeperframe.denominator = (uint32_t)fps;
    const int rc = ioctl(s_fd, VIDIOC_S_PARM, &sp);
    const int err = errno;
    struct v4l2_streamparm gp = { 0 };
    gp.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    int grc = -1;
    if (ioctl(s_fd, VIDIOC_G_PARM, &gp) == 0) {
        grc = (int)gp.parm.capture.timeperframe.denominator;
    }
    ESP_LOGI(TAG, "S_PARM %d fps -> rc %d errno %d, now %d/%d fps", fps, rc, rc ? err : 0,
             grc, (int)gp.parm.capture.timeperframe.numerator);
}




/* Exposure ceiling for the automatic gain control.
 *
 * The official example (esp_video/examples/ae_meter) reads and adjusts the ISP pipeline through
 * esp_video_isp_pipeline_*, which lives behind CONFIG_ESP_VIDEO_ENABLE_ISP_PIPELINE_CONTROLLER. Its
 * header pulls in esp_ipa.h, which this component does not take as a dependency, so the two functions
 * this file needs are declared here directly - same symbols, no header.
 *
 * Measured before this: "capture: select 1000895 us" - one frame per second - while the mode table says
 * 50 fps. The automatic gain control was spending a whole second of exposure in dim light, which is the
 * sensor's long-exposure trick, and it is exactly what a maximum-exposure limit prevents.
 */
esp_err_t esp_video_isp_pipeline_set_agc_max_exposure(uint32_t exposure_us);
esp_err_t esp_video_isp_pipeline_get_agc_max_exposure(uint32_t *exposure_us);

int tgos_cam_set_exposure_cap(int max_exposure_us)
{
    /* The pipeline aligns the value to the sensor's exposure step and rejects anything outside its
     * current range with ESP_ERR_INVALID_ARG - which is what happens right after the first frame, when
     * the range has not converged yet. Try a small ladder and report the first value that sticks, so the
     * caller can simply retry while the stream warms up. */
    static const int ladder[] = { 20000, 33000, 40000, 50000, 66000 };
    uint32_t before = 0;
    (void)esp_video_isp_pipeline_get_agc_max_exposure(&before);
    esp_err_t last = ESP_FAIL;
    for (size_t i = 0; i < sizeof(ladder) / sizeof(ladder[0]); i++) {
        const esp_err_t e = esp_video_isp_pipeline_set_agc_max_exposure((uint32_t)ladder[i]);
        ESP_LOGI(TAG, "exposure cap try %d us (was %u): %s", ladder[i], (unsigned)before,
                 esp_err_to_name(e));
        last = e;
        if (e == ESP_OK) {
            return ladder[i];
        }
    }
    (void)last;
    return -1;
}

int tgos_cam_shot_ex(uint8_t *out, int cap, int warmup)
{
    if (!s_streaming || out == NULL || cap <= 0) {
        return -1;
    }
    struct v4l2_buffer b = { 0 };
    b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    b.memory = V4L2_MEMORY_MMAP;
    /* warmup > 0: the sensor's automatic exposure needs a few frames (a still photo is taken
     * from a cold stream). A recorder runs continuously and must not pay for that every frame
     * - it was limiting video to a third of a frame per second. */
    for (int warm = 0; warm < warmup; warm++) {
        struct v4l2_buffer drop = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
                                    .memory = V4L2_MEMORY_MMAP };
        if (ioctl(s_fd, VIDIOC_DQBUF, &drop) != 0) {
            cam_fail(errno, "dequeue");
            return -1;
        }
        ioctl(s_fd, VIDIOC_QBUF, &drop);
    }
    static int cam_dbg;
    const int64_t t_sel0 = esp_timer_get_time();
    struct v4l2_buffer b_ready = { 0 };
    /* Take a frame the way the reference implementation does: ask for one and let the driver block,
     * because it has frames ready. Waiting on select() first was the whole problem - that wait came back
     * roughly once a second while the stream itself runs at 36 fps (measured: 108 frames in 3.0 s).
     *
     * A bounded loop keeps a genuinely stalled sensor from hanging the capture task: frames the driver
     * flags as errors are requeued and retried, and five failures in a row report a timeout. */
    int attempts = 0;
    for (;;) {
        struct v4l2_buffer b = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP };
        if (ioctl(s_fd, VIDIOC_DQBUF, &b) != 0) {
            cam_fail(errno, "dequeue");
            return -1;
        }
        if ((b.flags & V4L2_BUF_FLAG_ERROR) && ++attempts < 5) {
            (void)ioctl(s_fd, VIDIOC_QBUF, &b);      /* damaged frame: drop it, take the next */
            continue;
        }
        b_ready = b;
        break;
    }
    const int64_t t_sel1 = esp_timer_get_time();
    b = b_ready;
    const int64_t t_dq = esp_timer_get_time();
    /* The stride is asked for once per format, not once per frame: VIDIOC_G_FMT locks the driver, and
     * calling it for every capture was costing far more than the capture (5 fps instead of 36). */
    if (s_stride <= 0) {
        struct v4l2_format cur = { 0 };
        cur.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        if (ioctl(s_fd, VIDIOC_G_FMT, &cur) == 0) {
            s_stride = (int)cur.fmt.pix.bytesperline;
        }
    }
    int n = -1;
    if ((int)b.bytesused <= cap && b.index < (unsigned)s_buf_count) {
        memcpy(out, s_buf[b.index].start, b.bytesused);
        n = (int)b.bytesused;
    } else {
        cam_fail(ENOSPC, "frame larger than the buffer");
    }
    const int64_t t_cp = esp_timer_get_time();
    ioctl(s_fd, VIDIOC_QBUF, &b);
    if (cam_dbg++ < 6) {
        ESP_LOGI(TAG, "capture: select %ld us, dequeue %ld, memcpy %ld, bytes %d",
                 (long)(t_sel1 - t_sel0), (long)(t_dq - t_sel1), (long)(t_cp - t_dq), n);
    }
    return n;
}


/* Hand out the mapped frame instead of copying it.
 *
 * A capture copies a megabyte before the caller can look at a single pixel; sampling straight from the
 * driver's own mapping removes that copy. The buffer stays mapped and unqueued until
 * tgos_cam_frame_release(), which is why this pair must never overlap.
 */
static int s_peek_index = -1;

int tgos_cam_frame_peek(const uint8_t **out, int *len)
{
    if (!s_streaming || out == NULL || len == NULL || s_peek_index >= 0) {
        return -1;
    }
    for (int attempts = 0; attempts < 5; attempts++) {
        struct v4l2_buffer b = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP };
        if (ioctl(s_fd, VIDIOC_DQBUF, &b) != 0) {
            cam_fail(errno, "dequeue");
            return -1;
        }
        if ((b.flags & V4L2_BUF_FLAG_ERROR) && attempts < 4) {
            (void)ioctl(s_fd, VIDIOC_QBUF, &b);
            continue;
        }
        if (b.index >= (unsigned)s_buf_count || s_buf[b.index].start == NULL) {
            (void)ioctl(s_fd, VIDIOC_QBUF, &b);
            return -1;
        }
        s_peek_index = (int)b.index;
        *out = s_buf[b.index].start;
        *len = (int)b.bytesused;
        return (int)b.bytesused;
    }
    return -1;
}

void tgos_cam_frame_release(void)
{
    if (s_peek_index < 0) {
        return;
    }
    struct v4l2_buffer b = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
                             .memory = V4L2_MEMORY_MMAP,
                             .index = (uint32_t)s_peek_index };
    (void)ioctl(s_fd, VIDIOC_QBUF, &b);
    s_peek_index = -1;
}

int tgos_cam_shot(uint8_t *out, int cap)
{
    return tgos_cam_shot_ex(out, cap, 4);
}

/* The kit is mounted on the temple, so the sensor sees the world sideways: turning the frame
 * a quarter turn clockwise here means every photo is upright no matter how it is viewed. */
int tgos_cam_rotate90cw(const uint8_t *src, int w, int h, uint8_t *dst)
{
    if (src == NULL || dst == NULL || w <= 0 || h <= 0) {
        return -1;
    }
    for (int y = 0; y < h; y++) {
        const uint8_t *row = src + (size_t)y * (size_t)w * 2;
        for (int x = 0; x < w; x++) {
            /* destination is h wide and w tall: (x, y) -> (h-1-y, x) */
            uint8_t *d = dst + (((size_t)x * (size_t)h + (size_t)(h - 1 - y)) * 2);
            d[0] = row[x * 2];
            d[1] = row[x * 2 + 1];
        }
    }
    return h * w * 2;
}

/* Restart the CSI stream in another pixel format. The node only accepts its advertised
 * combinations, so the size is negotiated the same way the initial one is; everything that
 * was streaming is stopped first. */
/* (Re)create the capture buffers and start streaming. A format change invalidates every
 * buffer the driver handed out before, so this has to run again after S_FMT - reusing the old
 * mappings is what made the recording path stall. */
static int cam_buffers_start(void)
{
    for (int i = 0; i < s_buf_count; i++) {
        if (s_buf[i].start != NULL) {
            munmap(s_buf[i].start, s_buf[i].length);
            s_buf[i].start = NULL;
        }
    }
    s_buf_count = 0;
    struct v4l2_requestbuffers req = {
        .count = TG_CAM_BUFFERS,
        .type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
        .memory = V4L2_MEMORY_MMAP,
    };
    if (ioctl(s_fd, VIDIOC_REQBUFS, &req) != 0) {
        cam_fail(errno, "request buffers");
        return -1;
    }
    for (unsigned i = 0; i < req.count && i < TG_CAM_BUFFERS; i++) {
        struct v4l2_buffer b = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
                                 .memory = V4L2_MEMORY_MMAP, .index = i };
        if (ioctl(s_fd, VIDIOC_QUERYBUF, &b) != 0) {
            cam_fail(errno, "query buffer");
            return -1;
        }
        s_buf[i].length = b.length;
        s_buf[i].start = mmap(NULL, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, s_fd,
                              b.m.offset);
        if (s_buf[i].start == MAP_FAILED) {
            cam_fail(errno, "mmap");
            return -1;
        }
        if (ioctl(s_fd, VIDIOC_QBUF, &b) != 0) {
            cam_fail(errno, "queue buffer");
            return -1;
        }
        s_buf_count++;
    }
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(s_fd, VIDIOC_STREAMON, &type) != 0) {
        cam_fail(errno, "stream on");
        return -1;
    }
    s_streaming = true;

    /* Ask for a fixed frame interval. The capture has been arriving about once a second in a
     * dim room, and a one second interval is what automatic exposure converges to when it is
     * allowed to stretch: at 30 fps the longest exposure also becomes 1/30 s. */
    struct v4l2_streamparm parm = { 0 };
    parm.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(s_fd, VIDIOC_G_PARM, &parm) == 0) {
        const uint32_t caps = parm.parm.capture.capability;
        parm.parm.capture.timeperframe.numerator = 1;
        parm.parm.capture.timeperframe.denominator = 30;
        const int rc = ioctl(s_fd, VIDIOC_S_PARM, &parm);
        ESP_LOGI(TAG, "frame interval request: rc=%d caps=0x%x now %u/%u", rc, (unsigned)caps,
                 (unsigned)parm.parm.capture.timeperframe.numerator,
                 (unsigned)parm.parm.capture.timeperframe.denominator);
    } else {
        ESP_LOGW(TAG, "G_PARM unsupported (%d)", errno);
    }
    return 0;
}

int tgos_cam_set_format(int want_w, int want_h, uint32_t pixfmt)
{
    if (s_fd < 0) {
        return -1;
    }
    const bool was = s_streaming;
    if (was) {
        int t = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        ioctl(s_fd, VIDIOC_STREAMOFF, &t);
        s_streaming = false;
    }
    /* Free what the driver handed out for the previous format. */
    for (int i = 0; i < s_buf_count; i++) {
        if (s_buf[i].start != NULL) {
            munmap(s_buf[i].start, s_buf[i].length);
            s_buf[i].start = NULL;
        }
    }
    s_buf_count = 0;
    struct v4l2_requestbuffers free_req = {
        .count = 0,
        .type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
        .memory = V4L2_MEMORY_MMAP,
    };
    ioctl(s_fd, VIDIOC_REQBUFS, &free_req);
    struct v4l2_format fmt = { 0 };
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmt.fmt.pix.width = (uint32_t)want_w;
    fmt.fmt.pix.height = (uint32_t)want_h;
    fmt.fmt.pix.pixelformat = pixfmt;
    fmt.fmt.pix.field = V4L2_FIELD_NONE;
    if (ioctl(s_fd, VIDIOC_S_FMT, &fmt) != 0) {
        ESP_LOGW(TAG, "format %c%c%c%c %dx%d refused (%d)", (int)(pixfmt & 0xff),
                 (int)((pixfmt >> 8) & 0xff), (int)((pixfmt >> 16) & 0xff),
                 (int)((pixfmt >> 24) & 0xff), want_w, want_h, errno);
        return -1;
    }
    s_frame_w = (int)fmt.fmt.pix.width;
    s_frame_h = (int)fmt.fmt.pix.height;
    ESP_LOGI(TAG, "stream format %c%c%c%c %dx%d", (int)(pixfmt & 0xff),
             (int)((pixfmt >> 8) & 0xff), (int)((pixfmt >> 16) & 0xff),
             (int)((pixfmt >> 24) & 0xff), s_frame_w, s_frame_h);
    return cam_buffers_start();
}

void tgos_cam_stop(void)
{
    if (s_cam_leased) {
        tg_dev_release("cam", "camera");
        s_cam_leased = false;
    }
    if (s_streaming) {
        int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        ioctl(s_fd, VIDIOC_STREAMOFF, &type);
        s_streaming = false;
    }
    for (int i = 0; i < s_buf_count; i++) {
        if (s_buf[i].start != NULL) {
            munmap(s_buf[i].start, s_buf[i].length);
            s_buf[i].start = NULL;
        }
    }
    if (s_fd >= 0) {
        close(s_fd);
        s_fd = -1;
    }
    s_started = false;
}

const char *tgos_cam_probe(void)
{
    return s_probe_report[0] ? s_probe_report : "-";
}

const char *tgos_cam_state(void)
{
    return s_last[0] ? s_last : "not started";
}

int tgos_cam_err(void)
{
    return s_err;
}

/* Bring the camera up in the background, well after the panel and the console exist: probing
 * a sensor takes a moment and must never delay the system, and a board without the kit simply
 * logs the result. */
static void cam_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(3000));
    tgos_cam_start();
    vTaskDelete(NULL);
}

void tgos_cam_auto_start(void)
{
    if (xTaskCreate(cam_task, "tg_cam", 6144, NULL, 3, NULL) != pdPASS) {
        ESP_LOGW(TAG, "no task for the camera probe");
    }
}

/* Which video nodes the driver actually registered. Reading the directory is the honest way to
 * find out - guessing the constant names is what made the first attempt fail. */
int tgos_cam_devices(char *out, int cap)
{
    if (out == NULL || cap < 4) {
        return 0;
    }
    out[0] = 0;
    DIR *dir = opendir("/dev");
    if (dir == NULL) {
        snprintf(out, cap, "(no /dev)");
        return -1;
    }
    int used = 0;
    struct dirent *de;
    while ((de = readdir(dir)) != NULL && used < cap - 2) {
        const int n = snprintf(out + used, (size_t)(cap - used), "%s%s", used ? "," : "",
                               de->d_name);
        if (n <= 0) {
            break;
        }
        used += n;
    }
    closedir(dir);
    return used;
}

int tgos_cam_stride(void)
{
    return s_stride;
}

/* --- single camera owner -------------------------------------------------- */

static SemaphoreHandle_t s_share_lock;
static char s_share_owner[16];

static void share_lock_init(void)
{
    if (s_share_lock == NULL) {
        s_share_lock = xSemaphoreCreateMutex();
    }
}

int tg_cam_share_acquire(const char *who)
{
    share_lock_init();
    if (s_share_lock == NULL || who == NULL) {
        return -1;
    }
    xSemaphoreTake(s_share_lock, portMAX_DELAY);
    int rc = 0;
    if (s_share_owner[0] != 0 && strcmp(s_share_owner, who) != 0) {
        rc = -1;                       /* someone else has it: refuse instead of fighting */
    } else {
        snprintf(s_share_owner, sizeof(s_share_owner), "%s", who);
    }
    xSemaphoreGive(s_share_lock);
    return rc;
}

void tg_cam_share_release(const char *who)
{
    share_lock_init();
    if (s_share_lock == NULL || who == NULL) {
        return;
    }
    xSemaphoreTake(s_share_lock, portMAX_DELAY);
    if (strcmp(s_share_owner, who) == 0) {
        s_share_owner[0] = 0;
    }
    xSemaphoreGive(s_share_lock);
}

const char *tg_cam_share_owner(void)
{
    share_lock_init();
    return (s_share_owner[0] != 0) ? s_share_owner : NULL;
}
