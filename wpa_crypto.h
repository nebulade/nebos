/* WPA2-PSK crypto for the ring-3 supplicant (wpa.c): SHA-1, HMAC-SHA1,
 * PBKDF2-HMAC-SHA1 (PMK), the 802.11i PRF (PTK), AES-128 and the RFC 3394
 * key unwrap (GTK).  Pure freestanding C with host vectors (make test-wpa).
 * CCMP itself runs in the WiFi firmware. */
#ifndef WPA_CRYPTO_H
#define WPA_CRYPTO_H

#define SHA1_LEN 20

void sha1(const unsigned char *d, unsigned int n, unsigned char out[20]);
void hmac_sha1(const unsigned char *key, unsigned int klen,
	       const unsigned char *d, unsigned int n, unsigned char out[20]);
/* Two-part message (PRF and the EAPOL MIC use it to avoid a copy). */
void hmac_sha1_2(const unsigned char *key, unsigned int klen,
		 const unsigned char *d1, unsigned int n1,
		 const unsigned char *d2, unsigned int n2,
		 unsigned char out[20]);
void pbkdf2_sha1(const unsigned char *pass, unsigned int plen,
		 const unsigned char *salt, unsigned int slen,
		 unsigned int iterations, unsigned char *out, unsigned int olen);
/* PRF-n (IEEE 802.11-2016 12.7.1.2): HMAC-SHA1(K, A || 0 || B || i). */
void wpa_prf(const unsigned char *key, unsigned int klen, const char *label,
	     const unsigned char *b, unsigned int blen,
	     unsigned char *out, unsigned int olen);

void aes128_setkey(unsigned int rk[44], const unsigned char key[16]);
void aes128_encrypt(const unsigned int rk[44], const unsigned char in[16],
		    unsigned char out[16]);
void aes128_decrypt(const unsigned int rk[44], const unsigned char in[16],
		    unsigned char out[16]);
/* RFC 3394 unwrap: `n` = wrapped length (multiple of 8, >= 24); writes
 * n - 8 bytes.  0 on success, -1 when the integrity check fails. */
int aes_unwrap(const unsigned char kek[16], const unsigned char *in,
	       unsigned int n, unsigned char *out);

#endif
