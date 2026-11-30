// SPDX-License-Identifier: Apache-2.0

#include "app_camera.h"

#include <inttypes.h>
#include <stdbool.h>

#include "esp_cache.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_jpeg_enc.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "linux/videodev2.h"
#include "mosaico_module_camera.h"

/* The camera sub-board delivers UYVY frames; they are center-cropped to a
 * square and converted to RGB565, then the JPEG encoder produces the display
 * payload. */
#define PHOTO_SIZE 480
#define JPEG_QUALITY 80
#define JPEG_MAX_BYTES (256 * 1024)
#define BUFFER_ALIGNMENT 128
#define OPEN_ATTEMPTS 8
#define OPEN_RETRY_DELAY_MS 400
#define STREAM_ATTEMPTS 2
#define STREAM_RETRY_DELAY_MS 300
#define AEC_SETTLE_FRAMES 8
#define CAPTURE_ATTEMPTS 3
#define BLANK_FRAME_RETRY_MS 150

static const char *TAG = "app_camera";

static struct {
    mosaico_camera_handle_t camera;
    uint16_t *rgb;
    size_t rgb_bytes;
    uint8_t *jpeg;
    bool streaming;
} s_camera;

static size_t align_up(size_t value, size_t alignment)
{
    return (value + alignment - 1U) & ~(alignment - 1U);
}

static void release_camera(void)
{
    if (!s_camera.camera) {
        return;
    }
    if (s_camera.streaming) {
        (void)mosaico_camera_stop_stream(s_camera.camera);
        s_camera.streaming = false;
    }
    (void)mosaico_camera_close(s_camera.camera);
    esp_err_t err = mosaico_camera_del(s_camera.camera);
    if (err != ESP_OK) {
        /* The BSP keeps the context when a resource cannot be released; retry
         * before giving up so the next open starts from a clean state. */
        vTaskDelay(pdMS_TO_TICKS(200));
        err = mosaico_camera_del(s_camera.camera);
    }
    if (err == ESP_OK) {
        s_camera.camera = NULL;
        return;
    }
    ESP_LOGE(TAG, "Camera release incomplete: %s", esp_err_to_name(err));
}

