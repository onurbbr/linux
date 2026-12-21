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
	const struct km_codec *codec;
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

static int km_select_codec(struct trusted_qseecom_priv *tq);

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

	if (!tq->codec) {
		ret = km_select_codec(tq);
		if (ret)
			return ret;
	}

	return 0;
}

#define TQ_CMD_GET_VERSION		0x200

struct tq_mode;

/**
 * struct km_codec_ops - Wire protocol operations.
 * @generate:    Generate a key, returning its keyblob.
 * @upgrade:     Re-stamp a keyblob to the current version attributes.
 * @begin:       Start an operation, returning its handle and IV.
 * @update:      Feed data to an operation.
 * @finish:      Complete an operation.
 * @get_version: Report the API version the application implements.
 *
 * A codec owns everything that is specific to one application build: the
 * command numbering, the request layout, the reply layout and the tag
 * encodings.  The flow in this file - prepare, generate, upgrade, begin,
 * update, finish, seal, unseal - never formats a request itself.
 */
struct km_codec_ops {
	int (*generate)(struct trusted_qseecom_priv *tq, u32 purpose,
			u32 key_size, u32 block_mode, u32 min_mac,
			bool version_tags, const u8 **blob, size_t *blob_len);
	int (*upgrade)(struct trusted_qseecom_priv *tq, const u8 *blob,
		       size_t blob_len, const u8 **out, size_t *out_len);
	int (*begin)(struct trusted_qseecom_priv *tq, u32 purpose,
		     const u8 *blob, size_t blob_len,
		     const struct tq_mode *mode, const u8 *iv, u64 *handle,
		     const u8 **out_iv, size_t *out_iv_len);
	int (*update)(struct trusted_qseecom_priv *tq, u64 handle,
		      const u8 *in, size_t in_len, const u8 **out,
		      size_t *out_len);
	int (*finish)(struct trusted_qseecom_priv *tq, u64 handle,
		      const u8 *in, size_t in_len, const u8 *sig,
		      size_t sig_len, const u8 **out, size_t *out_len);
	int (*get_version)(struct trusted_qseecom_priv *tq, u32 *api_major,
			   u32 *api_minor);
};

/**
 * struct km_codec - One application dialect.
 * @name:      Short name, for diagnostics.
 * @api_major: API major version this codec implements.
 * @ops:       Wire protocol operations.
 */
struct km_codec {
	const char *name;
	u32 api_major;
	const struct km_codec_ops *ops;
};

/**
 * km40_generate() - Generate an AES key.
 * @tq:       Backend state, locked by the caller.
 * @purpose:  Keymaster purpose.
 * @key_size: Key size in bits.
 * @block_mode: Cipher mode of the key, which is a key attribute.
 * @blob:     Set to the keyblob inside the shared buffer.
 * @blob_len: Set to the keyblob length.
 *
 * Return: Zero on success, negative error code otherwise.
 */
static int km40_generate(struct trusted_qseecom_priv *tq, u32 purpose,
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
 * km40_begin() - Start a cipher operation.
 * @tq:       Backend state, locked by the caller.
 * @purpose:  Keymaster purpose.
 * @blob:     Keyblob.
 * @blob_len: Length of @blob.
 * @mode:     Cipher mode.
 * @iv:       Initialisation vector, or NULL to have one generated.
 * @handle:   Set to the operation handle.
 * @out_iv:   Set to the IV to use, which is @iv or one the application made.
 * @out_iv_len: Length of @out_iv.
 *
 * The application validates the operation's own block mode, padding and MAC
 * length against the key's attributes, so all three are restated here; the IV
 * is referenced by its offset from the parameter record array.
 *
 * Return: Zero on success, negative error code otherwise.
 */
static int km40_begin(struct trusted_qseecom_priv *tq, u32 purpose,
			      const u8 *blob, size_t blob_len,
			      const struct tq_mode *mode, const u8 *iv,
			      u64 *handle, const u8 **out_iv, size_t *out_iv_len)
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
	*out_iv = rsp + 0x14;
	*out_iv_len = mode->iv_len;

	return 0;
}

/**
 * km40_update() - Feed data to an operation.
 * @tq:       Backend state, locked by the caller.
 * @handle:   Operation handle.
 * @in:       Input bytes.
 * @in_len:   Length of @in.
 * @out:      Set to the output inside the response buffer.
 * @out_len:  Set to the output length.
 *
 * Return: Zero on success, negative error code otherwise.
 */
