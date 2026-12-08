/*
 * bsty_vectors.h - known-answer vectors for the BSTY PoW hash.
 *
 * Every expected hash below was produced by the GlobalBoost-Y wallet's
 * own yescrypt code (tools/ref/wallet_yescrypt, unmodified copy of the
 * wallet's src/crypto/yescrypt) via tools/ref/ref_hash.c.
 * Regenerate with: make vectors
 *
 * Hashes are raw output bytes (as stored in uint256), not display order.
 */
#ifndef BSTY_VECTORS_H
#define BSTY_VECTORS_H

static const struct { const char *header; const char *hash; } bsty_vectors[] = {
	/* BSTY mainnet genesis block header (nonce 237174) */
	{ "0100000000000000000000000000000000000000000000000000000000000000000000001c89def5954058ec8e08068c6b20eabd844d9a8181e2bf16f688323dd315d7ace0260e54f0ff0f1e769e0300",
	  "e3bbda5bcb03a78d017efd0caba75685ce32cbfc1bebb292700a6749510f0000" },
	/* yespower upstream BSTY test input: byte i = i*3 */
	{ "000306090c0f1215181b1e2124272a2d303336393c3f4245484b4e5154575a5d606366696c6f7275787b7e8184878a8d909396999c9fa2a5a8abaeb1b4b7babdc0c3c6c9cccfd2d5d8dbdee1e4e7eaed",
	  "5ea2b2956a9eace30a3237ff1d441edee1dc25aab8f0ea15c12165f83a7bc265" },
	/* all zero */
	{ "0000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000",
	  "3180c195018c9ed96d5865346acde80b951e49a84c0bccb9f67f6ca5fb964868" },
	/* all 0xff */
	{ "ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff",
	  "b9bde557141c9989a337b6a5f46d8bbe7ec44327b0a02d0ad895f83ada509d58" },
	/* duplicate index in final SMix2 (edge case 1) */
	{ "1cb742503c9a96d5f4ab9079fb771e3590dfbe2ea33fd700dfd6c662b117d7fa6154e9fb5057c19b0fac848f440d78e805e858902f19afd77075c981311cfe4934169cfdf2d7b828c45619d764a88dcc",
	  "72a6db2fef7f1bd475de6cdf44cfd06af551cbeba64c4b0ac958c64e7492b5b0" },
	/* duplicate index in final SMix2 (edge case 2) */
	{ "e2b77cca9b69307b5f1f7dd72edead7701ba6b317d6cebe600fda873e178acf8f6c95b820f866e5716a40cf4fa3ac816d4449d048926b9dcc6f48c7e574412e1cb05115430179feaccf0f9e26bd4b546",
	  "28fe70e623c394fad08fea325ce5e4c70b23871fd2031c7ad8ad287cc9cca7ff" },
	/* random header 1 */
	{ "86ab2002d321df4247071fc2711ab878a25834c5f427860a3f53931ca7a38e45d60af35f92c52c93459eea1e4dad5f0c3e1ebc610640375b22de06f3c4cd08521b6d682d0383cf9481834fa674cf8ae0",
	  "ecc677edd658853d55c55764413a2ccf4daab509c37b8b063108af464f372598" },
	/* random header 2 */
	{ "4d591e2a00ca8cfb8572458b05a2b81a2b66088a4a4093d002590c37ec8e71062f1e279944fa151f73ddf21fdba3db51608121148671d2be1c6e99b07857c8b24d933ed53d1818b6997abea9255c47d8",
	  "0d3bb44953628c0eb06c222759141091c9e75b7aac1d71baa9e0706ce7374086" },
	/* random header 3 */
	{ "f9c56c28025fd19b2be670d68dd72b5744dff4de7415d767ab860ccfec3feaedc121b6402e3ec6269db3f05393f660fa2009a6255bd47da97ff02c6c1b9c99ada16074d4b771dcafbb49595de0df434a",
	  "5ab3584062c8399b1cd0b0f9adb12256d3cc7a54c437637d88f52671bf698a68" },
	/* random header 4 */
	{ "6a8105599d6be8ac6adcd01aab7cf43b8e0555f14e712042d379916cd06be259c81ef5a53a8ff5ca53abd17b1715967d344b46ce591db10e5e2809fbed46b23f5c3a65daabafb9913f64606c4a671c02",
	  "1801cefe210e901031fc65c10fa808d6da6871a3884bf9cc6bc8a6f62e46c98a" },
};

#endif
