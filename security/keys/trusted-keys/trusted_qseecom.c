// SPDX-License-Identifier: GPL-2.0-only
/*
 * QSEECOM based trusted key backend.
 *
 * Sealing is delegated to the Keymaster trusted application: the payload is
 * imported as an AES key, and the resulting keyblob is what gets stored.  The
 * blob is encrypted by a key that never leaves the TrustZone, so it can only be
 * unsealed on the device that produced it.
 *
 * The application speaks a vendor dialect of the legacy Keymaster protocol:
 *
 *	request:  { u32 cmd; u32 param_offset; u32 param_count;
 *		    param_count * { u32 tag; u64 value } }
 *
 * Two quirks are worth remembering: numeric tags must be tagged ULONG
 * (0x3xxxxxxx) rather than UINT (0x2xxxxxxx), which this application rejects by
 * leaving the field at zero; and the response always starts with a status word.
 */

#define pr_fmt(fmt) "trusted_qseecom: " fmt

#include <linux/err.h>
#include <linux/firmware/qcom/qcom_qseecom_keymaster64.h>
#include <linux/firmware/qcom/qcom_tzmem.h>
#include <linux/key-type.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/random.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/types.h>

#include <linux/unaligned.h>

#include <keys/trusted-type.h>
#include <keys/trusted_qseecom.h>

/* Commands. */
#define TQ_CMD_GENERATE_KEY		0x108
#define TQ_CMD_UPGRADE_KEY		0x114
#define TQ_CMD_BEGIN_OPERATION		0x10f
#define TQ_CMD_UPDATE			0x111
#define TQ_CMD_FINISH			0x112

/*
 * Keymaster tags, with this application's required type nibbles.  These are
 * Qualcomm's, not AOSP's: the tag name decoder in km4 maps 0x20000001 to
 * PURPOSE, 0x20000004 to BLOCK_MODE and 0x20000006 to PADDING, while ALGORITHM
 * is 0x10000002 and numeric values such as KEY_SIZE are 0x3000xxxx.  A wrong
 * type nibble is silently dropped rather than rejected, so PURPOSE with the
 * 0x1 nibble leaves the key with no purposes at all and every operation fails
 * at the purpose check with -3.
 */
#define TQ_TAG_PURPOSE			0x20000001
#define TQ_TAG_ALGORITHM		0x10000002
#define TQ_TAG_KEY_SIZE			0x30000003
#define TQ_TAG_BLOCK_MODE		0x20000004
#define TQ_TAG_PADDING			0x20000006

/*
 * This TA encodes BOOL-valued tags with type nibble 7 rather than 1; its tag
 * name decoder maps 0x700001f4 to ALL_USERS, 0x700001f7 to NO_AUTH_REQUIRED
 * and 0x7000012f to ROLLBACK_RESISTANT.
 *
 * BEGIN requires both of these as key attributes.  user_auth_begin() rejects
 * the operation with -26 unless ALL_USERS (or a user binding) is present, and
 * the check it then calls rejects it again unless NO_AUTH_REQUIRED is set.
 * They are serialised into the keyblob and restored when it is deserialised.
 */
#define TQ_TAG_ALL_USERS		0x700001f4
#define TQ_TAG_NO_AUTH_REQUIRED		0x700001f7

/*
 * Operation parameters.  This application takes the IV of a non-ECB mode as
 * NONCE, addressed by offset and length into the request buffer rather than
 * carried inline.
 */
#define TQ_TAG_NONCE			0x900003e9

/* Version attributes the vendor HAL supplies on every generate. */
#define TQ_TAG_OS_VERSION		0x300002c1
#define TQ_TAG_OS_PATCHLEVEL		0x300002c2
#define TQ_TAG_VENDOR_PATCHLEVEL	0x300002ce
#define TQ_TAG_BOOT_PATCHLEVEL		0x300002cf
#define TQ_TAG_MIN_MAC_LENGTH		0x30000008
#define TQ_TAG_MAC_LENGTH		0x300003eb


