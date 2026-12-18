/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The emulated camera looking at a scene sent by the host: the exposure and gain apply to the
 * host frames in linear light, the last frame repeats until the next one is complete, and the
 * built-in pattern shows until the first one arrives.
 */

#include <zephyr/drivers/video.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/video/video.h>
#include <zephyr/ztest.h>

#include "fifo_writer_bottom.h"

#define IMAGER_NODE DT_NODELABEL(test_video_emul_imager)
#define FIFO_PATH   DT_PROP(IMAGER_NODE, fifo_path)

#define WIDTH  320
#define HEIGHT 240
#define PITCH  (WIDTH * sizeof(uint16_t))

/* Nominal exposure and gain of the emulated imager, at which the scene is unchanged */
#define EXPOSURE_DEF 100
#define GAIN_DEF     16

/* Built-in pattern of the imager: 50% gray */
#define PATTERN 0x7bef

/* The scene: vertical bands of black, 25% gray, 50% gray and white */
#define BANDS 4
static const uint16_t scene[BANDS] = {0x0000, 0x4208, 0x7bef, 0xffff};

/*
 * The scene as the camera sees it, with the light scaled by 2 and by 1/2: decoded from sRGB to
 * linear light, scaled, saturated and encoded again (values computed offline with the sRGB
 * transfer function). Black stays black, white saturates with more light.
 */
static const uint16_t scene_x2[BANDS] = {0x0000, 0x5acb, 0xad55, 0xffff};
static const uint16_t scene_half[BANDS] = {0x0000, 0x3166, 0x5acb, 0xbdd7};

/* The same bands in reverse order, as a second frame */
static const uint16_t reversed[BANDS] = {0xffff, 0x7bef, 0x4208, 0x0000};

static const struct device *const rx_dev = DEVICE_DT_GET(DT_NODELABEL(test_video_emul_rx));
static struct video_buffer *vbuf;
static uint8_t frame[PITCH * HEIGHT];
static int writer = -1;

static void set_ctrl(uint32_t id, int32_t val)
{
	struct video_control ctrl = {.id = id, .val = val};

	zassert_ok(video_set_ctrl(rx_dev, &ctrl), "control 0x%08x", id);
}

static void make_frame(const uint16_t bands[BANDS])
{
	for (size_t y = 0; y < HEIGHT; y++) {
		for (size_t x = 0; x < WIDTH; x++) {
			sys_put_le16(bands[x * BANDS / WIDTH],
				     &frame[y * PITCH + x * sizeof(uint16_t)]);
		}
	}
}

static void write_frame(size_t from, size_t to)
{
	zassert_equal(video_fifo_test_write(writer, &frame[from], to - from), to - from,
		      "the host pipe could not take the frame");
}

static uint32_t capture(void)
{
	struct video_buffer *out = vbuf;

	zassert_ok(video_enqueue(rx_dev, vbuf));
	zassert_ok(video_dequeue(rx_dev, &out, K_SECONDS(1)));
	zassert_equal(out, vbuf);

	return vbuf->sequence;
}

static uint16_t pixel(size_t x, size_t y)
{
	return sys_get_le16(&vbuf->buffer[y * PITCH + x * sizeof(uint16_t)]);
}

/* Check the first and last column of each band, on the first, middle and last lines */
static void check_bands(const uint16_t bands[BANDS])
{
	static const size_t lines[] = {0, HEIGHT / 2, HEIGHT - 1};

	for (size_t i = 0; i < ARRAY_SIZE(lines); i++) {
		for (size_t b = 0; b < BANDS; b++) {
			size_t first = b * WIDTH / BANDS;
			size_t last = (b + 1) * WIDTH / BANDS - 1;

			zassert_equal(pixel(first, lines[i]), bands[b],
				      "(%u, %u): 0x%04x, not 0x%04x", first, lines[i],
				      pixel(first, lines[i]), bands[b]);
			zassert_equal(pixel(last, lines[i]), bands[b],
				      "(%u, %u): 0x%04x, not 0x%04x", last, lines[i],
				      pixel(last, lines[i]), bands[b]);
		}
	}
}

