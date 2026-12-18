# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(video_emul_camera)

if(CONFIG_VIDEO_EMUL_IMAGER_HOST_FRAMES)
  # The scene comes from the host, written by the test suite through the FIFO writer of the
  # native_sim_fifo test, built in the native simulator runner context.
  set(FIFO_WRITER_DIR ${ZEPHYR_BASE}/tests/subsys/video/native_sim_fifo/src)
  target_sources(app PRIVATE src/host.c)
  target_include_directories(app PRIVATE ${FIFO_WRITER_DIR})
  target_sources(native_simulator INTERFACE ${FIFO_WRITER_DIR}/fifo_writer_bottom.c)
else()
  target_sources(app PRIVATE src/main.c src/requests.c)
endif()
