// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <stdint.h>
#include <stddef.h>

typedef int (*batch_writer)(const uint8_t *, size_t);
int hevc_slice(const uint8_t *data, size_t size, uint64_t pts_us, int last,
               batch_writer emit);
int openhd_video(const uint8_t *data, size_t size, const uint8_t *header);