#define TQ_PURPOSE_ENCRYPT		0
#define TQ_PURPOSE_DECRYPT		1
#define TQ_ALGORITHM_AES		32
#define TQ_BLOCK_MODE_GCM		0x20
#define TQ_PADDING_NONE		1
#define TQ_IV_LEN			16

/*
 * Size of the wrapping key.  This is unrelated to the payload length: the
 * payload is the data being encrypted, not the key doing the encryption.
 */
#define TQ_AES_KEY_BITS			256

/* Request/response buffer layout: request first page, response second. */
#define TQ_RSP_OFFSET			0x1000
#define TQ_RSP_LEN			0x1000
#define TQ_BUF_LEN			(TQ_RSP_OFFSET + TQ_RSP_LEN)

#define TQ_MAX_BLOB_LEN			0x800
#define TQ_PARAM_LEN			12	/* { u32 tag; u64 value } */

/**
 * struct tq_params - Parameter writer.
 * @buf:   Start of the parameter area.
 * @off:   Bytes written so far.
 * @count: Number of parameters written.
 */
struct tq_params {
	u8 *buf;
	size_t off;
	u32 count;
};

struct trusted_qseecom_priv {
	struct qcom_qseecom_keymaster64 *km;
	struct qcom_tzmem_pool *pool;
	void *buf;
	struct mutex lock;	/* serialises users of the shared buffer */
};

static struct trusted_qseecom_priv tq_priv;

static void tq_param(struct tq_params *p, u32 tag, u64 value)
{
	put_unaligned_le32(tag, p->buf + p->off);
	put_unaligned_le64(value, p->buf + p->off + 4);
	p->off += TQ_PARAM_LEN;
	p->count++;
}

static int tq_prepare(struct trusted_qseecom_priv *tq)
{
	struct qcom_tzmem_pool_config pool_config = {
		/* Allocation sizes are page aligned, pool bookkeeping is not. */
		.initial_size = TQ_BUF_LEN,
		.policy = QCOM_TZMEM_POLICY_STATIC,
		.max_size = TQ_BUF_LEN,
	};
	int ret;

	if (!tq->km) {
		tq->km = qcom_qseecom_keymaster64_get();
		if (IS_ERR(tq->km)) {
			ret = PTR_ERR(tq->km);
			tq->km = NULL;
			pr_warn("Keymaster is not available: %d\n", ret);
			return ret;
		}
	}

	if (!tq->pool) {
		tq->pool = qcom_tzmem_pool_new(&pool_config);
		if (IS_ERR(tq->pool)) {
			ret = PTR_ERR(tq->pool);
			tq->pool = NULL;
			pr_warn("cannot create TZ memory pool: %d\n", ret);
			return ret;
		}
	}

	if (!tq->buf) {
		tq->buf = qcom_tzmem_alloc(tq->pool, TQ_BUF_LEN, GFP_KERNEL);
		if (!tq->buf) {
			pr_warn("TZ memory allocation failed\n");
			return -ENOMEM;
		}
	}

	return 0;
}

/**
 * tq_generate_key() - Generate an AES key.
 * @tq:       Backend state, locked by the caller.
 * @purpose:  Keymaster purpose.
 * @key_size: Key size in bits.
 * @block_mode: Cipher mode of the key, which is a key attribute.
 * @blob:     Set to the keyblob inside the shared buffer.
 * @blob_len: Set to the keyblob length.
 *
 * Return: Zero on success, negative error code otherwise.
 */
