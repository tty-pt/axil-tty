#ifndef AXIL_TTY_PRIVSEP_CRYPTO_H
#define AXIL_TTY_PRIVSEP_CRYPTO_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define TTY_TICKET_MAX_LEN 160
#define TTY_TICKET_MAX_TTL 86400

static void
tty_memzero(void *p, size_t n)
{
	volatile unsigned char *vp = (volatile unsigned char *)p;
	while (n--)
		*vp++ = 0;
}

static int
tty_ct_eq(const void *a, const void *b, size_t n)
{
	const unsigned char *pa = (const unsigned char *)a;
	const unsigned char *pb = (const unsigned char *)b;
	unsigned char diff = 0;
	for (size_t i = 0; i < n; i++)
		diff |= (unsigned char)(pa[i] ^ pb[i]);
	return diff == 0;
}

/* ------------------------------------------------------------------ */
/* Pure-C FIPS 180-4 SHA-256 + RFC 2104 HMAC-SHA256                    */
/* ------------------------------------------------------------------ */

struct tty_sha256_ctx {
	uint32_t state[8];
	uint64_t bitlen;
	unsigned char buf[64];
	size_t buflen;
};

static inline uint32_t
tty_rotr32(uint32_t x, unsigned n)
{
	return (x >> n) | (x << (32 - n));
}

static void
tty_sha256_transform(struct tty_sha256_ctx *ctx, const unsigned char blk[64])
{
	static const uint32_t K[64] = {
		0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U,
		0x3956c25bU, 0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U,
		0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U,
		0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U,
		0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU,
		0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU,
		0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U,
		0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U,
		0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U,
		0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
		0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U,
		0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U,
		0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U,
		0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
		0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U,
		0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U
	};
	uint32_t w[64];
	for (int i = 0; i < 16; i++) {
		w[i] = ((uint32_t)blk[i * 4] << 24)
		     | ((uint32_t)blk[i * 4 + 1] << 16)
		     | ((uint32_t)blk[i * 4 + 2] << 8)
		     | ((uint32_t)blk[i * 4 + 3]);
	}
	for (int i = 16; i < 64; i++) {
		uint32_t s0 = tty_rotr32(w[i - 15], 7) ^ tty_rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
		uint32_t s1 = tty_rotr32(w[i - 2], 17) ^ tty_rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
		w[i] = w[i - 16] + s0 + w[i - 7] + s1;
	}
	uint32_t a = ctx->state[0], b = ctx->state[1], c = ctx->state[2], d = ctx->state[3];
	uint32_t e = ctx->state[4], f = ctx->state[5], g = ctx->state[6], h = ctx->state[7];
	for (int i = 0; i < 64; i++) {
		uint32_t S1 = tty_rotr32(e, 6) ^ tty_rotr32(e, 11) ^ tty_rotr32(e, 25);
		uint32_t ch = (e & f) ^ ((~e) & g);
		uint32_t t1 = h + S1 + ch + K[i] + w[i];
		uint32_t S0 = tty_rotr32(a, 2) ^ tty_rotr32(a, 13) ^ tty_rotr32(a, 22);
		uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
		uint32_t t2 = S0 + maj;
		h = g; g = f; f = e; e = d + t1;
		d = c; c = b; b = a; a = t1 + t2;
	}
	ctx->state[0] += a; ctx->state[1] += b; ctx->state[2] += c; ctx->state[3] += d;
	ctx->state[4] += e; ctx->state[5] += f; ctx->state[6] += g; ctx->state[7] += h;
	tty_memzero(w, sizeof(w));
}

static void
tty_sha256_init(struct tty_sha256_ctx *ctx)
{
	ctx->state[0] = 0x6a09e667U; ctx->state[1] = 0xbb67ae85U;
	ctx->state[2] = 0x3c6ef372U; ctx->state[3] = 0xa54ff53aU;
	ctx->state[4] = 0x510e527fU; ctx->state[5] = 0x9b05688cU;
	ctx->state[6] = 0x1f83d9abU; ctx->state[7] = 0x5be0cd19U;
	ctx->bitlen = 0;
	ctx->buflen = 0;
}

static void
tty_sha256_update(struct tty_sha256_ctx *ctx, const unsigned char *data, size_t len)
{
	for (size_t i = 0; i < len; i++) {
		ctx->buf[ctx->buflen++] = data[i];
		if (ctx->buflen == 64) {
			tty_sha256_transform(ctx, ctx->buf);
			ctx->bitlen += 512;
			ctx->buflen = 0;
		}
	}
}

static void
tty_sha256_final(struct tty_sha256_ctx *ctx, unsigned char out[32])
{
	uint64_t total_bits = ctx->bitlen + (uint64_t)ctx->buflen * 8;
	ctx->buf[ctx->buflen++] = 0x80;
	if (ctx->buflen > 56) {
		while (ctx->buflen < 64)
			ctx->buf[ctx->buflen++] = 0;
		tty_sha256_transform(ctx, ctx->buf);
		ctx->buflen = 0;
	}
	while (ctx->buflen < 56)
		ctx->buf[ctx->buflen++] = 0;
	for (int i = 7; i >= 0; i--)
		ctx->buf[ctx->buflen++] = (unsigned char)((total_bits >> (i * 8)) & 0xffU);
	tty_sha256_transform(ctx, ctx->buf);
	for (int i = 0; i < 8; i++) {
		out[i * 4]     = (unsigned char)((ctx->state[i] >> 24) & 0xffU);
		out[i * 4 + 1] = (unsigned char)((ctx->state[i] >> 16) & 0xffU);
		out[i * 4 + 2] = (unsigned char)((ctx->state[i] >> 8) & 0xffU);
		out[i * 4 + 3] = (unsigned char)(ctx->state[i] & 0xffU);
	}
	tty_memzero(ctx, sizeof(*ctx));
}

