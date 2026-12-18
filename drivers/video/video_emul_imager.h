/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_VIDEO_VIDEO_EMUL_IMAGER_H_
#define ZEPHYR_DRIVERS_VIDEO_VIDEO_EMUL_IMAGER_H_

#include <stddef.h>
#include <stdint.h>

#include <zephyr/device.h>

/**
 * @brief Start a new frame on the emulated imager.
 *
 * Called by the emulated receiver at the start of each frame, whether or not a buffer is there
 * to receive it. The imager applies the controls that take effect on this frame and, when it
 * reads the scene from the host, takes the next host frame if it is complete.
 *
 * @param dev The emulated imager.
 *
 * @return The tag of the group of controls that took effect on this frame, or 0 if none.
 */
uint32_t emul_imager_frame_start(const struct device *dev);

/**
 * @brief Read a line of the current frame of the emulated imager.
 *
 * Called by the emulated receiver for each line of the frame started last, as if the line was
 * transferred from the imager.
 *
 * @param dev  The emulated imager.
 * @param line Index of the line in the frame.
 * @param dst  Destination of the line.
 * @param size Size of @p dst in bytes; at most a line is copied.
 */
void emul_imager_read_line(const struct device *dev, uint32_t line, uint8_t *dst, size_t size);

#endif /* ZEPHYR_DRIVERS_VIDEO_VIDEO_EMUL_IMAGER_H_ */
