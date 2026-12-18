/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Groups of controls applied together on one frame of the emulated camera, whose buffers
 * carry the tag of the group.
 */

#include <zephyr/drivers/video.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/video/video.h>
#include <zephyr/ztest.h>

#define EXPOSURE_DEF 100
#define GAIN_DEF     16

/* Pixels of the gray pattern with the light scaled by 1/2, 1, 2 and 4, as in main.c */
#define GRAY_HALF 0x5acb
#define GRAY_X1   0x7bef
#define GRAY_X2   0xad55
#define GRAY_X4   0xe75c

/* Private control of the emulated imager, which it cannot apply on a given frame */
#define EMUL_IMAGER_CID_CUSTOM (VIDEO_CID_PRIVATE_BASE + 0x01)

/* Frames captured back to back, with a buffer queued for each so that none is dropped */
#define FRAMES 4

static const struct device *const rx_dev = DEVICE_DT_GET(DT_NODELABEL(test_video_emul_rx));
static struct video_buffer *vbufs[FRAMES];
static struct video_buffer *mbuf;

static void set_ctrl(uint32_t id, int32_t val)
{
	struct video_control ctrl = {.id = id, .val = val};

	zassert_ok(video_set_ctrl(rx_dev, &ctrl), "control 0x%08x", id);
}

static int queue_exposure_gain(int32_t exposure, int32_t gain, uint32_t tag)
{
	const struct video_control ctrls[] = {
		{.id = VIDEO_CID_EXPOSURE, .val = exposure},
		{.id = VIDEO_CID_ANALOGUE_GAIN, .val = gain},
	};

	return video_queue_ctrls(rx_dev, ctrls, ARRAY_SIZE(ctrls), tag);
}

static void enqueue_all(void)
{
	for (size_t i = 0; i < FRAMES; i++) {
		zassert_ok(video_enqueue(rx_dev, vbufs[i]));
	}
}

static void dequeue_all(void)
{
	for (size_t i = 0; i < FRAMES; i++) {
		/* The type of the buffer passed in selects the queue */
		struct video_buffer *out = vbufs[i];

		zassert_ok(video_dequeue(rx_dev, &out, K_SECONDS(1)));
		zassert_equal(out, vbufs[i]);
		if (i > 0) {
			zassert_equal(out->sequence, vbufs[i - 1]->sequence + 1, "frame dropped");
		}
	}
}

static uint16_t pixel(size_t i)
{
	return sys_get_le16(vbufs[i]->buffer);
}

static void check_frame(size_t i, uint16_t px, uint32_t tag)
{
	zassert_equal(pixel(i), px, "frame %u: 0x%04x, not 0x%04x", vbufs[i]->sequence, pixel(i),
		      px);
	zassert_equal(vbufs[i]->tag, tag, "frame %u: tag %u, not %u", vbufs[i]->sequence,
		      vbufs[i]->tag, tag);
}

static void *requests_setup(void)
{
	struct video_format fmt = {.type = VIDEO_BUF_TYPE_OUTPUT};

	zassert_ok(video_get_format(rx_dev, &fmt));

	for (size_t i = 0; i < FRAMES; i++) {
		vbufs[i] = video_buffer_alloc(fmt.pitch * fmt.height, K_NO_WAIT);
		zassert_not_null(vbufs[i]);
		vbufs[i]->type = VIDEO_BUF_TYPE_OUTPUT;
	}

	mbuf = video_buffer_alloc(64, K_NO_WAIT);
	zassert_not_null(mbuf);
	mbuf->type = VIDEO_BUF_TYPE_META_OUTPUT;

	return NULL;
}

static void requests_before(void *fixture)
{
	ARG_UNUSED(fixture);

	/* Stopped, the controls apply at once */
	set_ctrl(VIDEO_CID_EXPOSURE, EXPOSURE_DEF);
	set_ctrl(VIDEO_CID_ANALOGUE_GAIN, GAIN_DEF);
}

static void requests_after(void *fixture)
{
	ARG_UNUSED(fixture);

	/* Stopping drops the groups still waiting for their frame */
	zassert_ok(video_stream_stop(rx_dev, VIDEO_BUF_TYPE_OUTPUT));
	zassert_ok(video_stream_stop(rx_dev, VIDEO_BUF_TYPE_META_OUTPUT));
}

