/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_VIDEO_VIDEO_EMUL_IMAGER_H_
#define ZEPHYR_DRIVERS_VIDEO_VIDEO_EMUL_IMAGER_H_

#include <zephyr/device.h>

/**
 * @brief Start a new frame on the emulated imager.
 *
 * Called by the emulated receiver at the start of each frame, whether or not a buffer is there
 * to receive it. The imager applies the controls that take effect on this frame, then updates
 * the line in the first field of its data, which the receiver copies over the frame.
 *
 * @param dev The emulated imager.
 */
void emul_imager_frame_start(const struct device *dev);

#endif /* ZEPHYR_DRIVERS_VIDEO_VIDEO_EMUL_IMAGER_H_ */
