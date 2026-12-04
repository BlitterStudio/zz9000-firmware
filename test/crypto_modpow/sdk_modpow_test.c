/* sdk_modpow against Python pow() results (modpow_vectors.h) and its input
 * checks. */
/* SPDX-License-Identifier: GPL-3.0-or-later */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "sdk_crypto.h"
#include "modpow_vectors.h"

static int failures;

static void check(int ok, const char *what)
{
	if (!ok) {
		printf("FAIL %s\n", what);
		failures++;
	}
}

static void check_kat(const uint8_t *base, const uint8_t *exp, uint32_t exp_length,
		      const uint8_t *mod, uint32_t mod_length, const uint8_t *want,
		      const char *what)
{
	uint8_t out[SDK_MODPOW_MAX_BYTES];

	memset(out, 0xa5, sizeof(out));
	check(sdk_modpow(base, exp, exp_length, mod, mod_length, out) == 1 &&
	      memcmp(out, want, mod_length) == 0, what);
}

int main(void)
{
	uint8_t buf[SDK_MODPOW_MAX_BYTES + 1];
	uint8_t padded_n[385], padded_g[385], padded_r[385], out[385];
	uint8_t one[384], zero_exp[1] = { 0 };
	uint8_t m_even[384], m_one[3] = { 0, 0, 1 };

	check_kat(srp_g, srp_e32, sizeof(srp_e32), srp_n, sizeof(srp_n), srp_r32,
		  "3072-bit modulus, 256-bit exponent");
	check_kat(srp_g, srp_e64, sizeof(srp_e64), srp_n, sizeof(srp_n), srp_r64,
		  "3072-bit modulus, 512-bit exponent");
	check_kat(srp_g, srp_e128, sizeof(srp_e128), srp_n, sizeof(srp_n), srp_r128,
		  "3072-bit modulus, 1024-bit exponent");
	check_kat(big_b, big_e, sizeof(big_e), big_m, sizeof(big_m), big_r,
		  "4096-bit modulus, 4096-bit exponent");

	/* the result written over the base */
	memcpy(buf, srp_g, sizeof(srp_g));
	check(sdk_modpow(buf, srp_e64, sizeof(srp_e64), srp_n, sizeof(srp_n), buf) == 1 &&
	      memcmp(buf, srp_r64, sizeof(srp_r64)) == 0, "dst overlapping base");

	/* a leading zero byte widens every number by one byte */
	padded_n[0] = padded_g[0] = padded_r[0] = 0;
	memcpy(padded_n + 1, srp_n, sizeof(srp_n));
	memcpy(padded_g + 1, srp_g, sizeof(srp_g));
	memcpy(padded_r + 1, srp_r32, sizeof(srp_r32));
	check_kat(padded_g, srp_e32, sizeof(srp_e32), padded_n, sizeof(padded_n), padded_r,
		  "modulus with a leading zero byte");

	/* x^0 = 1 */
	memset(one, 0, sizeof(one));
	one[sizeof(one) - 1] = 1;
	check_kat(srp_g, zero_exp, sizeof(zero_exp), srp_n, sizeof(srp_n), one,
		  "zero exponent");

	/* refusals */
	memcpy(m_even, srp_n, sizeof(srp_n));
	m_even[sizeof(m_even) - 1] ^= 1;
	check(sdk_modpow(srp_g, srp_e32, 32, m_even, sizeof(m_even), out) == 0, "even modulus");
	check(sdk_modpow(m_one, srp_e32, 32, m_one, sizeof(m_one), out) == 0, "modulus 1");
	check(sdk_modpow(srp_n, srp_e32, 32, srp_n, sizeof(srp_n), out) == 0, "base equal to modulus");
	check(sdk_modpow(srp_g, srp_e32, 0, srp_n, sizeof(srp_n), out) == 0, "empty exponent");
	check(sdk_modpow(srp_g, srp_e32, 32, srp_n, 0, out) == 0, "empty modulus");
	memset(buf, 0xff, sizeof(buf));
	check(sdk_modpow(buf, srp_e32, 32, buf, SDK_MODPOW_MAX_BYTES + 1, out) == 0,
	      "modulus above the limit");
	check(sdk_modpow(srp_g, buf, SDK_MODPOW_MAX_BYTES + 1, srp_n, sizeof(srp_n), out) == 0,
	      "exponent above the limit");

	if (failures) {
		printf("sdk_modpow: %d failure(s)\n", failures);
		return 1;
	}
	puts("sdk_modpow: ok");
	return 0;
}