ZTEST(video_emul_camera_requests, test_group_lands_on_one_frame)
{
	zassert_ok(video_stream_start(rx_dev, VIDEO_BUF_TYPE_OUTPUT));
	enqueue_all();

	/*
	 * The exposure takes 2 frames and the gain 1: set one by one, a frame would have the new
	 * gain with the old exposure. Queued together, both land on the second frame, and only
	 * that frame has the tag.
	 */
	zassert_ok(queue_exposure_gain(2 * EXPOSURE_DEF, 2 * GAIN_DEF, 7));
	dequeue_all();

	check_frame(0, GRAY_X1, 0);
	check_frame(1, GRAY_X4, 7);
	check_frame(2, GRAY_X4, 0);
	check_frame(3, GRAY_X4, 0);
}

ZTEST(video_emul_camera_requests, test_groups_bracket_the_exposure)
{
	/* Queued back to back, groups land on consecutive frames */
	zassert_ok(queue_exposure_gain(EXPOSURE_DEF / 2, GAIN_DEF, 1));
	zassert_ok(queue_exposure_gain(EXPOSURE_DEF, GAIN_DEF, 2));
	zassert_ok(queue_exposure_gain(2 * EXPOSURE_DEF, GAIN_DEF, 3));

	zassert_ok(video_stream_start(rx_dev, VIDEO_BUF_TYPE_OUTPUT));
	enqueue_all();
	dequeue_all();

	zassert_equal(vbufs[0]->sequence, 0);
	check_frame(0, GRAY_HALF, 1);
	check_frame(1, GRAY_X1, 2);
	check_frame(2, GRAY_X2, 3);
	check_frame(3, GRAY_X2, 0);
}

ZTEST(video_emul_camera_requests, test_statistics_carry_the_tag)
{
	struct video_buffer *out = vbufs[0];

	zassert_ok(queue_exposure_gain(EXPOSURE_DEF, 2 * GAIN_DEF, 5));

	zassert_ok(video_stream_start(rx_dev, VIDEO_BUF_TYPE_META_OUTPUT));
	zassert_ok(video_stream_start(rx_dev, VIDEO_BUF_TYPE_OUTPUT));
	zassert_ok(video_enqueue(rx_dev, mbuf));
	zassert_ok(video_enqueue(rx_dev, vbufs[0]));
	zassert_ok(video_dequeue(rx_dev, &out, K_SECONDS(1)));
	zassert_equal(out, vbufs[0]);
	out = mbuf;
	zassert_ok(video_dequeue(rx_dev, &out, K_SECONDS(1)));
	zassert_equal(out, mbuf);

	check_frame(0, GRAY_X2, 5);
	zassert_equal(mbuf->sequence, vbufs[0]->sequence);
	zassert_equal(mbuf->tag, 5);
}

ZTEST(video_emul_camera_requests, test_invalid_groups)
{
	const struct video_control custom = {.id = EMUL_IMAGER_CID_CUSTOM, .val = 1};
	struct video_control ctrl = {.id = VIDEO_CID_EXPOSURE};

	zassert_equal(queue_exposure_gain(EXPOSURE_DEF, 1000, 1), -ERANGE);
	zassert_equal(queue_exposure_gain(EXPOSURE_DEF, GAIN_DEF, 0), -EINVAL);
	zassert_equal(video_queue_ctrls(rx_dev, &custom, 1, 1), -ENOTSUP);

	/* Nothing of a rejected group is kept */
	zassert_ok(video_get_ctrl(rx_dev, &ctrl));
	zassert_equal(ctrl.val, EXPOSURE_DEF);

	/* A queued group is what the controls report */
	zassert_ok(queue_exposure_gain(3 * EXPOSURE_DEF, GAIN_DEF, 1));
	zassert_ok(video_get_ctrl(rx_dev, &ctrl));
	zassert_equal(ctrl.val, 3 * EXPOSURE_DEF);

	/* The imager holds 4 groups waiting for their frame */
	for (uint32_t tag = 2; tag <= 4; tag++) {
		zassert_ok(queue_exposure_gain(EXPOSURE_DEF, GAIN_DEF, tag));
	}
	zassert_equal(queue_exposure_gain(EXPOSURE_DEF, GAIN_DEF, 5), -ENOBUFS);
}

ZTEST_SUITE(video_emul_camera_requests, NULL, requests_setup, requests_before, requests_after,
	    NULL);