static int tq_generate_key(struct trusted_qseecom_priv *tq, u32 purpose,
			   u32 key_size, u32 block_mode, u32 min_mac,
			   bool version_tags, const u8 **blob, size_t *blob_len)
{
	u8 *req = tq->buf;
	u8 *rsp = tq->buf + TQ_RSP_OFFSET;
	struct tq_params p = { .buf = req + 12 };
	u32 status, off, len;
	int ret;

	/*
	 * For symmetric keys the usage is a property of the key, so block
	 * mode and padding belong here rather than on the operation.
	 */
	if (purpose & BIT(TQ_PURPOSE_ENCRYPT))
		tq_param(&p, TQ_TAG_PURPOSE, TQ_PURPOSE_ENCRYPT);
	if (purpose & BIT(TQ_PURPOSE_DECRYPT))
		tq_param(&p, TQ_TAG_PURPOSE, TQ_PURPOSE_DECRYPT);
	tq_param(&p, TQ_TAG_ALGORITHM, TQ_ALGORITHM_AES);
	tq_param(&p, TQ_TAG_KEY_SIZE, key_size);
	tq_param(&p, TQ_TAG_BLOCK_MODE, block_mode);
	tq_param(&p, TQ_TAG_PADDING, TQ_PADDING_NONE);
	if (min_mac)
		tq_param(&p, TQ_TAG_MIN_MAC_LENGTH, min_mac);
	if (version_tags) {
		tq_param(&p, TQ_TAG_OS_VERSION, 0);
		tq_param(&p, TQ_TAG_OS_PATCHLEVEL, 0);
		tq_param(&p, TQ_TAG_VENDOR_PATCHLEVEL, 0);
		tq_param(&p, TQ_TAG_BOOT_PATCHLEVEL, 0);
	}
	tq_param(&p, TQ_TAG_ALL_USERS, 1);
	tq_param(&p, TQ_TAG_NO_AUTH_REQUIRED, 1);

	put_unaligned_le32(TQ_CMD_GENERATE_KEY, req);
	put_unaligned_le32(12, req + 4);
	put_unaligned_le32(p.count, req + 8);

	ret = qcom_qseecom_keymaster64_send(tq->km, req, 12 + p.off, rsp, TQ_RSP_LEN);
	if (ret)
		return ret;

	status = get_unaligned_le32(rsp);
	if (status) {
		pr_err("generate key failed: %d\n", (int)status);
		return -EIO;
	}

	off = get_unaligned_le32(rsp + 8);
	len = get_unaligned_le32(rsp + 12);
	if (!len || len > TQ_MAX_BLOB_LEN || off + len > TQ_RSP_LEN) {
		pr_err("bad keyblob: offset %u length %u\n", off, len);
		return -EINVAL;
	}

	*blob = rsp + off;
	*blob_len = len;

	return 0;
}

/*
 * How the IV is referenced from the NONCE parameter.  Absolute means the value
 * field holds an offset from the start of the request with the IV placed
 * directly after the keyblob; relative means it holds an offset from the start
 * of the parameter array with the IV placed after the records, which is how
 * this application serialises indirect data.
 */
enum tq_iv_ref {
	TQ_IV_REF_ABSOLUTE,
	TQ_IV_REF_RELATIVE,
};

/**
 * struct tq_mode - Cipher mode description.
 * @name:       Name for logs.
 * @block_mode: KM_BLOCK_MODE value.
 * @mac_bits:   MIN_MAC_LENGTH at generate, 0 when the mode has no tag.
 * @iv_len:     IV length this mode expects.
 * @tag_len:    Tag length, 0 when the mode is unauthenticated.
 * @version:    Sealed blob version, so unseal can tell the modes apart.
 */
struct tq_mode {
	const char *name;
	u32 block_mode;
	u32 mac_bits;
	size_t iv_len;
	size_t tag_len;
	u8 version;
};

static const struct tq_mode tq_mode = {
	.name = "GCM", .block_mode = TQ_BLOCK_MODE_GCM, .mac_bits = 128,
	.iv_len = 12, .tag_len = 16, .version = 2,
};

#define TQ_SEAL_IV_OFF		3

/**
 * tq_begin_operation() - Start a cipher operation.
 * @tq:       Backend state, locked by the caller.
 * @purpose:  Keymaster purpose.
 * @blob:     Keyblob.
 * @blob_len: Length of @blob.
 * @mode:     Cipher mode.
 * @iv:       Initialisation vector, or NULL to have one generated.
 * @handle:   Set to the operation handle.
 *
 * The application validates the operation's own block mode, padding and MAC
 * length against the key's attributes, so all three are restated here; the IV
 * is referenced by its offset from the parameter record array.
 *
 * Return: Zero on success, negative error code otherwise.
 */
