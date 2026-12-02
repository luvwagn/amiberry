/*
 * The ZZ9000 firmware's subpicture engine (DVD SPU parse, PTS selection,
 * RLE decode and the YUY2/YCbCr blend kernels), built unchanged so the
 * emulated card draws the same pixels as the real one. The C source lives in
 * external/zz9000_subpicture; it is plain C99 that also compiles as C++.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "../external/zz9000_subpicture/sdk_media_subpicture.c"
