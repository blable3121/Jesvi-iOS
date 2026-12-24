/*
 * minicrypto: SHA-256 with the processor's own instructions (FEAT_SHA256), where it has them. The "built-in corecrypto"
 * of the XNU sources has a portable one alone for this build, and every page of a program that comes in is hashed (its code
 * signature), as is a program's list of entitlements each time one of them is asked for.
 *
 * Written from FIPS 180-4 and the Arm Architecture Reference Manual (SHA256H, SHA256H2, SHA256SU0, SHA256SU1). Checked at
 * boot against reference vectors (mc_digest_selftest).
 */
#include <arm_neon.h>
#include <corecrypto/ccdigest.h>
#include <corecrypto/ccdigest_priv.h>
#include <corecrypto/cc_priv.h>
#include <corecrypto/ccsha2.h>
#include <string.h>

#include "minicrypto.h"

extern void ccdigest_final_64be(const struct ccdigest_info *di, ccdigest_ctx_t ctx, unsigned char *digest);
extern const struct ccdigest_info ccsha256_ltc_di;
extern const uint32_t ccsha256_K[64];
extern const uint32_t ccsha256_initial_state[8];

__attribute__((target("sha2"))) static void
mc_sha256_compress(ccdigest_state_t state, size_t blocks, const void *in)
{
	uint32_t *const words = (uint32_t *)(void *)state;
	const uint8_t *data = in;
	uint32x4_t abcd = vld1q_u32(words), efgh = vld1q_u32(words + 4);

	for (; blocks != 0; blocks--, data += 64) {
		const uint32x4_t abcd_was = abcd, efgh_was = efgh;
		uint32x4_t w[4];

		for (unsigned i = 0; i < 4; i++) {
			w[i] = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(data + 16 * i)));
		}
		for (unsigned round = 0; round < 64; round += 4) {
			const unsigned i = round / 4 % 4;
			const uint32x4_t wk = vaddq_u32(w[i], vld1q_u32(ccsha256_K + round)), before = abcd;

			abcd = vsha256hq_u32(abcd, efgh, wk);
			efgh = vsha256h2q_u32(efgh, before, wk);
			if (round < 48) {               /* the words 16 rounds on, in the place of these */
				w[i] = vsha256su1q_u32(vsha256su0q_u32(w[i], w[(i + 1) % 4]), w[(i + 2) % 4], w[(i + 3) % 4]);
			}
		}
		abcd = vaddq_u32(abcd, abcd_was);
		efgh = vaddq_u32(efgh, efgh_was);
	}
	vst1q_u32(words, abcd);
	vst1q_u32(words + 4, efgh);
}

static const struct ccdigest_info mc_sha256_arm_di = {
	.output_size = CCSHA256_OUTPUT_SIZE,
	.state_size = CCSHA256_STATE_SIZE,
	.block_size = CCSHA256_BLOCK_SIZE,
	.oid_size = ccoid_sha256_len,
	.oid = CC_DIGEST_OID_SHA256,
	.initial_state = ccsha256_initial_state,
	.compress = mc_sha256_compress,
	.final = ccdigest_final_64be,
	.impl = CC_IMPL_SHA256_LTC,
};

/* What ccsha256_di() answers. */
const struct ccdigest_info *
mc_sha256_di(void)
{
	const uint64_t features = __builtin_arm_rsr64("ID_AA64ISAR0_EL1");

	return (features >> 12 & 0xf) != 0 ? &mc_sha256_arm_di : &ccsha256_ltc_di;
}

/* The digests of "abc" and of the pattern of mc_digest_selftest, in uneven pieces: "sha256", or NULL when both are right. */
const char *
mc_sha256_selftest(void)
{
	static const uint8_t abc[32] = { 0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea, 0x41, 0x41, 0x40, 0xde, 0x5d, 0xae, 0x22, 0x23, 0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17, 0x7a, 0x9c, 0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad };
	static const uint8_t whole[32] = { 0x04, 0x77, 0x3f, 0x87, 0x26, 0xc8, 0x1c, 0xaf, 0xcf, 0xa1, 0xa0, 0x9a, 0x82, 0x66, 0x4b, 0x98, 0xb0, 0x0d, 0x20, 0x21, 0x03, 0x1a, 0x17, 0x15, 0xbc, 0xa1, 0x15, 0x4f, 0x2d, 0xad, 0x34, 0x72 };
	const struct ccdigest_info *di = mc_sha256_di();
	uint8_t pattern[300], out[32];

	mc_digest(di, 3, "abc", out);
	if (memcmp(out, abc, sizeof(abc)) != 0) {
		return "sha256";
	}
	for (unsigned i = 0; i < sizeof(pattern); i++) {
		pattern[i] = (uint8_t)(i * 7 + 3);
	}
	ccdigest_di_decl(di, ctx);
	ccdigest_init(di, ctx);
	ccdigest_update(di, ctx, 1, pattern);
	ccdigest_update(di, ctx, 130, pattern + 1);
	ccdigest_update(di, ctx, 169, pattern + 131);
	di->final(di, ctx, out);
	return memcmp(out, whole, sizeof(whole)) != 0 ? "sha256" : NULL;
}