static int tq_begin_operation(struct trusted_qseecom_priv *tq, u32 purpose,
			      const u8 *blob, size_t blob_len,
			      const struct tq_mode *mode, const u8 *iv,
			      u64 *handle)
{
	u8 *req = tq->buf;
	u8 *rsp = tq->buf + TQ_RSP_OFFSET;
	size_t params_off = 24 + blob_len;
	size_t count = 2 + (mode->mac_bits ? 1 : 0) + (iv ? 1 : 0);
	size_t params_len = count * TQ_PARAM_LEN;
	size_t iv_off = params_off + params_len;
	size_t total = iv_off + (iv ? mode->iv_len : 0);
	struct tq_params p = { .buf = req + params_off };
	u32 status;
	int ret;

	if (total > TQ_RSP_OFFSET)
		return -EINVAL;

	put_unaligned_le32(TQ_CMD_BEGIN_OPERATION, req);
	put_unaligned_le32(purpose, req + 4);
	put_unaligned_le32(24, req + 8);
	put_unaligned_le32(blob_len, req + 12);
	memcpy(req + 24, blob, blob_len);

	tq_param(&p, TQ_TAG_BLOCK_MODE, mode->block_mode);
	tq_param(&p, TQ_TAG_PADDING, TQ_PADDING_NONE);
	if (mode->mac_bits)
		tq_param(&p, TQ_TAG_MAC_LENGTH, mode->mac_bits);

	if (iv) {
		memcpy(req + iv_off, iv, mode->iv_len);
		tq_param(&p, TQ_TAG_NONCE,
			 ((u64)mode->iv_len << 32) | params_len);
	}

	put_unaligned_le32(params_off, req + 16);
	put_unaligned_le32(p.count, req + 20);

	pr_debug("%s begin: purpose %u, blob %zu bytes, iv %s\n", mode->name,
		 purpose, blob_len, iv ? "supplied" : "generated");

	ret = qcom_qseecom_keymaster64_send(tq->km, req, total, rsp, TQ_RSP_LEN);
	if (ret)
		return ret;

	status = get_unaligned_le32(rsp);
	pr_debug("%s begin(%u): status %d\n", mode->name, purpose, (int)status);
	if (status)
		return -EIO;

	*handle = get_unaligned_le64(rsp + 8);

	return 0;
}

/**
 * tq_update() - Feed data to an operation.
 * @tq:       Backend state, locked by the caller.
 * @handle:   Operation handle.
 * @in:       Input bytes.
 * @in_len:   Length of @in.
 * @out:      Set to the output inside the response buffer.
 * @out_len:  Set to the output length.
 *
 * Return: Zero on success, negative error code otherwise.
 */
static int tq_update(struct trusted_qseecom_priv *tq, u64 handle,
		     const u8 *in, size_t in_len, const u8 **out,
		     size_t *out_len)
{
	u8 *req = tq->buf;
	u8 *rsp = tq->buf + TQ_RSP_OFFSET;
	size_t hdr = 28;
	u32 status, total, olen;
	int ret;

	if (hdr + in_len > TQ_RSP_OFFSET)
		return -EINVAL;

	put_unaligned_le32(TQ_CMD_UPDATE, req);
	put_unaligned_le64(handle, req + 4);
	put_unaligned_le32(0, req + 12);
	put_unaligned_le32(0, req + 16);
	put_unaligned_le32(hdr, req + 20);
	put_unaligned_le32(in_len, req + 24);
	if (in_len)
		memcpy(req + hdr, in, in_len);

	ret = qcom_qseecom_keymaster64_send(tq->km, req, hdr + in_len, rsp, TQ_RSP_LEN);
	if (ret)
		return ret;

	status = get_unaligned_le32(rsp);
	total = get_unaligned_le32(rsp + 4);
	olen = get_unaligned_le32(rsp + 12);
	if (status) {
		pr_err("update failed: %d\n", (int)status);
		return -EIO;
	}
	if (total > TQ_RSP_LEN || olen > total) {
		pr_err("bad update reply: total %u out %u\n", total, olen);
		return -EINVAL;
	}

	pr_debug("update: total %u out %u\n", total, olen);

	/* The reply ends with its output, so the header size varies. */
	*out = rsp + (total - olen);
	*out_len = olen;

	return 0;
}