static esp_err_t alloc_buffers(void)
{
    if (!s_camera.rgb) {
        s_camera.rgb_bytes = align_up(
            PHOTO_SIZE * PHOTO_SIZE * sizeof(uint16_t), BUFFER_ALIGNMENT);
        s_camera.rgb = heap_caps_aligned_calloc(
            BUFFER_ALIGNMENT, 1, s_camera.rgb_bytes,
            MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA | MALLOC_CAP_8BIT);
    }
    if (!s_camera.jpeg) {
        s_camera.jpeg = heap_caps_malloc(
            JPEG_MAX_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (!s_camera.rgb || !s_camera.jpeg) {
        ESP_LOGE(TAG, "Not enough PSRAM for the photo pipeline");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

static esp_err_t open_camera(void)
{
    if (s_camera.camera && s_camera.streaming) {
        return ESP_OK;
    }
    esp_err_t last_err = ESP_FAIL;
    for (int attempt = 1; attempt <= OPEN_ATTEMPTS; ++attempt) {
        esp_err_t err = ESP_OK;
        if (!s_camera.camera) {
            mosaico_camera_config_t config = MOSAICO_CAMERA_DEFAULT_CONFIG();
            err = mosaico_camera_new(&config, &s_camera.camera);
        }
        if (err == ESP_OK) {
            err = mosaico_camera_open(s_camera.camera);
        }
        if (err == ESP_OK) {
            /* The sensor occasionally misses the first frame window; retry the
             * stream itself instead of tearing the video device down. */
            for (int stream_attempt = 1; stream_attempt <= STREAM_ATTEMPTS;
                 ++stream_attempt) {
                err = mosaico_camera_start_stream(s_camera.camera);
                if (err == ESP_OK) {
                    break;
                }
                vTaskDelay(pdMS_TO_TICKS(STREAM_RETRY_DELAY_MS));
            }
        }
        if (err != ESP_OK) {
            last_err = err;
            release_camera();
            /* Log after the release: the camera holds the USB console pins
             * while claimed, so earlier messages are not delivered. */
            ESP_LOGW(TAG, "Camera open attempt %d/%d failed: %s", attempt,
                     OPEN_ATTEMPTS, esp_err_to_name(err));
            vTaskDelay(pdMS_TO_TICKS(OPEN_RETRY_DELAY_MS));
            continue;
        }

        s_camera.streaming = true;
        /* The capture LED shares a pin with the DVP bus; keep it off
         * so stills are not blown out. */
        (void)mosaico_camera_flash_stop(s_camera.camera);
        /* AEC needs several frames to converge after power-on. */
        const esp_err_t settle_err = mosaico_camera_discard_frames(
            s_camera.camera, AEC_SETTLE_FRAMES);
        int32_t exposure = -1;
        const esp_err_t exposure_err =
            mosaico_camera_get_exposure(s_camera.camera, &exposure);
        ESP_LOGI(TAG,
                 "Camera ready (settle=%s exposure=%s value=%" PRId32 ")",
                 esp_err_to_name(settle_err), esp_err_to_name(exposure_err),
                 exposure);
        return ESP_OK;
    }
    return last_err;
}

static esp_err_t convert_frame(const mosaico_camera_frame_t *frame)
{
    ESP_RETURN_ON_FALSE(frame && frame->data, ESP_ERR_INVALID_ARG, TAG,
                        "Invalid camera frame");
    ESP_RETURN_ON_FALSE(frame->pixel_format == V4L2_PIX_FMT_UYVY,
                        ESP_ERR_NOT_SUPPORTED, TAG,
                        "Unsupported camera format 0x%08x",
                        (unsigned)frame->pixel_format);
    ESP_RETURN_ON_FALSE(frame->width >= PHOTO_SIZE &&
                            frame->height >= PHOTO_SIZE,
                        ESP_ERR_INVALID_SIZE, TAG,
                        "Camera frame %ux%u is smaller than the photo",
                        (unsigned)frame->width, (unsigned)frame->height);

    const uint32_t bytes_per_line =
        frame->bytes_per_line ? frame->bytes_per_line : frame->width * 2U;
    ESP_RETURN_ON_FALSE((bytes_per_line % 2U) == 0, ESP_ERR_INVALID_SIZE, TAG,
                        "Camera stride is not pixel aligned");

    ESP_RETURN_ON_ERROR(esp_cache_msync(
                            (void *)frame->data, frame->size,
                            ESP_CACHE_MSYNC_FLAG_DIR_M2C |
                                ESP_CACHE_MSYNC_FLAG_INVALIDATE),
                        TAG, "Invalidate camera frame cache failed");

    /* Convert UYVY to RGB565 in software: the PPA path silently produced an
     * all-white frame on this board, so keep the transform explicit here. */
    const uint32_t side = frame->width < frame->height ? frame->width
                                                       : frame->height;
    const uint32_t x0 = ((frame->width - side) / 2U) & ~1U;
    const uint32_t y0 = (frame->height - side) / 2U;
    const uint8_t *src = frame->data;
    for (uint32_t oy = 0; oy < PHOTO_SIZE; ++oy) {
        const uint32_t sy = y0 + (oy * side + PHOTO_SIZE / 2U) / PHOTO_SIZE;
        const uint8_t *row = src + (size_t)sy * bytes_per_line;
        for (uint32_t ox = 0; ox < PHOTO_SIZE; ++ox) {
            const uint32_t sx =
                x0 + (ox * side + PHOTO_SIZE / 2U) / PHOTO_SIZE;
            const uint8_t *pair = row + (size_t)(sx & ~1U) * 2U;
            /* UYVY packs U Y0 V Y1. */
            const int y = pair[(sx & 1U) ? 3 : 1];
            const int u = pair[0];
            const int v = pair[2];
            const int c = y - 16;
            const int d = u - 128;
            const int e = v - 128;
            int r = (298 * c + 409 * e + 128) >> 8;
            int g = (298 * c - 100 * d - 208 * e + 128) >> 8;
            int b = (298 * c + 516 * d + 128) >> 8;
            r = r < 0 ? 0 : (r > 255 ? 255 : r);
            g = g < 0 ? 0 : (g > 255 ? 255 : g);
            b = b < 0 ? 0 : (b > 255 ? 255 : b);
            /* The sensor is mounted sideways, so rotate the still 90 degrees
             * counter-clockwise while writing it out. */
            const uint32_t dx = oy;
            const uint32_t dy = PHOTO_SIZE - 1U - ox;
            s_camera.rgb[(size_t)dy * PHOTO_SIZE + dx] =
                (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
        }
    }
    return ESP_OK;
}

static esp_err_t encode_jpeg(int *out_size)
{
    jpeg_enc_config_t config = DEFAULT_JPEG_ENC_CONFIG();
    config.width = PHOTO_SIZE;
    config.height = PHOTO_SIZE;
    config.src_type = JPEG_PIXEL_FORMAT_RGB565_LE;
    config.subsampling = JPEG_SUBSAMPLE_420;
    config.quality = JPEG_QUALITY;

    jpeg_enc_handle_t encoder = NULL;
    jpeg_error_t ret = jpeg_enc_open(&config, &encoder);
    if (ret != JPEG_ERR_OK) {
        ESP_LOGW(TAG, "Open JPEG encoder failed: %d", ret);
        return ESP_FAIL;
    }
    ret = jpeg_enc_process(encoder, (uint8_t *)s_camera.rgb,
                           PHOTO_SIZE * PHOTO_SIZE * 2,
                           s_camera.jpeg, JPEG_MAX_BYTES, out_size);
    jpeg_enc_close(encoder);
    if (ret != JPEG_ERR_OK || *out_size <= 0) {
        ESP_LOGW(TAG, "JPEG encode failed: %d", ret);
        return ESP_FAIL;
    }
    return ESP_OK;
}

/* Log the raw frame so over-exposure and missing-signal cases are separable. */
static void log_frame_stats(const mosaico_camera_frame_t *frame)
{
    /* Invalidate before peeking so the CPU sees DMA-written bytes. */
    (void)esp_cache_msync((void *)frame->data, frame->size,
                          ESP_CACHE_MSYNC_FLAG_DIR_M2C |
                              ESP_CACHE_MSYNC_FLAG_INVALIDATE);
    const uint8_t *raw = frame->data;
    uint8_t y_min = 0xFF;
    uint8_t y_max = 0;
    uint32_t y_sum = 0;
    uint32_t y_count = 0;
    uint32_t y_saturated = 0;
    uint8_t b_min = 0xFF;
    uint8_t b_max = 0;
    uint32_t b_sum = 0;
    uint32_t b_count = 0;
    uint32_t b_saturated = 0;
    for (size_t i = 0; raw && i + 3 < frame->size; i += 4) {
        /* UYVY packs U Y0 V Y1. */
        const uint8_t y0 = raw[i + 1];
        const uint8_t y1 = raw[i + 3];
        y_sum += (uint32_t)y0 + y1;
        y_count += 2;
        if (y0 < y_min) {
            y_min = y0;
        }
        if (y1 < y_min) {
            y_min = y1;
        }
        if (y0 > y_max) {
            y_max = y0;
        }
        if (y1 > y_max) {
            y_max = y1;
        }
        if (y0 >= 0xF8) {
            ++y_saturated;
        }
        if (y1 >= 0xF8) {
            ++y_saturated;
        }
        for (size_t k = 0; k < 4; ++k) {
            const uint8_t b = raw[i + k];
            b_sum += b;
            ++b_count;
            if (b < b_min) {
                b_min = b;
            }
            if (b > b_max) {
                b_max = b;
            }
            if (b >= 0xF8) {
                ++b_saturated;
            }
        }
    }
    ESP_LOGI(TAG,
             "Frame raw: %ux%u fmt=0x%08x stride=%u size=%u "
             "head=%02x %02x %02x %02x %02x %02x %02x %02x "
             "y=[0x%02x..0x%02x] avg=0x%02x sat=%u/%u "
             "all=[0x%02x..0x%02x] avg=0x%02x sat=%u/%u",
             (unsigned)frame->width, (unsigned)frame->height,
             (unsigned)frame->pixel_format, (unsigned)frame->bytes_per_line,
             (unsigned)frame->size, raw ? raw[0] : 0, raw ? raw[1] : 0,
             raw ? raw[2] : 0, raw ? raw[3] : 0, raw ? raw[4] : 0,
             raw ? raw[5] : 0, raw ? raw[6] : 0, raw ? raw[7] : 0, y_min,
             y_max, y_count ? (unsigned)(y_sum / y_count) : 0, y_saturated,
             y_count, b_min, b_max,
             b_count ? (unsigned)(b_sum / b_count) : 0, b_saturated, b_count);
}

/* A DVP capture without a live signal reads back as a uniform 0xFF or 0x00
 * buffer. Converting that produced the "white photo" symptom, so reject it. */
static bool frame_is_blank(const mosaico_camera_frame_t *frame)
{
    if (!frame || !frame->data || frame->size < 4) {
        return true;
    }
    const uint8_t *raw = frame->data;
    uint32_t count = 0;
    uint32_t high = 0;
    uint32_t low = 0;
    for (size_t i = 0; i + 3 < frame->size; i += 4) {
        for (size_t k = 0; k < 4; ++k) {
            const uint8_t b = raw[i + k];
            ++count;
            if (b == 0xFF) {
                ++high;
            } else if (b == 0x00) {
                ++low;
            }
        }
    }
    if (count == 0) {
        return true;
    }
    return high * 100U >= count * 98U || low * 100U >= count * 98U;
}

static esp_err_t capture_valid_frame(mosaico_camera_frame_t *out_frame)
{
    for (int attempt = 1; attempt <= CAPTURE_ATTEMPTS; ++attempt) {
        esp_err_t err = mosaico_camera_get_frame(s_camera.camera, out_frame);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Get camera frame failed (%s); restarting stream",
                     esp_err_to_name(err));
            err = mosaico_camera_restart(s_camera.camera);
            if (err != ESP_OK) {
                s_camera.streaming = false;
                return err;
            }
            continue;
        }
        log_frame_stats(out_frame);
        if (!frame_is_blank(out_frame)) {
            return ESP_OK;
        }
        ESP_LOGW(TAG, "Frame %d/%d carries no valid pixel data", attempt,
                 CAPTURE_ATTEMPTS);
        (void)mosaico_camera_return_frame(s_camera.camera, out_frame);
        *out_frame = (mosaico_camera_frame_t){0};
        vTaskDelay(pdMS_TO_TICKS(BLANK_FRAME_RETRY_MS));
    }
    return ESP_ERR_INVALID_RESPONSE;
}

esp_err_t app_camera_capture_jpeg(const uint8_t **out_data, size_t *out_size)
{
    if (!out_data || !out_size) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_data = NULL;
    *out_size = 0;

    esp_err_t err = alloc_buffers();
    if (err != ESP_OK) {
        return err;
    }
    err = open_camera();
    if (err != ESP_OK) {
        return err;
    }

    mosaico_camera_frame_t frame = {0};
    err = capture_valid_frame(&frame);
    if (err != ESP_OK) {
        release_camera();
        return err;
    }

    {
        /* Invalidate again before the conversion reads the frame. */
        (void)esp_cache_msync((void *)frame.data, frame.size,
                              ESP_CACHE_MSYNC_FLAG_DIR_M2C |
                                  ESP_CACHE_MSYNC_FLAG_INVALIDATE);
    }

    const esp_err_t convert_err = convert_frame(&frame);
    const esp_err_t return_err =
        mosaico_camera_return_frame(s_camera.camera, &frame);
    /* The camera owns the USB-Serial/JTAG pad while open; release it so the
     * device stays reachable after the shot. */
    release_camera();
    if (return_err != ESP_OK) {
        return return_err;
    }
    if (convert_err != ESP_OK) {
        return convert_err;
    }
    int jpeg_size = 0;
    err = encode_jpeg(&jpeg_size);
    if (err != ESP_OK) {
        return err;
    }
    uint32_t sum = 0;
    uint32_t samples = 0;
    uint16_t darkest = 0xFFFF;
    uint16_t brightest = 0;
    for (size_t i = 0; i < PHOTO_SIZE * PHOTO_SIZE; i += 4093) {
        const uint16_t pixel = s_camera.rgb[i];
        sum += pixel;
        ++samples;
        if (pixel < darkest) {
            darkest = pixel;
        }
        if (pixel > brightest) {
            brightest = pixel;
        }
    }
    ESP_LOGI(TAG, "Photo captured: %d bytes, luma min=0x%04x max=0x%04x avg=0x%04x",
             jpeg_size, darkest, brightest, samples ? (unsigned)(sum / samples) : 0);
    *out_data = s_camera.jpeg;
    *out_size = (size_t)jpeg_size;
    return ESP_OK;
}
