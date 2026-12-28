/*
 * NEON exactness of the CPU rasteriser's GL_MODULATE product
 * (modulate() in minigl_raster.c).
 *
 * The NEON branch only exists on ARM; every host suite compiles the scalar
 * one.  run.sh builds this for ARM and runs it under qemu-arm.  Every byte of
 * the result must be round(a * b / 255), for all 65,536 pairs of bytes in
 * each of the four lanes.  Exits non-zero at the first difference.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <stdint.h>
#include <stdio.h>

#if !defined(__ARM_NEON)
#error "without NEON this would test the scalar branch"
#endif

/* A MINIGL_HOST_TEST hook of minigl_raster.c. */
uint32_t minigl_raster_test_modulate(uint32_t left, uint32_t right);

int main(void)
{
	uint32_t a, b;
	unsigned lane;

	for (a = 0U; a < 256U; ++a) {
		for (b = 0U; b < 256U; ++b) {
			/* A different value in every lane; as b runs, each takes all
			 * 256. */
			const uint32_t left = a * 0x01010101U;
			const uint32_t right = (b << 24) | ((b ^ 0x55U) << 16) |
			                       ((255U - b) << 8) | ((b + 1U) & 0xffU);
			const uint32_t got = minigl_raster_test_modulate(left, right);

			for (lane = 0U; lane < 4U; ++lane) {
				const uint32_t factor = (right >> (8U * lane)) & 0xffU;
				const uint32_t want = (a * factor + 127U) / 255U;
				const uint32_t result = (got >> (8U * lane)) & 0xffU;

				if (result != want) {
					printf("modulate_neon_test: %u x %u is %u in lane %u, "
					       "not %u\n", (unsigned)a, (unsigned)factor,
					       (unsigned)result, lane, (unsigned)want);
					return 1;
				}
			}
		}
	}
	printf("modulate_neon_test: 65536 pairs exact in every lane\n");
	return 0;
}