/**
 * tq_finish() - Complete an operation.
 * @tq:       Backend state, locked by the caller.
 * @handle:   Operation handle.
 * @sig:      Tag to verify, or NULL.
 * @sig_len:  Length of @sig.
 * @out:      Set to the output inside the response buffer.
 * @out_len:  Set to the output length.
 *
 * Return: Zero on success, negative error code otherwise.
 */
static int tq_finish(struct trusted_qseecom_priv *tq, u64 handle,
		     const u8 *in, size_t in_len, const u8 *sig,
		     size_t sig_len, const u8 **out, size_t *out_len)
{
	u8 *req = tq->buf;
	u8 *rsp = tq->buf + TQ_RSP_OFFSET;
	size_t hdr = 36;
	size_t off = hdr;
	u32 status, total, olen;
	int ret;

	if (hdr + in_len + sig_len > TQ_RSP_OFFSET)
		return -EINVAL;

	put_unaligned_le32(TQ_CMD_FINISH, req);
	put_unaligned_le64(handle, req + 4);
	put_unaligned_le32(0, req + 12);
	put_unaligned_le32(0, req + 16);

	if (in_len) {
		put_unaligned_le32(off, req + 20);
		put_unaligned_le32(in_len, req + 24);
		memcpy(req + off, in, in_len);
		off += in_len;
	} else {
		put_unaligned_le32(0, req + 20);
		put_unaligned_le32(0, req + 24);
	}

	if (sig_len) {
		put_unaligned_le32(off, req + 28);
		put_unaligned_le32(sig_len, req + 32);
		memcpy(req + off, sig, sig_len);
		off += sig_len;
	} else {
		put_unaligned_le32(0, req + 28);
		put_unaligned_le32(0, req + 32);
	}

	ret = qcom_qseecom_keymaster64_send(tq->km, req, off, rsp, TQ_RSP_LEN);
	if (ret)
		return ret;

	status = get_unaligned_le32(rsp);
	total = get_unaligned_le32(rsp + 4);
	olen = get_unaligned_le32(rsp + 12);
	if (status) {
		pr_err("finish failed: %d\n", (int)status);
		return -EIO;
	}
	if (total > TQ_RSP_LEN || olen > total) {
		pr_err("bad finish reply: total %u out %u\n", total, olen);
		return -EINVAL;
	}

	pr_debug("finish: total %u out %u\n", total, olen);

	*out = rsp + (total - olen);
	*out_len = olen;

	return 0;
}

/**
 * tq_upgrade_key() - Re-stamp a keyblob to the current OS version.
 * @tq:       Backend state, locked by the caller.
 * @blob:     Keyblob to upgrade.
 * @blob_len: Length of @blob.
 * @out:      Set to the upgraded keyblob inside the shared buffer.
 * @out_len:  Set to its length.
 *
 * Keyblobs carry the OS version and patch level in force when they were made
 * and are refused as "requires upgrade" when those do not match, so a fresh
 * keyblob has to be re-stamped before it can be used.
 *
 * Return: Zero on success, negative error code otherwise.
 */
static int tq_upgrade_key(struct trusted_qseecom_priv *tq, const u8 *blob,
			  size_t blob_len, const u8 **out, size_t *out_len)
{
	u8 *req = tq->buf;
	u8 *rsp = tq->buf + TQ_RSP_OFFSET;
	u32 status, off, len;
	int ret;

	if (20 + blob_len > TQ_RSP_OFFSET)
		return -EINVAL;

	put_unaligned_le32(TQ_CMD_UPGRADE_KEY, req);
	put_unaligned_le32(20, req + 4);
	put_unaligned_le32(blob_len, req + 8);
	memcpy(req + 20, blob, blob_len);

	ret = qcom_qseecom_keymaster64_send(tq->km, req, 20 + blob_len, rsp,
				    TQ_RSP_LEN);
	if (ret)
		return ret;

	status = get_unaligned_le32(rsp);
	if (status) {
		pr_err("upgrade key failed: %d\n", (int)status);
		return -EIO;
	}

	off = get_unaligned_le32(rsp + 8);
	len = get_unaligned_le32(rsp + 12);
	if (!len || len > TQ_MAX_BLOB_LEN || off + len > TQ_RSP_LEN) {
		pr_err("bad upgraded keyblob: offset %u length %u\n", off, len);
		return -EINVAL;
	}

	*out = rsp + off;
	*out_len = len;

	return 0;
}

