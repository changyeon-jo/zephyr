/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The emulated imager and receiver as a camera: frames at the sensor's frame rate, exposure and
 * gain that change the image a few frames after they are set, and statistics of each frame.
 */

#include <string.h>

#include <zephyr/drivers/video.h>
#include <zephyr/drivers/video/emul_rx.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/video/video.h>
#include <zephyr/ztest.h>

/* Nominal exposure and gain of the emulated imager, at which the image is 50% gray */
#define EXPOSURE_DEF 100
#define GAIN_DEF     16

static const struct device *const rx_dev = DEVICE_DT_GET(DT_NODELABEL(test_video_emul_rx));
static struct video_buffer *vbuf;
static struct video_buffer *mbuf;

/* RGB565 gray that the imager produces for an exposure and a gain */
static uint16_t gray(uint32_t exposure, uint32_t gain)
{
	uint32_t num = exposure * gain;
	uint32_t den = EXPOSURE_DEF * GAIN_DEF;
	uint32_t r = MIN(0x0fU * num / den, 0x1fU);
	uint32_t g = MIN(0x1fU * num / den, 0x3fU);
	uint32_t b = MIN(0x0fU * num / den, 0x1fU);

	return (uint16_t)((r << 11) | (g << 5) | b);
}

static void set_ctrl(uint32_t id, int32_t val)
{
	struct video_control ctrl = {.id = id, .val = val};

	zassert_ok(video_set_ctrl(rx_dev, &ctrl), "control 0x%08x", id);
}

/* Queue the buffers and wait for the next frame and its statistics */
static uint32_t capture(void)
{
	struct video_emul_rx_stats stats;
	struct video_buffer *out = vbuf;
	struct video_buffer *meta = mbuf;
	uint32_t sum = 0;

	zassert_ok(video_enqueue(rx_dev, mbuf));
	zassert_ok(video_enqueue(rx_dev, vbuf));
	zassert_ok(video_dequeue(rx_dev, &out, K_SECONDS(1)));
	zassert_ok(video_dequeue(rx_dev, &meta, K_SECONDS(1)));
	zassert_equal(out, vbuf);
	zassert_equal(meta, mbuf);

	/* The statistics belong to the frame and measure it */
	zassert_equal(mbuf->sequence, vbuf->sequence);
	memcpy(&stats, mbuf->buffer, sizeof(stats));
	for (size_t i = 0; i < vbuf->bytesused; i++) {
		sum += vbuf->buffer[i];
	}
	zassert_equal(stats.sum, sum, "frame %u", vbuf->sequence);

	return vbuf->sequence;
}

static uint16_t first_pixel(void)
{
	return sys_get_le16(vbuf->buffer);
}

static uint32_t stats_sum(void)
{
	struct video_emul_rx_stats stats;

	memcpy(&stats, mbuf->buffer, sizeof(stats));

	return stats.sum;
}

static void stream_start(void)
{
	zassert_ok(video_stream_start(rx_dev, VIDEO_BUF_TYPE_META_OUTPUT));
	zassert_ok(video_stream_start(rx_dev, VIDEO_BUF_TYPE_OUTPUT));
}

static void *emul_camera_setup(void)
{
	struct video_format fmt = {.type = VIDEO_BUF_TYPE_OUTPUT};
	struct video_format meta_fmt = {
		.type = VIDEO_BUF_TYPE_META_OUTPUT,
		.pixelformat = VIDEO_META_FMT_EMUL_RX_STATS,
	};

	zassert_true(device_is_ready(rx_dev));
	zassert_ok(video_get_format(rx_dev, &fmt));
	zassert_equal(fmt.pixelformat, VIDEO_PIX_FMT_RGB565);
	zassert_ok(video_set_format(rx_dev, &meta_fmt));

	vbuf = video_buffer_alloc(fmt.pitch * fmt.height, K_NO_WAIT);
	zassert_not_null(vbuf);
	vbuf->type = VIDEO_BUF_TYPE_OUTPUT;
	mbuf = video_buffer_alloc(meta_fmt.size, K_NO_WAIT);
	zassert_not_null(mbuf);
	mbuf->type = VIDEO_BUF_TYPE_META_OUTPUT;

	return NULL;
}

static void emul_camera_before(void *fixture)
{
	ARG_UNUSED(fixture);

	/* Stopped, the controls apply at once */
	set_ctrl(VIDEO_CID_EXPOSURE, EXPOSURE_DEF);
	set_ctrl(VIDEO_CID_ANALOGUE_GAIN, GAIN_DEF);
}