static void
tty_hmac_sha256(const unsigned char key[32],
                const unsigned char *msg, size_t msg_len,
                unsigned char mac[32])
{
	unsigned char k_ipad[64], k_opad[64], inner[32];
	struct tty_sha256_ctx ctx;

	memset(k_ipad, 0x36, sizeof(k_ipad));
	memset(k_opad, 0x5c, sizeof(k_opad));
	for (size_t i = 0; i < 32; i++) {
		k_ipad[i] ^= key[i];
		k_opad[i] ^= key[i];
	}

	tty_sha256_init(&ctx);
	tty_sha256_update(&ctx, k_ipad, sizeof(k_ipad));
	tty_sha256_update(&ctx, msg, msg_len);
	tty_sha256_final(&ctx, inner);

	tty_sha256_init(&ctx);
	tty_sha256_update(&ctx, k_opad, sizeof(k_opad));
	tty_sha256_update(&ctx, inner, sizeof(inner));
	tty_sha256_final(&ctx, mac);

	tty_memzero(k_ipad, sizeof(k_ipad));
	tty_memzero(k_opad, sizeof(k_opad));
	tty_memzero(inner, sizeof(inner));
}

/* ------------------------------------------------------------------ */
/* Canonical TTY Ticket Codec (must match axil-auth byte-for-byte)     */
/* Message: "axil-tty-v1\0" || username[64] || uid_be32 ||             */
/*          issued_be64 || expires_be64  (96 bytes total)              */
/* String:  "<uid>:<issued>:<expires>:<64-lowercase-hex-hmac>"         */
/* ------------------------------------------------------------------ */

static int
tty_ticket_build_msg(unsigned char msg[96], const char *username,
                     uint32_t uid, int64_t issued, int64_t expires)
{
	if (!username || !*username)
		return -1;
	size_t ulen = strlen(username);
	if (ulen >= 64)
		return -1;
	for (size_t i = 0; i < ulen; i++) {
		unsigned char c = (unsigned char)username[i];
		if (c < 0x21 || c > 0x7e || c == ':')
			return -1;
	}
	memset(msg, 0, 96);
	memcpy(msg, "axil-tty-v1", 12);
	memcpy(msg + 12, username, ulen);
	msg[76] = (unsigned char)((uid >> 24) & 0xffU);
	msg[77] = (unsigned char)((uid >> 16) & 0xffU);
	msg[78] = (unsigned char)((uid >> 8) & 0xffU);
	msg[79] = (unsigned char)(uid & 0xffU);
	uint64_t u_iss = (uint64_t)issued;
	uint64_t u_exp = (uint64_t)expires;
	for (int i = 0; i < 8; i++) {
		msg[80 + i] = (unsigned char)((u_iss >> ((7 - i) * 8)) & 0xffU);
		msg[88 + i] = (unsigned char)((u_exp >> ((7 - i) * 8)) & 0xffU);
	}
	return 0;
}

static int
tty_hex_nibble(char c)
{
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	return -1;
}

static int
tty_ticket_verify_internal(const unsigned char key[32], const char *username,
                           const char *ticket, int *uid_out)
{
	if (!key || !username || !*username || !ticket || !*ticket)
		return 0;

	char *end1 = NULL, *end2 = NULL, *end3 = NULL;
	if (ticket[0] < '0' || ticket[0] > '9')
		return 0;
	long long uid_ll = strtoll(ticket, &end1, 10);
	if (!end1 || *end1 != ':' || uid_ll < 0 || uid_ll > 2147483647LL)
		return 0;
	if (end1[1] < '0' || end1[1] > '9')
		return 0;
	long long issued_ll = strtoll(end1 + 1, &end2, 10);
	if (!end2 || *end2 != ':')
		return 0;
	if (end2[1] < '0' || end2[1] > '9')
		return 0;
	long long expires_ll = strtoll(end2 + 1, &end3, 10);
	if (!end3 || *end3 != ':')
		return 0;

	const char *hex = end3 + 1;
	if (strlen(hex) != 64)
		return 0;

	unsigned char given_mac[32];
	for (int i = 0; i < 32; i++) {
		int hi = tty_hex_nibble(hex[i * 2]);
		int lo = tty_hex_nibble(hex[i * 2 + 1]);
		if (hi < 0 || lo < 0)
			return 0;
		given_mac[i] = (unsigned char)((hi << 4) | lo);
	}

	int64_t now = (int64_t)time(NULL);
	if (issued_ll <= 0 || expires_ll < issued_ll)
		return 0;
	if ((expires_ll - issued_ll) > TTY_TICKET_MAX_TTL)
		return 0;
	if (now > expires_ll || issued_ll > now + 60)
		return 0;

	unsigned char msg[96], expected_mac[32];
	if (tty_ticket_build_msg(msg, username, (uint32_t)uid_ll,
	                         (int64_t)issued_ll, (int64_t)expires_ll) != 0)
		return 0;
	tty_hmac_sha256(key, msg, sizeof(msg), expected_mac);
	int ok = tty_ct_eq(given_mac, expected_mac, 32);
	tty_memzero(msg, sizeof(msg));
	tty_memzero(expected_mac, sizeof(expected_mac));
	tty_memzero(given_mac, sizeof(given_mac));
	if (!ok)
		return 0;
	if (uid_out)
		*uid_out = (int)uid_ll;
	return 1;
}

#endif /* AXIL_TTY_PRIVSEP_CRYPTO_H */
