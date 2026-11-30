// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Captures one still frame and returns it as an encoded JPEG.
 *
 * The camera and stream are opened lazily on the first call and kept warm, so
 * repeated captures do not re-run discovery. The returned buffer is owned by
 * this component and stays valid until the next capture; callers that need it
 * longer must copy it. */
esp_err_t app_camera_capture_jpeg(const uint8_t **out_data, size_t *out_size);

#ifdef __cplusplus
}
#endif