static int km40_update(struct trusted_qseecom_priv *tq, u64 handle,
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
 * km40_finish() - Complete an operation.
 * @tq:       Backend state, locked by the caller.
 * @handle:   Operation handle.
 * @sig:      Tag to verify, or NULL.
 * @sig_len:  Length of @sig.
 * @out:      Set to the output inside the response buffer.
 * @out_len:  Set to the output length.
 *
 * Return: Zero on success, negative error code otherwise.
 */
static int km40_finish(struct trusted_qseecom_priv *tq, u64 handle,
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
 * km40_upgrade() - Re-stamp a keyblob to the current OS version.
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
static int km40_upgrade(struct trusted_qseecom_priv *tq, const u8 *blob,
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
 * km40_get_version() - Report the API version implemented by the application.
 * @tq:       Backend state, locked by the caller.
 * @api_major: Set to the API major version.
 * @api_minor: Set to the API minor version.
 *
 * GET_VERSION is a bare command and keeps the legacy numbering on every
 * application seen so far, so the request itself is dialect-independent.  The
 * reply is not: up to 4.0 the application answers
 * {u32 status; u32 total; u32 data_offset; u32 data_len} with the version block
 * at data_offset, while 4.1 answers {u32 status; u32 api_major; u32 api_minor;
 * u32 ta_major; u32 ta_minor} with the block straight after the status word.
 * Since this probe runs before a codec can be chosen, both shapes are tried
 * here and the self-describing 4.0 one is preferred.
 *
 * Return: Zero on success, negative error code otherwise.
 */
static int km40_get_version(struct trusted_qseecom_priv *tq, u32 *api_major,
			    u32 *api_minor)
{
	u8 *req = tq->buf;
	u8 *rsp = tq->buf + TQ_RSP_OFFSET;
	u32 status, off, len;
	int ret;

	put_unaligned_le32(TQ_CMD_GET_VERSION, req);

	ret = qcom_qseecom_keymaster64_send(tq->km, req, 4, rsp, TQ_RSP_LEN);
	if (ret)
		return ret;

	status = get_unaligned_le32(rsp);
	if (status) {
		pr_err("get version failed: %d\n", (int)status);
		return -EIO;
	}

	off = get_unaligned_le32(rsp + 8);
	len = get_unaligned_le32(rsp + 12);
	if (len >= 8 && off <= TQ_RSP_LEN - 8 && off + len <= TQ_RSP_LEN) {
		*api_major = get_unaligned_le32(rsp + off);
		*api_minor = get_unaligned_le32(rsp + off + 4);
		return 0;
	}

	*api_major = get_unaligned_le32(rsp + 4);
	*api_minor = get_unaligned_le32(rsp + 8);

	if (*api_major > 8) {
		pr_err("unrecognised version reply: %#x %#x %#x %#x %#x\n",
		       status, get_unaligned_le32(rsp + 4),
		       get_unaligned_le32(rsp + 8),
		       get_unaligned_le32(rsp + 12),
		       get_unaligned_le32(rsp + 16));
		return -EINVAL;
	}

	return 0;
}

static const struct km_codec_ops km40_ops = {
	.generate = km40_generate,
	.upgrade = km40_upgrade,
	.begin = km40_begin,
	.update = km40_update,
	.finish = km40_finish,
	.get_version = km40_get_version,
};

static const struct km_codec km_codec_v4_0 = {
	.name = "km4",
	.api_major = 4,
	.ops = &km40_ops,
};

/*
 * SM6225: Keymaster 4.1.
 *
 * The same QSEE Keymaster application one API version later: the command
 * numbers moved into the 0x21xx range and payloads became CBOR maps, so the
 * builders above cannot be reused even though the semantics are identical.
 *
 * The encoding below is the one the vendor HAL produces with QCBOR
 * (KeymasterSerialize::serializeClientBegin and friends), so it is ordinary
 * CBOR and only this small subset is needed.  Map keys are integers: small
 * values are protocol fields, large ones are the full typed keymaster tag
 * with its type nibble, such as 0x900003e9 for NONCE.
 *
 *	0x16  number of parameter pairs that follow
 *	0x17  byte string: the keyblob, or the one being re-stamped
 *	0x22  operation handle
 *	0x23  input data
 *	0x24  output data
 *	0x26  signature
 *
 * A request is { u32 cmd; cbor } and a reply { u32 status; u32 len; payload },
 * the command word having been consumed by the application's entry point.  A
 * non-parameter value is encoded according to its tag's type nibble, which is
 * the same rule the HAL's addParams() follows: integers, true for booleans and
 * a byte string for BIGNUM and BYTES.
 */

/* Commands. */
#define TQ41_CMD_GENERATE_KEY		0x2108
#define TQ41_CMD_BEGIN_OPERATION	0x210f
#define TQ41_CMD_UPDATE			0x2111
#define TQ41_CMD_CONFIGURE		0x2116
#define TQ41_CMD_FINISH			0x2112
#define TQ41_CMD_UPGRADE_KEY		0x2114

/* Protocol fields. */
#define TQ41_FIELD_PARAMS		0x16
#define TQ41_FIELD_KEYBLOB		0x17
#define TQ41_FIELD_HANDLE		0x22
#define TQ41_FIELD_IN			0x23
#define TQ41_FIELD_OUT			0x24
#define TQ41_FIELD_SIG			0x26

#define TQ41_SIMPLE_TRUE		0xf5

/* Platform version attributes, see km41_set_versions(). */
#define TQ41_OS_VERSION			30
#define TQ41_PATCHLEVEL			202111
#define TQ41_MAX_DEPTH			4

/**
 * struct tq41_frame - An open map awaiting its count.
 * @pos:   Offset of the header, which is written when the map is closed.
 * @items: Number of items written into it, two per pair.
 */
struct tq41_frame {
	size_t pos;
	u32 items;
};

/**
 * struct tq41_w - CBOR writer over the request buffer.
 * @buf:   Destination.
 * @cap:   Capacity in bytes.
 * @len:   Bytes written.
 * @err:   Set when the buffer is too small; further writes are ignored.
 * @depth: Number of open maps.
 * @frame: One entry per open map.
 */
struct tq41_w {
	u8 *buf;
	size_t cap;
	size_t len;
	bool err;
	unsigned int depth;
	struct tq41_frame frame[TQ41_MAX_DEPTH];
};

static void tq41_w_init(struct tq41_w *w, u8 *buf, size_t cap)
{
	memset(w, 0, sizeof(*w));
	w->buf = buf;
	w->cap = cap;
}

static void tq41_w_put(struct tq41_w *w, const void *src, size_t n)
{
	if (w->err)
		return;
	if (n > w->cap - w->len) {
		w->err = true;
		return;
	}
	memcpy(w->buf + w->len, src, n);
	w->len += n;
}

/* Emit one item header carrying @value, with @major in the top three bits. */
static void tq41_w_head(struct tq41_w *w, u8 major, u64 value)
{
	u8 b[9];
	size_t i;

	if (value < 0x18) {
		b[0] = major << 5 | (u8)value;
		tq41_w_put(w, b, 1);
		return;
	}

	/* The application's reader accepts any length form; this one never
	 * has to move bytes around, so the count can be written last.
	 */
	b[0] = major << 5 | 0x1b;
	for (i = 0; i < 8; i++)
		b[1 + i] = (u8)(value >> (56 - 8 * i));
	tq41_w_put(w, b, sizeof(b));
}

static void tq41_w_uint(struct tq41_w *w, u64 value)
{
	tq41_w_head(w, 0, value);
}

/* Negative values follow RFC 8949: major 1 with the argument -1 - value. */
static void tq41_w_int(struct tq41_w *w, s64 value)
{
	if (value < 0)
		tq41_w_head(w, 1, (u64)(-1 - value));
	else
		tq41_w_head(w, 0, (u64)value);
}

static void tq41_w_bstr(struct tq41_w *w, const void *data, size_t len)
{
	tq41_w_head(w, 2, len);
	tq41_w_put(w, data, len);
}

static void tq41_w_simple_true(struct tq41_w *w)
{
	u8 b = TQ41_SIMPLE_TRUE;

	tq41_w_put(w, &b, 1);
}

static void tq41_w_map_begin(struct tq41_w *w)
{
	if (w->depth == TQ41_MAX_DEPTH) {
		w->err = true;
		return;
	}

	w->frame[w->depth].pos = w->len;
	w->frame[w->depth].items = 0;
	w->depth++;
	tq41_w_head(w, 5, (u64)-1);	/* patched by tq41_w_map_end() */
}

static void tq41_w_map_end(struct tq41_w *w)
{
	size_t pos;
	u64 pairs;
	size_t i;

	if (w->err || !w->depth) {
		w->err = true;
		return;
	}

	w->depth--;
	pos = w->frame[w->depth].pos;
	pairs = w->frame[w->depth].items / 2;

	w->buf[pos] = 5 << 5 | 0x1b;
	for (i = 0; i < 8; i++)
		w->buf[pos + 1 + i] = (u8)(pairs >> (56 - 8 * i));
}

/* Account for one item written into the innermost map. */
static void tq41_w_count(struct tq41_w *w)
{
	if (w->depth)
		w->frame[w->depth - 1].items++;
}

/*
 * Map keys are keymaster tags, and the client hands them to QCBOR as a signed
 * 32-bit integer.  A tag with bit 31 set is therefore a *negative* CBOR
 * integer on the wire, which is what the application compares against after
 * sign-extending it: NONCE 0x900003e9 travels as -0x6ffffc17.  Encoding it as
 * a positive integer still parses, but no tag matches it, so the parameter is
 * silently ignored.
 */
static void tq41_w_key(struct tq41_w *w, u64 key)
{
	tq41_w_int(w, (s64)(s32)key);
	tq41_w_count(w);
}

static void tq41_w_map_key_uint(struct tq41_w *w, u64 key, u64 value)
{
	tq41_w_key(w, key);
	tq41_w_uint(w, value);
	tq41_w_count(w);
}

static void tq41_w_map_key_bstr(struct tq41_w *w, u64 key, const void *data,
				size_t len)
{
	tq41_w_key(w, key);
	tq41_w_bstr(w, data, len);
	tq41_w_count(w);
}

static void tq41_w_map_key_true(struct tq41_w *w, u64 key)
{
	tq41_w_key(w, key);
	tq41_w_simple_true(w);
	tq41_w_count(w);
}

/**
 * struct tq41_r - CBOR reader over a reply.
 * @buf: Start of the payload, which follows the two-word reply header.
 * @len: Payload length.
 * @off: Read position.
 * @err: Set once the payload is malformed or truncated.
 */
struct tq41_r {
	const u8 *buf;
	size_t len;
	size_t off;
	bool err;
};

static void tq41_r_init(struct tq41_r *r, const void *buf, size_t len)
{
	r->buf = buf;
	r->len = len;
	r->off = 0;
	r->err = false;
}

static int tq41_r_take(struct tq41_r *r, size_t n, const u8 **p)
{
	if (r->err)
		return -EINVAL;
	if (n > r->len - r->off) {
		r->err = true;
		return -EINVAL;
	}
	*p = r->buf + r->off;
	r->off += n;
	return 0;
}

/* Read one item header: major type in @major, the argument in @value. */
static int tq41_r_head(struct tq41_r *r, u8 *major, u64 *value)
{
	const u8 *p;
	size_t n, i;
	u8 ai;
	u64 v = 0;
	int ret;

	ret = tq41_r_take(r, 1, &p);
	if (ret)
		return ret;

	*major = p[0] >> 5;
	ai = p[0] & 0x1f;

	if (ai < 0x18) {
		*value = ai;
		return 0;
	}

	switch (ai) {
	case 0x18:
		n = 1;
		break;
	case 0x19:
		n = 2;
		break;
	case 0x1a:
		n = 4;
		break;
	case 0x1b:
		n = 8;
		break;
	default:
		r->err = true;
		return -EINVAL;
	}

	ret = tq41_r_take(r, n, &p);
	if (ret)
		return ret;
	for (i = 0; i < n; i++)
		v = v << 8 | p[i];
	*value = v;
	return 0;
}

static int tq41_r_map_begin(struct tq41_r *r, u64 *pairs)
{
	u8 major;
	int ret;

	ret = tq41_r_head(r, &major, pairs);
	if (ret)
		return ret;
	if (major != 5) {
		r->err = true;
		return -EINVAL;
	}
	return 0;
}

/* Read an item that must be an integer, either major type. */
static int tq41_r_int(struct tq41_r *r, s64 *value)
{
	u8 major;
	u64 v;
	int ret;

	ret = tq41_r_head(r, &major, &v);
	if (ret)
		return ret;
	switch (major) {
	case 0:
		*value = (s64)v;
		return 0;
	case 1:
		*value = -1 - (s64)v;
		return 0;
	default:
		r->err = true;
		return -EINVAL;
	}
}

static int tq41_r_uint(struct tq41_r *r, u64 *value)
{
	u8 major;
	int ret;

	ret = tq41_r_head(r, &major, value);
	if (ret)
		return ret;
	if (major != 0) {
		r->err = true;
		return -EINVAL;
	}
	return 0;
}

static int tq41_r_bstr(struct tq41_r *r, const u8 **data, size_t *len)
{
	const u8 *p;
	u64 n;
	u8 major;
	int ret;

	ret = tq41_r_head(r, &major, &n);
	if (ret)
		return ret;
	if (major != 2 || n > r->len - r->off) {
		r->err = true;
		return -EINVAL;
	}
	ret = tq41_r_take(r, n, &p);
	if (ret)
		return ret;
	*data = p;
	*len = n;
	return 0;
}

/* Consume an item whose value is of no interest. */
static int tq41_r_skip(struct tq41_r *r)
{
	const u8 *p;
	u64 n;
	u8 major;
	int ret;

	ret = tq41_r_head(r, &major, &n);
	if (ret)
		return ret;

	switch (major) {
	case 0:
	case 1:
	case 7:
		return 0;
	case 2:
	case 3:
		return tq41_r_take(r, n, &p);
	default:
		r->err = true;
		return -EINVAL;
	}
}

/**
 * struct tq41_reply - What a reply can carry.
 * @handle:     Operation handle.
 * @have_handle: Whether the application returned one.
 * @data:       Output bytes, pointing into the reply buffer.
 * @data_len:   Length of @data.
 * @have_data:  Whether output bytes were returned.
 * @nonce:      Generated IV, pointing into the reply buffer.
 * @nonce_len:  Length of @nonce.
 * @have_nonce: Whether the application generated an IV.
 */
struct tq41_reply {
	u64 handle;
	bool have_handle;
	const u8 *data;
	size_t data_len;
	bool have_data;
	const u8 *nonce;
	size_t nonce_len;
	bool have_nonce;
};

/**
 * km41_send() - Send a request whose payload is already in the buffer.
 * @tq:      Backend state, locked by the caller.
 * @cmd:     Command number, written ahead of the payload.
 * @req_len: Payload length including the command word.
 * @r:       Set to a reader over the reply payload.
 *
 * The application reports command failures in the status word and the payload
 * length next to it, so nothing is parsed until both have been validated.
 *
 * Return: Zero on success, negative error code otherwise.
 */
static int km41_send(struct trusted_qseecom_priv *tq, u32 cmd, size_t req_len,
		     struct tq41_r *r)
{
	u8 *req = tq->buf;
	u8 *rsp = tq->buf + TQ_RSP_OFFSET;
	u32 status, len;
	int ret;

	if (req_len > TQ_RSP_OFFSET)
		return -EINVAL;

	put_unaligned_le32(cmd, req);

	ret = qcom_qseecom_keymaster64_send(tq->km, req, req_len, rsp, TQ_RSP_LEN);
	if (ret)
		return ret;

	status = get_unaligned_le32(rsp);
	if (status) {
		pr_err("%#x failed: %d\n", cmd, (int)status);
		return -EIO;
	}

	len = get_unaligned_le32(rsp + 4);
	if (len > TQ_RSP_LEN - 8) {
		pr_err("%#x: reply length %u\n", cmd, len);
		return -EINVAL;
	}

	tq41_r_init(r, rsp + 8, len);
	return 0;
}

/**
 * km41_parse_reply() - Collect the fields of interest from a reply map.
 * @r:        Reader positioned at the map.
 * @rep:      Where to store what was found.
 *
 * Parameters are pairs of the map like everything else, so the map is walked
 * by its own pair count rather than by the parameter count; that keeps the
 * order the application chose irrelevant.
 *
 * Return: Zero on success, negative error code otherwise.
 */
static int km41_parse_reply(struct tq41_r *r, struct tq41_reply *rep)
{
	u64 pairs, value, i;
	const u8 *p;
	s64 raw;
	u32 key;
	size_t n;
	int ret;

	memset(rep, 0, sizeof(*rep));

	ret = tq41_r_map_begin(r, &pairs);
	if (ret)
		return ret;

	for (i = 0; i < pairs; i++) {
		ret = tq41_r_int(r, &raw);
		if (ret)
			return ret;

		/*
		 * The application writes reply keys as positive integers even
		 * when the client writes the same tag negative, so compare on
		 * the low 32 bits and both shapes match.
		 */
		key = (u32)raw;

		switch (key) {
		case TQ41_FIELD_HANDLE:
			ret = tq41_r_uint(r, &value);
			if (ret)
				return ret;
			rep->handle = value;
			rep->have_handle = true;
			break;
		case TQ41_FIELD_OUT:
			ret = tq41_r_bstr(r, &p, &n);
			if (ret)
				return ret;
			rep->data = p;
			rep->data_len = n;
			rep->have_data = true;
			break;
		case TQ_TAG_NONCE:
			ret = tq41_r_bstr(r, &p, &n);
			if (ret)
				return ret;
			rep->nonce = p;
			rep->nonce_len = n;
			rep->have_nonce = true;
			break;
		default:
			ret = tq41_r_skip(r);
			if (ret)
				return ret;
			break;
		}
	}

	return 0;
}

/**
 * km41_set_versions() - Tell the application which platform it runs on.
 * @tq: Backend state, locked by the caller.
 *
 * The dispatcher refuses every key command whose table entry carries the
 * "needs boot state" flag, with -64, until this has happened.  CONFIGURE is
 * what clears it: its deserialiser (0x27470) looks for the three version
 * attributes and, only when all three are present, marks the boot state as
 * known.  Nothing validates the values themselves, they are stored and later
 * stamped into keyblobs, so they only concern patch-level downgrade
 * protection; ideally they would come from the bootloader rather than from
 * here.
 *
 * Unlike SET_BOOT_STATE, which refuses to run a second time, this is
 * idempotent: the application parses the attributes and marks the boot state
 * known, with no "already configured" path of its own.  It is therefore sent
 * before every command rather than remembered, which also guarantees that no
 * operation can be reached on a freshly booted system without it - an unseal
 * after a reboot starts at BEGIN, so a generate-only call site would leave the
 * gate shut.
 *
 * Return: Zero on success, negative error code otherwise.
 */
static int km41_set_versions(struct trusted_qseecom_priv *tq)
{
	struct tq41_w w;
	struct tq41_r r;
	size_t len;

	tq41_w_init(&w, tq->buf + 4, TQ_RSP_OFFSET - 4);
	tq41_w_map_begin(&w);
	tq41_w_map_key_uint(&w, TQ41_FIELD_PARAMS, 3);
	tq41_w_map_key_uint(&w, TQ_TAG_OS_VERSION, TQ41_OS_VERSION);
	tq41_w_map_key_uint(&w, TQ_TAG_OS_PATCHLEVEL, TQ41_PATCHLEVEL);
	tq41_w_map_key_uint(&w, TQ_TAG_VENDOR_PATCHLEVEL, TQ41_PATCHLEVEL);
	tq41_w_map_end(&w);
	if (w.err) {
		pr_err("%s: request does not fit\n", __func__);
		return -EINVAL;
	}

	len = w.len;
	return km41_send(tq, TQ41_CMD_CONFIGURE, 4 + len, &r);
}

/* Number of parameters km41_generate() emits. */
static u32 km41_generate_count(u32 purpose, u32 min_mac, bool version_tags)
{
	u32 n = 3;		/* algorithm, key size, block mode */

	n += 1;			/* padding */
	n += 2;			/* all users, no authentication required */
	n += !!(purpose & BIT(TQ_PURPOSE_ENCRYPT));
	n += !!(purpose & BIT(TQ_PURPOSE_DECRYPT));
	if (min_mac)
		n++;
	if (version_tags)
		n += 4;

	return n;
}

static int km41_generate(struct trusted_qseecom_priv *tq, u32 purpose,
			 u32 key_size, u32 block_mode, u32 min_mac,
			 bool version_tags, const u8 **blob, size_t *blob_len)
{
	struct tq41_w w;
	struct tq41_r r;
	u32 count = km41_generate_count(purpose, min_mac, version_tags);
	size_t len;
	int ret;

	ret = km41_set_versions(tq);
	if (ret)
		return ret;

	tq41_w_init(&w, tq->buf + 4, TQ_RSP_OFFSET - 4);
	tq41_w_map_begin(&w);
	tq41_w_map_key_uint(&w, TQ41_FIELD_PARAMS, count);

	if (purpose & BIT(TQ_PURPOSE_ENCRYPT))
		tq41_w_map_key_uint(&w, TQ_TAG_PURPOSE, TQ_PURPOSE_ENCRYPT);
	if (purpose & BIT(TQ_PURPOSE_DECRYPT))
		tq41_w_map_key_uint(&w, TQ_TAG_PURPOSE, TQ_PURPOSE_DECRYPT);

	tq41_w_map_key_uint(&w, TQ_TAG_ALGORITHM, TQ_ALGORITHM_AES);
	tq41_w_map_key_uint(&w, TQ_TAG_KEY_SIZE, key_size);
	tq41_w_map_key_uint(&w, TQ_TAG_BLOCK_MODE, block_mode);
	tq41_w_map_key_uint(&w, TQ_TAG_PADDING, TQ_PADDING_NONE);
	if (min_mac)
		tq41_w_map_key_uint(&w, TQ_TAG_MIN_MAC_LENGTH, min_mac);
	if (version_tags) {
		tq41_w_map_key_uint(&w, TQ_TAG_OS_VERSION, 0);
		tq41_w_map_key_uint(&w, TQ_TAG_OS_PATCHLEVEL, 0);
		tq41_w_map_key_uint(&w, TQ_TAG_VENDOR_PATCHLEVEL, 0);
		tq41_w_map_key_uint(&w, TQ_TAG_BOOT_PATCHLEVEL, 0);
	}
	tq41_w_map_key_true(&w, TQ_TAG_ALL_USERS);
	tq41_w_map_key_true(&w, TQ_TAG_NO_AUTH_REQUIRED);
	tq41_w_map_end(&w);

	if (w.err) {
		pr_err("%s: request does not fit\n", __func__);
		return -EINVAL;
	}

	len = w.len;
	ret = km41_send(tq, TQ41_CMD_GENERATE_KEY, 4 + len, &r);
	if (ret)
		return ret;

	/*
	 * The reply payload is the keyblob itself, not a map: it is opaque to
	 * everybody but the application, which is why it can be stored as-is.
	 */
	if (!r.len || r.len > TQ_MAX_BLOB_LEN) {
		pr_err("generated keyblob is %zu bytes\n", r.len);
		return -EINVAL;
	}

	*blob = r.buf;
	*blob_len = r.len;

	return 0;
}

static int km41_upgrade(struct trusted_qseecom_priv *tq, const u8 *blob,
			size_t blob_len, const u8 **out, size_t *out_len)
{
	struct tq41_w w;
	struct tq41_r r;
	size_t len;
	int ret;

	ret = km41_set_versions(tq);
	if (ret)
		return ret;

	if (blob_len > TQ_MAX_BLOB_LEN)
		return -EINVAL;

	tq41_w_init(&w, tq->buf + 4, TQ_RSP_OFFSET - 4);
	tq41_w_map_begin(&w);
	tq41_w_map_key_uint(&w, TQ41_FIELD_PARAMS, 0);
	tq41_w_map_key_bstr(&w, TQ41_FIELD_KEYBLOB, blob, blob_len);
	tq41_w_map_end(&w);
	if (w.err) {
		pr_err("%s: request does not fit\n", __func__);
		return -EINVAL;
	}

	len = w.len;
	ret = km41_send(tq, TQ41_CMD_UPGRADE_KEY, 4 + len, &r);
	if (ret)
		return ret;

	if (!r.len) {
		/* Nothing to re-stamp: the application returns no payload
		 * rather than echoing the keyblob back.
		 */
		pr_debug("upgrade: nothing to change\n");
		*out = blob;
		*out_len = blob_len;
		return 0;
	}

	if (r.len > TQ_MAX_BLOB_LEN) {
		pr_err("upgraded keyblob is %zu bytes, limit %d\n", r.len,
		       TQ_MAX_BLOB_LEN);
		return -EINVAL;
	}

	*out = r.buf;
	*out_len = r.len;

	return 0;
}

static int km41_begin(struct trusted_qseecom_priv *tq, u32 purpose,
		      const u8 *blob, size_t blob_len,
		      const struct tq_mode *mode, const u8 *iv, u64 *handle,
		      const u8 **out_iv, size_t *out_iv_len)
{
	struct tq41_w w;
	struct tq41_r r;
	struct tq41_reply rep;
	u32 count = 3;		/* block mode, padding, purpose */
	size_t len;
	int ret;

	ret = km41_set_versions(tq);
	if (ret)
		return ret;

	if (blob_len > TQ_MAX_BLOB_LEN)
		return -EINVAL;

	if (mode->mac_bits)
		count++;
	if (iv)
		count++;

	tq41_w_init(&w, tq->buf + 4, TQ_RSP_OFFSET - 4);
	tq41_w_map_begin(&w);
	tq41_w_map_key_uint(&w, TQ41_FIELD_PARAMS, count);

	/* The key's own attributes are checked against these, so all of the
	 * operation's parameters are restated rather than assumed.
	 */
	tq41_w_map_key_uint(&w, TQ_TAG_BLOCK_MODE, mode->block_mode);
	tq41_w_map_key_uint(&w, TQ_TAG_PADDING, TQ_PADDING_NONE);
	if (mode->mac_bits)
		tq41_w_map_key_uint(&w, TQ_TAG_MAC_LENGTH, mode->mac_bits);
	tq41_w_map_key_uint(&w, TQ_TAG_PURPOSE, purpose);
	if (iv)
		tq41_w_map_key_bstr(&w, TQ_TAG_NONCE, iv, mode->iv_len);
	tq41_w_map_key_bstr(&w, TQ41_FIELD_KEYBLOB, blob, blob_len);
	tq41_w_map_end(&w);

	if (w.err) {
		pr_err("%s: request does not fit\n", __func__);
		return -EINVAL;
	}

	len = w.len;
	ret = km41_send(tq, TQ41_CMD_BEGIN_OPERATION, 4 + len, &r);
	if (ret)
		return ret;

	ret = km41_parse_reply(&r, &rep);
	if (ret)
		return ret;

	if (!rep.have_handle) {
		pr_err("%s begin: no handle in reply\n", mode->name);
		return -EIO;
	}

	*handle = rep.handle;

	if (iv) {
		*out_iv = iv;
		*out_iv_len = mode->iv_len;
	} else {
		if (!rep.have_nonce || rep.nonce_len != mode->iv_len) {
			pr_err("%s begin: no %zu byte nonce in reply\n",
			       mode->name, mode->iv_len);
			return -EIO;
		}
		*out_iv = rep.nonce;
		*out_iv_len = rep.nonce_len;
	}

	return 0;
}

static int km41_update(struct trusted_qseecom_priv *tq, u64 handle,
		       const u8 *in, size_t in_len, const u8 **out,
		       size_t *out_len)
{
	struct tq41_w w;
	struct tq41_r r;
	struct tq41_reply rep;
	size_t len;
	int ret;

	ret = km41_set_versions(tq);
	if (ret)
		return ret;

	tq41_w_init(&w, tq->buf + 4, TQ_RSP_OFFSET - 4);
	tq41_w_map_begin(&w);
	tq41_w_map_key_uint(&w, TQ41_FIELD_HANDLE, handle);
	if (in && in_len)
		tq41_w_map_key_bstr(&w, TQ41_FIELD_IN, in, in_len);
	tq41_w_map_end(&w);
	if (w.err) {
		pr_err("%s: request does not fit\n", __func__);
		return -EINVAL;
	}

	len = w.len;
	ret = km41_send(tq, TQ41_CMD_UPDATE, 4 + len, &r);
	if (ret)
		return ret;

	ret = km41_parse_reply(&r, &rep);
	if (ret)
		return ret;

	if (!rep.have_data) {
		pr_err("update: no output in reply\n");
		return -EIO;
	}

	*out = rep.data;
	*out_len = rep.data_len;

	return 0;
}

static int km41_finish(struct trusted_qseecom_priv *tq, u64 handle,
		       const u8 *in, size_t in_len, const u8 *sig,
		       size_t sig_len, const u8 **out, size_t *out_len)
{
	struct tq41_w w;
	struct tq41_r r;
	struct tq41_reply rep;
	size_t len;
	int ret;

	ret = km41_set_versions(tq);
	if (ret)
		return ret;

	tq41_w_init(&w, tq->buf + 4, TQ_RSP_OFFSET - 4);
	tq41_w_map_begin(&w);
	tq41_w_map_key_uint(&w, TQ41_FIELD_HANDLE, handle);
	if (in && in_len)
		tq41_w_map_key_bstr(&w, TQ41_FIELD_IN, in, in_len);
	if (sig && sig_len)
		tq41_w_map_key_bstr(&w, TQ41_FIELD_SIG, sig, sig_len);
	tq41_w_map_end(&w);
	if (w.err) {
		pr_err("%s: request does not fit\n", __func__);
		return -EINVAL;
	}

	len = w.len;
	ret = km41_send(tq, TQ41_CMD_FINISH, 4 + len, &r);
	if (ret)
		return ret;

	ret = km41_parse_reply(&r, &rep);
	if (ret)
		return ret;

	if (!rep.have_data) {
		/* A FINISH that produced nothing is odd but not an error for a
		 * decryption whose plaintext was already returned by UPDATE.
		 */
		*out = r.buf + r.len;
		*out_len = 0;
		return 0;
	}

	*out = rep.data;
	*out_len = rep.data_len;

	return 0;
}

static const struct km_codec_ops km41_ops = {
	.generate = km41_generate,
	.upgrade = km41_upgrade,
	.begin = km41_begin,
	.update = km41_update,
	.finish = km41_finish,
	.get_version = km40_get_version,
};

static const struct km_codec km_codec_v4_1 = {
	.name = "km41",
	.api_major = 4,
	.ops = &km41_ops,
};

/**
 * km_select_codec() - Pick the dialect the application speaks.
 * @tq: Backend state, locked by the caller, with @tq->buf allocated.
 *
 * The Keymaster API has grown by adding commands rather than by changing them,
 * so a new version is a new codec rather than a new flow.  Selecting from
 * GET_VERSION keeps that a table lookup and stops a future dialect from
 * silently being spoken as an older one.
 *
 * Return: Zero on success, negative error code otherwise.
 */
static int km_select_codec(struct trusted_qseecom_priv *tq)
{
	u32 major, minor;
	int ret;

	ret = km40_get_version(tq, &major, &minor);
	if (ret)
		return ret;

	pr_info("application implements Keymaster API %u.%u\n", major, minor);

	if (major == km_codec_v4_0.api_major && minor == 0) {
		tq->codec = &km_codec_v4_0;
		return 0;
	}

	/*
	 * API 4.1 is the same application with new command numbers and CBOR
	 * payloads.  Anything newer is unknown, and speaking 4.0 or 4.1 at it
	 * would fail in confusing ways, so refuse it by version instead.
	 */
	if (major == km_codec_v4_1.api_major && minor == 1) {
		tq->codec = &km_codec_v4_1;
		return 0;
	}

	pr_err("API %u.%u is newer than the codecs implemented here\n",
	       major, minor);
	return -EOPNOTSUPP;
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

	ret = tq->codec->ops->generate(tq, BIT(TQ_PURPOSE_ENCRYPT) |
					     BIT(TQ_PURPOSE_DECRYPT), bits,
				       mode->block_mode, mode->mac_bits, false,
				       blob, blob_len);
	if (ret)
		return ret;

	/* Keyblobs are refused as "requires upgrade" until re-stamped. */
	return tq->codec->ops->upgrade(tq, *blob, *blob_len, blob, blob_len);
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

	ret = tq->codec->ops->begin(tq, TQ_PURPOSE_ENCRYPT, blob, blob_len, mode,
				 NULL, &handle, &out, &out_len);
	if (ret)
		goto out;

	/* The application generates the IV and returns it. */
	if (out_len != mode->iv_len) {
		pr_err("begin gave a %zu byte IV, expected %zu\n", out_len,
		       mode->iv_len);
		ret = -EIO;
		goto out;
	}
	memcpy(dst + TQ_SEAL_IV_OFF, out, out_len);

	ret = tq->codec->ops->update(tq, handle, p->key, p->key_len, &out, &out_len);
	if (ret || out_len != p->key_len) {
		pr_err("update gave %zu of %u bytes\n", out_len, p->key_len);
		ret = -EIO;
		goto out;
	}
	memcpy(dst + TQ_SEAL_IV_OFF + mode->iv_len + blob_len + mode->tag_len,
	       out, out_len);
	ct_len = out_len;

	ret = tq->codec->ops->finish(tq, handle, NULL, 0, NULL, 0, &out, &out_len);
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
	const u8 *blob, *out, *ct, *tag, *iv;
	size_t blob_len, ct_len, out_len, pt_len, ct_off, iv_len;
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

	ret = tq->codec->ops->begin(tq, TQ_PURPOSE_DECRYPT, blob, blob_len, mode,
				 p->blob + TQ_SEAL_IV_OFF, &handle, &iv, &iv_len);
	if (ret)
		goto out;

	/*
	 * An authenticated mode withholds the tail of the plaintext until the
	 * tag has been checked, so UPDATE may return only a prefix and the
	 * remainder arrives from FINISH once verification succeeds.
	 */
	ret = tq->codec->ops->update(tq, handle, ct, ct_len, &out, &out_len);
	if (ret)
		goto out;

	if (out_len > ct_len) {
		pr_err("update gave %zu of %zu bytes\n", out_len, ct_len);
		ret = -EIO;
		goto out;
	}
	memcpy(p->key, out, out_len);
	pt_len = out_len;

	ret = tq->codec->ops->finish(tq, handle, tag, mode->tag_len, NULL, 0, &out,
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