static void *emul_camera_host_setup(void)
{
	struct video_format fmt = {.type = VIDEO_BUF_TYPE_OUTPUT};

	zassert_true(device_is_ready(rx_dev));
	zassert_ok(video_get_format(rx_dev, &fmt));
	zassert_equal(fmt.pixelformat, VIDEO_PIX_FMT_RGB565);
	zassert_equal(fmt.width, WIDTH);
	zassert_equal(fmt.height, HEIGHT);

	vbuf = video_buffer_alloc(sizeof(frame), K_NO_WAIT);
	zassert_not_null(vbuf);
	vbuf->type = VIDEO_BUF_TYPE_OUTPUT;

	/* The imager created the FIFO at boot */
	writer = video_fifo_test_open_writer(FIFO_PATH);
	zassert_true(writer >= 0, "could not open %s", FIFO_PATH);

	return NULL;
}

static void emul_camera_host_before(void *fixture)
{
	ARG_UNUSED(fixture);

	set_ctrl(VIDEO_CID_EXPOSURE, EXPOSURE_DEF);
	set_ctrl(VIDEO_CID_ANALOGUE_GAIN, GAIN_DEF);
	zassert_ok(video_stream_start(rx_dev, VIDEO_BUF_TYPE_OUTPUT));
}

static void emul_camera_host_after(void *fixture)
{
	ARG_UNUSED(fixture);

	zassert_ok(video_stream_stop(rx_dev, VIDEO_BUF_TYPE_OUTPUT));
}

static void emul_camera_host_teardown(void *fixture)
{
	ARG_UNUSED(fixture);

	if (writer >= 0) {
		(void)video_fifo_test_close(writer);
	}
}

/* The tests run in the order of their names: the scene stays from one test to the next */

ZTEST(video_emul_camera_host, test_1_pattern_until_a_host_frame_arrives)
{
	capture();
	zassert_equal(pixel(0, 0), PATTERN, "0x%04x", pixel(0, 0));
	zassert_equal(pixel(WIDTH - 1, HEIGHT - 1), PATTERN, "0x%04x",
		      pixel(WIDTH - 1, HEIGHT - 1));
}

ZTEST(video_emul_camera_host, test_2_host_frame_exposed_in_linear_light)
{
	make_frame(scene);
	write_frame(0, sizeof(frame));

	/* At the nominal exposure and gain, the camera sees the scene as it is */
	capture();
	check_bands(scene);
	emul_camera_host_after(NULL);

	/* With no new frame from the host, the scene stays, seen with more and less light */
	set_ctrl(VIDEO_CID_EXPOSURE, 2 * EXPOSURE_DEF);
	zassert_ok(video_stream_start(rx_dev, VIDEO_BUF_TYPE_OUTPUT));
	capture();
	check_bands(scene_x2);
	emul_camera_host_after(NULL);

	set_ctrl(VIDEO_CID_EXPOSURE, EXPOSURE_DEF);
	set_ctrl(VIDEO_CID_ANALOGUE_GAIN, GAIN_DEF / 2);
	zassert_ok(video_stream_start(rx_dev, VIDEO_BUF_TYPE_OUTPUT));
	capture();
	check_bands(scene_half);
}

ZTEST(video_emul_camera_host, test_3_last_frame_repeats_until_the_next_is_complete)
{
	uint32_t sequence;

	/* Half of the next frame: the camera keeps seeing the last complete one */
	make_frame(reversed);
	write_frame(0, sizeof(frame) / 2);
	sequence = capture();
	check_bands(scene);
	zassert_equal(capture(), sequence + 1);
	check_bands(scene);

	/* The rest of it */
	write_frame(sizeof(frame) / 2, sizeof(frame));
	capture();
	check_bands(reversed);

	/* The host leaving does not change what the camera sees */
	zassert_ok(video_fifo_test_close(writer));
	writer = -1;
	capture();
	check_bands(reversed);
}

ZTEST_SUITE(video_emul_camera_host, NULL, emul_camera_host_setup, emul_camera_host_before,
	    emul_camera_host_after, emul_camera_host_teardown);