static void emul_camera_after(void *fixture)
{
	ARG_UNUSED(fixture);

	zassert_ok(video_stream_stop(rx_dev, VIDEO_BUF_TYPE_OUTPUT));
	zassert_ok(video_stream_stop(rx_dev, VIDEO_BUF_TYPE_META_OUTPUT));
}

ZTEST(video_emul_camera, test_frames_paced_and_dropped)
{
	uint32_t sequence;
	uint32_t period;
	uint32_t last;

	stream_start();

	sequence = capture();
	last = vbuf->timestamp;
	zassert_equal(capture(), sequence + 1, "frames were dropped while a buffer was queued");
	period = vbuf->timestamp - last;
	last = vbuf->timestamp;
	sequence = vbuf->sequence;
	zassert_true(period > 0);

	/* The frames produced while no buffer is queued are dropped, but counted */
	k_sleep(K_MSEC(10 * period));
	zassert_true(capture() > sequence + 1, "no frame counted as dropped");
	zassert_equal(vbuf->sequence - sequence, (vbuf->timestamp - last + period / 2) / period,
		      "frame %u after %u ms, at one frame every %u ms", vbuf->sequence,
		      vbuf->timestamp - last, period);
}

ZTEST(video_emul_camera, test_exposure_and_gain_change_the_image)
{
	uint32_t sum;

	stream_start();
	capture();
	zassert_equal(first_pixel(), gray(EXPOSURE_DEF, GAIN_DEF), "pixel 0x%04x", first_pixel());
	sum = stats_sum();
	emul_camera_after(NULL);

	/* Twice the exposure doubles every component of the gray, and the statistics see it */
	set_ctrl(VIDEO_CID_EXPOSURE, 2 * EXPOSURE_DEF);
	stream_start();
	capture();
	zassert_equal(first_pixel(), gray(2 * EXPOSURE_DEF, GAIN_DEF), "pixel 0x%04x",
		      first_pixel());
	zassert_true(stats_sum() > sum, "statistics %u, before %u", stats_sum(), sum);
	emul_camera_after(NULL);

	/* Too much light saturates */
	set_ctrl(VIDEO_CID_ANALOGUE_GAIN, 4 * GAIN_DEF);
	stream_start();
	capture();
	zassert_equal(first_pixel(), 0xffff, "pixel 0x%04x", first_pixel());
}

ZTEST(video_emul_camera, test_controls_take_effect_frames_later)
{
	uint32_t sequence;

	stream_start();
	sequence = capture();
	zassert_equal(first_pixel(), gray(EXPOSURE_DEF, GAIN_DEF));

	/*
	 * Set both together: as on many sensors, the gain lands on the next frame and the exposure
	 * on the one after, so for one frame the image has the new gain with the old exposure.
	 */
	set_ctrl(VIDEO_CID_EXPOSURE, 2 * EXPOSURE_DEF);
	set_ctrl(VIDEO_CID_ANALOGUE_GAIN, 2 * GAIN_DEF);

	zassert_equal(capture(), sequence + 1);
	zassert_equal(first_pixel(), gray(EXPOSURE_DEF, 2 * GAIN_DEF), "frame %u: 0x%04x",
		      vbuf->sequence, first_pixel());

	zassert_equal(capture(), sequence + 2);
	zassert_equal(first_pixel(), gray(2 * EXPOSURE_DEF, 2 * GAIN_DEF), "frame %u: 0x%04x",
		      vbuf->sequence, first_pixel());
}

ZTEST(video_emul_camera, test_controls_count_dropped_frames)
{
	uint32_t sequence;

	stream_start();
	sequence = capture();

	/* The delay counts frames, not buffers: frames dropped meanwhile count too */
	set_ctrl(VIDEO_CID_EXPOSURE, 2 * EXPOSURE_DEF);
	k_sleep(K_MSEC(500));
	zassert_true(capture() > sequence + 2);
	zassert_equal(first_pixel(), gray(2 * EXPOSURE_DEF, GAIN_DEF), "frame %u: 0x%04x",
		      vbuf->sequence, first_pixel());
}

ZTEST_SUITE(video_emul_camera, NULL, emul_camera_setup, emul_camera_before, emul_camera_after,
	    NULL);