/**
 * tq_open_key() - Create and upgrade a keyblob.
 * @tq:       Backend state, locked by the caller.
 * @bits:     AES key size in bits.
 * @mode:     Cipher mode the key is created for.
 * @blob:     Set to the keyblob inside the shared buffer.
 * @blob_len: Set to its length.
 *
 * Return: Zero on success, negative error code otherwise.
 */
static int tq_open_key(struct trusted_qseecom_priv *tq, u32 bits,
		       const struct tq_mode *mode, const u8 **blob,
		       size_t *blob_len)
{
	int ret;

	ret = tq_generate_key(tq, BIT(TQ_PURPOSE_ENCRYPT) |
				   BIT(TQ_PURPOSE_DECRYPT), bits,
			      mode->block_mode, mode->mac_bits, false, blob,
			      blob_len);
	if (ret)
		return ret;

	/* Keyblobs are refused as "requires upgrade" until re-stamped. */
	return tq_upgrade_key(tq, *blob, *blob_len, blob, blob_len);
}

static int trusted_qseecom_seal(struct trusted_key_payload *p, char *datablob)
{
	struct trusted_qseecom_priv *tq = &tq_priv;
	const struct tq_mode *mode = &tq_mode;
	const u8 *blob, *out;
	size_t blob_len, out_len, ct_len, total;
	u8 *dst = p->blob;
	u64 handle;
	int ret;

	if (!p->key_len || p->key_len > MAX_KEY_SIZE)
		return -EINVAL;

	mutex_lock(&tq->lock);

	ret = tq_prepare(tq);
	if (ret)
		goto out;

	ret = tq_open_key(tq, TQ_AES_KEY_BITS, mode, &blob, &blob_len);
	if (ret)
		goto out;

	total = TQ_SEAL_IV_OFF + mode->iv_len + blob_len + mode->tag_len +
		p->key_len;
	if (total > MAX_BLOB_SIZE) {
		pr_err("sealed blob needs %zu bytes, limit %d\n", total,
		       MAX_BLOB_SIZE);
		ret = -ENOSPC;
		goto out;
	}

	/* Copy the keyblob out before BEGIN overwrites the buffer. */
	dst[0] = mode->version;
	put_unaligned_le16(blob_len, dst + 1);
	memcpy(dst + TQ_SEAL_IV_OFF + mode->iv_len, blob, blob_len);

	ret = tq_begin_operation(tq, TQ_PURPOSE_ENCRYPT, blob, blob_len, mode,
				 NULL, &handle);
	if (ret)
		goto out;

	/* The application generates the IV and returns it. */
	memcpy(dst + TQ_SEAL_IV_OFF, tq->buf + TQ_RSP_OFFSET + 0x14,
	       mode->iv_len);

	ret = tq_update(tq, handle, p->key, p->key_len, &out, &out_len);
	if (ret || out_len != p->key_len) {
		pr_err("update gave %zu of %u bytes\n", out_len, p->key_len);
		ret = -EIO;
		goto out;
	}
	memcpy(dst + TQ_SEAL_IV_OFF + mode->iv_len + blob_len + mode->tag_len,
	       out, out_len);
	ct_len = out_len;

	ret = tq_finish(tq, handle, NULL, 0, NULL, 0, &out, &out_len);
	if (ret || out_len != mode->tag_len) {
		pr_err("finish gave %zu bytes, expected %zu\n", out_len,
		       mode->tag_len);
		ret = -EIO;
		goto out;
	}
	memcpy(dst + TQ_SEAL_IV_OFF + mode->iv_len + blob_len, out, out_len);

	p->blob_len = total;

	pr_debug("sealed %u byte payload into %u bytes\n", p->key_len,
		 p->blob_len);

out:
	mutex_unlock(&tq->lock);
	return ret;
}

