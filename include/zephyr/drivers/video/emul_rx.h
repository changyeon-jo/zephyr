/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Metadata of the emulated video receiver
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_VIDEO_EMUL_RX_H_
#define ZEPHYR_INCLUDE_DRIVERS_VIDEO_EMUL_RX_H_

#include <stdint.h>

#include <zephyr/video/formats.h>

/**
 * @brief Statistics of a frame, produced on the metadata output of the emulated receiver.
 *
 * The layout is @ref video_emul_rx_stats.
 */
#define VIDEO_META_FMT_EMUL_RX_STATS VIDEO_FOURCC('E', 'R', 'X', 'S')

/** @brief Layout of @ref VIDEO_META_FMT_EMUL_RX_STATS */
struct video_emul_rx_stats {
	/** Number of bytes of the frame */
	uint32_t bytes;
	/** Sum of the values of all the bytes of the frame */
	uint32_t sum;
};

#endif /* ZEPHYR_INCLUDE_DRIVERS_VIDEO_EMUL_RX_H_ */