static int trusted_qseecom_unseal(struct trusted_key_payload *p,
				  char *datablob)
{
	struct trusted_qseecom_priv *tq = &tq_priv;
	const struct tq_mode *mode = &tq_mode;
	const u8 *blob, *out, *ct, *tag;
	size_t blob_len, ct_len, out_len, pt_len, ct_off;
	u64 handle;
	int ret;

	if (p->blob_len < TQ_SEAL_IV_OFF + 1)
		return -EINVAL;

	if (p->blob[0] != mode->version)
		return -EINVAL;

	blob_len = get_unaligned_le16(p->blob + 1);
	ct_off = TQ_SEAL_IV_OFF + mode->iv_len + blob_len + mode->tag_len;
	if (ct_off > p->blob_len)
		return -EINVAL;

	ct_len = p->blob_len - ct_off;
	if (!ct_len || ct_len > MAX_KEY_SIZE)
		return -EINVAL;

	blob = p->blob + TQ_SEAL_IV_OFF + mode->iv_len;
	ct = p->blob + ct_off;
	tag = p->blob + ct_off - mode->tag_len;

	mutex_lock(&tq->lock);

	ret = tq_prepare(tq);
	if (ret)
		goto out;

	ret = tq_begin_operation(tq, TQ_PURPOSE_DECRYPT, blob, blob_len, mode,
				 p->blob + TQ_SEAL_IV_OFF, &handle);
	if (ret)
		goto out;

	/*
	 * An authenticated mode withholds the tail of the plaintext until the
	 * tag has been checked, so UPDATE may return only a prefix and the
	 * remainder arrives from FINISH once verification succeeds.
	 */
	ret = tq_update(tq, handle, ct, ct_len, &out, &out_len);
	if (ret)
		goto out;

	if (out_len > ct_len) {
		pr_err("update gave %zu of %zu bytes\n", out_len, ct_len);
		ret = -EIO;
		goto out;
	}
	memcpy(p->key, out, out_len);
	pt_len = out_len;

	ret = tq_finish(tq, handle, tag, mode->tag_len, NULL, 0, &out,
			&out_len);
	if (ret) {
		pr_err("authentication failed\n");
		memzero_explicit(p->key, sizeof(p->key));
		ret = -EBADMSG;
		goto out;
	}

	if (pt_len + out_len != ct_len) {
		pr_err("plaintext is %zu bytes, expected %zu\n", pt_len + out_len,
		       ct_len);
		ret = -EIO;
		goto out;
	}
	memcpy(p->key + pt_len, out, out_len);
	pt_len += out_len;

	p->key_len = pt_len;

	pr_debug("unsealed %u byte payload\n", p->key_len);

out:
	mutex_unlock(&tq->lock);
	return ret;
}

static int trusted_qseecom_init(void)
{
	struct trusted_qseecom_priv *tq = &tq_priv;
	int ret;

	mutex_init(&tq->lock);

	ret = register_key_type(&key_type_trusted);
	if (ret)
		return ret;

	pr_info("registered, sealing via the QSEECOM Keymaster transport\n");
	return 0;
}

static void trusted_qseecom_exit(void)
{
	struct trusted_qseecom_priv *tq = &tq_priv;

	unregister_key_type(&key_type_trusted);

	if (tq->buf) {
		qcom_tzmem_free(tq->buf);
		tq->buf = NULL;
	}

	if (tq->pool) {
		qcom_tzmem_pool_free(tq->pool);
		tq->pool = NULL;
	}

	mutex_destroy(&tq->lock);
}

struct trusted_key_ops trusted_key_qseecom_ops = {
	.migratable = 0,
	.init = trusted_qseecom_init,
	.seal = trusted_qseecom_seal,
	.unseal = trusted_qseecom_unseal,
	.exit = trusted_qseecom_exit,
};
