// SPDX-License-Identifier: GPL-2.0-only
/*
 * Maxim Integrated DS28E16 secure authenticator 1-Wire slave driver.
 */

#define pr_fmt(fmt) "ds28e16: " fmt

#include <linux/crypto.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/hex.h>
#include <linux/kernel.h>
#include <linux/mutex.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/w1.h>
#include <crypto/hash.h>

#define DS28E16_FAMILY			0x9f

#define DS28E16_CMD_START		0x66
#define DS28E16_CMD_WRITE_MEM		0x96
#define DS28E16_CMD_READ_MEM		0x44
#define DS28E16_CMD_READ_STATUS		0xaa
#define DS28E16_CMD_COMP_READ_AUTH	0xa5
#define DS28E16_CMD_COMP_S_SECRET	0x3c
#define DS28E16_CMD_DECREMENT_CNT	0xc9
#define DS28E16_CMD_RELEASE_BYTE	0xaa

#define DS28E16_RESULT_SUCCESS		0xaa
#define DS28E16_RESULT_FAIL_PROTECTION	0x55

#define DS28E16_PAGE_SIZE		16
#define DS28E16_STATUS_LEN		6
#define DS28E16_MAX_TX			40
#define DS28E16_MAX_RX			40

#define DS28E16_DELAY_EE		50
#define DS28E16_DELAY_WRITE		100
#define DS28E16_DELAY_AUTH		100

struct ds28e16 {
	struct w1_slave *sl;
	struct mutex lock;
	struct crypto_shash *hmac;
	u8 secret[32];
	bool have_secret;
	u8 session_seed[32];
	u8 challenge[32];
};

static u16 ds28e16_crc16_update(u16 crc, u8 byte)
{
	u16 data = (byte ^ (crc & 0xff)) & 0xff;

	crc >>= 8;
	if (hweight8(data) & 1)
		crc ^= 0xc001;

	data <<= 6;
	crc ^= data;
	data <<= 1;
	crc ^= data;

	return crc;
}

static u16 ds28e16_crc16(u16 crc, const u8 *buf, size_t len)
{
	while (len--)
		crc = ds28e16_crc16_update(crc, *buf++);

	return crc;
}

/*
 * Issue one CRC16 protected DS28E16 command.  @tx starts with the length
 * byte and the command byte, matching the vendor's wire format.  @rx_len is
 * the expected response length, including the result byte.
 */
static int ds28e16_command(struct ds28e16 *priv, const u8 *tx, size_t tx_len,
			   unsigned int delay_ms, u8 *rx, size_t rx_len)
{
	struct w1_master *master = priv->sl->master;
	u8 crc[2], buf[DS28E16_MAX_RX + 2];
	u16 crc16;
	int ret;

	if (tx_len > DS28E16_MAX_TX || rx_len > DS28E16_MAX_RX)
		return -EINVAL;

	mutex_lock(&priv->lock);

	ret = w1_reset_select_slave(priv->sl);
	if (ret)
		goto unlock;

	w1_write_8(master, DS28E16_CMD_START);
	w1_write_block(master, tx, tx_len);
	w1_read_block(master, crc, sizeof(crc));

	crc16 = ds28e16_crc16(0, (const u8[]){ DS28E16_CMD_START }, 1);
	crc16 = ds28e16_crc16(crc16, tx, tx_len);
	crc16 = ds28e16_crc16(crc16, crc, sizeof(crc));
	if (crc16 != 0xb001) {
		ret = -EIO;
		goto reset;
	}

	if (delay_ms) {
		w1_write_8(master, DS28E16_CMD_RELEASE_BYTE);
		fsleep(delay_ms * 1000);
	}

	/* Dummy read byte, then the response length byte. */
	w1_read_8(master);
	if (w1_read_8(master) != rx_len) {
		ret = -EIO;
		goto reset;
	}

	w1_read_block(master, buf, rx_len + 2);
	crc16 = ds28e16_crc16_update(0, rx_len);
	crc16 = ds28e16_crc16(crc16, buf, rx_len + 2);
	if (crc16 != 0xb001) {
		ret = -EIO;
		goto reset;
	}

	memcpy(rx, buf, rx_len);
	ret = 0;
	goto unlock;

reset:
	w1_reset_bus(master);
unlock:
	mutex_unlock(&priv->lock);
	return ret;
}

static int ds28e16_read_status(struct ds28e16 *priv, u8 status[DS28E16_STATUS_LEN])
{
	u8 tx[] = { 1, DS28E16_CMD_READ_STATUS };
	u8 rx[1 + DS28E16_STATUS_LEN];
	int ret;

	ret = ds28e16_command(priv, tx, sizeof(tx), DS28E16_DELAY_EE,
			      rx, sizeof(rx));
	if (ret)
		return ret;
	if (rx[0] != DS28E16_RESULT_SUCCESS)
		return -EIO;

	memcpy(status, rx + 1, DS28E16_STATUS_LEN);
	return 0;
}

static int ds28e16_read_page(struct ds28e16 *priv, u8 page, u8 data[DS28E16_PAGE_SIZE])
{
	u8 tx[] = { 2, DS28E16_CMD_READ_MEM, page & 3 };
	u8 rx[1 + DS28E16_PAGE_SIZE];
	int ret;

	ret = ds28e16_command(priv, tx, sizeof(tx), DS28E16_DELAY_EE,
			      rx, sizeof(rx));
	if (ret)
		return ret;
	if (rx[0] != DS28E16_RESULT_SUCCESS &&
	    !(page == 2 && rx[0] == DS28E16_RESULT_FAIL_PROTECTION))
		return -EIO;

	memcpy(data, rx + 1, DS28E16_PAGE_SIZE);
	return 0;
}

static int ds28e16_write_page(struct ds28e16 *priv, u8 page,
			      const u8 data[DS28E16_PAGE_SIZE])
{
	u8 tx[3 + DS28E16_PAGE_SIZE] = { 18, DS28E16_CMD_WRITE_MEM, page & 3 };
	u8 rx[1];
	int ret;

	if (page > 1)
		return -EINVAL;

	memcpy(tx + 3, data, DS28E16_PAGE_SIZE);
	ret = ds28e16_command(priv, tx, sizeof(tx), DS28E16_DELAY_WRITE,
			      rx, sizeof(rx));
	if (ret)
		return ret;

	return rx[0] == DS28E16_RESULT_SUCCESS ? 0 : -EIO;
}

static int ds28e16_compute_s_secret(struct ds28e16 *priv, bool anon,
				    bool bdconst, u8 page, const u8 partial[32])
{
	u8 tx[4 + 32] = { 35, DS28E16_CMD_COMP_S_SECRET };
	u8 param = page & 3;
	u8 rx[1];
	int ret;

	if (bdconst)
		param |= 0x04;
	if (anon)
		param |= 0xe0;

	tx[2] = param;
	tx[3] = 0x08;
	memcpy(tx + 4, partial, 32);

	ret = ds28e16_command(priv, tx, sizeof(tx), DS28E16_DELAY_AUTH,
			      rx, sizeof(rx));
	if (ret)
		return ret;

	return rx[0] == DS28E16_RESULT_SUCCESS ? 0 : -EIO;
}

static int ds28e16_compute_read_auth(struct ds28e16 *priv, bool anon, u8 page,
				     const u8 challenge[32], u8 hmac[32])
{
	u8 tx[4 + 32] = { 35, DS28E16_CMD_COMP_READ_AUTH };
	u8 param = page & 3;
	u8 rx[1 + 32];
	int ret;

	if (anon)
		param |= 0xe0;

	tx[2] = param;
	tx[3] = 0x02;
	memcpy(tx + 4, challenge, 32);

	ret = ds28e16_command(priv, tx, sizeof(tx), DS28E16_DELAY_AUTH,
			      rx, sizeof(rx));
	if (ret)
		return ret;
	if (rx[0] != DS28E16_RESULT_SUCCESS)
		return -EIO;

	memcpy(hmac, rx + 1, 32);
	return 0;
}

static int ds28e16_decrement_counter(struct ds28e16 *priv)
{
	u8 tx[] = { 1, DS28E16_CMD_DECREMENT_CNT };
	u8 rx[1];
	int ret;

	ret = ds28e16_command(priv, tx, sizeof(tx), DS28E16_DELAY_EE,
			      rx, sizeof(rx));
	if (ret)
		return ret;

	return rx[0] == DS28E16_RESULT_SUCCESS ? 0 : -EIO;
}

static int ds28e16_hmac_sha3(struct ds28e16 *priv, const u8 *msg,
			     size_t msg_len, u8 mac[32])
{
	SHASH_DESC_ON_STACK(desc, priv->hmac);
	int ret;

	desc->tfm = priv->hmac;
	ret = crypto_shash_setkey(priv->hmac, priv->secret, sizeof(priv->secret));
	if (ret)
		return ret;

	return crypto_shash_digest(desc, msg, msg_len, mac);
}

static int ds28e16_authenticate(struct ds28e16 *priv, bool *authenticated)
{
	u8 status[DS28E16_STATUS_LEN];
	u8 page_data[DS28E16_PAGE_SIZE];
	u8 device_mac[32], host_mac[32];
	u8 message[8 + 16 + 16 + 32 + 1 + 2];
	u8 manid[2] = { 0 };
	size_t len = 0;
	int ret;

	if (!priv->have_secret)
		return -ENODATA;

	ret = ds28e16_read_status(priv, status);
	if (ret)
		return ret;
	manid[0] = status[4];

	ret = ds28e16_compute_s_secret(priv, true, true, 0,
				       priv->session_seed);
	if (ret)
		return ret;

	ret = ds28e16_compute_read_auth(priv, true, 1, priv->challenge,
					device_mac);
	if (ret)
		return ret;

	ret = ds28e16_read_page(priv, 1, page_data);
	if (ret)
		return ret;

	memset(message, 0xff, 8);
	len += 8;
	memcpy(message + len, page_data, 16);
	len += 16;
	memset(message + len, 0, 16);
	len += 16;
	memcpy(message + len, priv->challenge, 32);
	len += 32;
	message[len++] = 1;
	memcpy(message + len, manid, 2);
	len += 2;

	ret = ds28e16_hmac_sha3(priv, message, len, host_mac);
	if (ret)
		return ret;

	*authenticated = !memcmp(host_mac, device_mac, sizeof(host_mac));
	return 0;
}

static int ds28e16_parse_hex32(const char *buf, size_t count, u8 out[32])
{
	size_t i, n = 0;
	u8 nibble;
	bool high = true;

	memset(out, 0, 32);
	for (i = 0; i < count; i++) {
		char c = buf[i];

		if (c == '\n' || c == '\r' || c == ' ' || c == '\t' ||
		    c == ',')
			continue;
		if (c >= '0' && c <= '9')
			nibble = c - '0';
		else if (c >= 'a' && c <= 'f')
			nibble = c - 'a' + 10;
		else if (c >= 'A' && c <= 'F')
			nibble = c - 'A' + 10;
		else
			return -EINVAL;

		if (n >= 32)
			return -EINVAL;
		if (high) {
			out[n] = (nibble << 4);
			high = false;
		} else {
			out[n] |= nibble;
			n++;
			high = true;
		}
	}

	if (n != 32 || !high) {
		memset(out, 0, 32);
		return -EINVAL;
	}
	return 0;
}

static ssize_t challenge_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	struct w1_slave *sl = dev_to_w1_slave(dev);
	struct ds28e16 *priv = sl->family_data;

	return sysfs_emit(buf, "%*phN\n", 32, priv->challenge);
}

static ssize_t challenge_store(struct device *dev,
			       struct device_attribute *attr,
			       const char *buf, size_t count)
{
	struct w1_slave *sl = dev_to_w1_slave(dev);
	struct ds28e16 *priv = sl->family_data;
	u8 tmp[32];
	int ret;

	ret = ds28e16_parse_hex32(buf, count, tmp);
	if (ret)
		return ret;

	mutex_lock(&priv->lock);
	memcpy(priv->challenge, tmp, sizeof(tmp));
	mutex_unlock(&priv->lock);
	memzero_explicit(tmp, sizeof(tmp));
	return count;
}
static DEVICE_ATTR_RW(challenge);

static ssize_t session_seed_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	struct w1_slave *sl = dev_to_w1_slave(dev);
	struct ds28e16 *priv = sl->family_data;

	return sysfs_emit(buf, "%*phN\n", 32, priv->session_seed);
}

static ssize_t session_seed_store(struct device *dev,
				  struct device_attribute *attr,
				  const char *buf, size_t count)
{
	struct w1_slave *sl = dev_to_w1_slave(dev);
	struct ds28e16 *priv = sl->family_data;
	u8 tmp[32];
	int ret;

	ret = ds28e16_parse_hex32(buf, count, tmp);
	if (ret)
		return ret;

	mutex_lock(&priv->lock);
	memcpy(priv->session_seed, tmp, sizeof(tmp));
	mutex_unlock(&priv->lock);
	memzero_explicit(tmp, sizeof(tmp));
	return count;
}
static DEVICE_ATTR_RW(session_seed);

static ssize_t secret_store(struct device *dev,
			    struct device_attribute *attr,
			    const char *buf, size_t count)
{
	struct w1_slave *sl = dev_to_w1_slave(dev);
	struct ds28e16 *priv = sl->family_data;
	u8 tmp[32];
	int ret;

	ret = ds28e16_parse_hex32(buf, count, tmp);
	if (ret)
		return ret;

	mutex_lock(&priv->lock);
	memcpy(priv->secret, tmp, sizeof(tmp));
	priv->have_secret = true;
	mutex_unlock(&priv->lock);
	memzero_explicit(tmp, sizeof(tmp));
	return count;
}
static DEVICE_ATTR_WO(secret);

static ssize_t auth_result_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct w1_slave *sl = dev_to_w1_slave(dev);
	struct ds28e16 *priv = sl->family_data;
	bool authenticated;
	int ret;

	ret = ds28e16_authenticate(priv, &authenticated);
	if (ret)
		return ret;

	return sysfs_emit(buf, "%d\n", authenticated);
}
static DEVICE_ATTR_RO(auth_result);

static ssize_t status_show(struct device *dev,
			   struct device_attribute *attr, char *buf)
{
	struct w1_slave *sl = dev_to_w1_slave(dev);
	struct ds28e16 *priv = sl->family_data;
	u8 status[DS28E16_STATUS_LEN];
	int ret;

	ret = ds28e16_read_status(priv, status);
	if (ret)
		return ret;

	return sysfs_emit(buf, "%*phN\n", (int)sizeof(status), status);
}
static DEVICE_ATTR_RO(status);

static ssize_t rom_id_show(struct device *dev,
			   struct device_attribute *attr, char *buf)
{
	struct w1_slave *sl = dev_to_w1_slave(dev);
	u8 rom[8];
	int i;

	rom[0] = sl->reg_num.family;
	for (i = 0; i < 6; i++)
		rom[i + 1] = (sl->reg_num.id >> (8 * i)) & 0xff;
	rom[7] = sl->reg_num.crc;

	return sysfs_emit(buf, "%*phN\n", (int)sizeof(rom), rom);
}
static DEVICE_ATTR_RO(rom_id);

static ssize_t decrement_counter_store(struct device *dev,
				       struct device_attribute *attr,
				       const char *buf, size_t count)
{
	struct w1_slave *sl = dev_to_w1_slave(dev);
	struct ds28e16 *priv = sl->family_data;
	int ret;

	ret = ds28e16_decrement_counter(priv);
	if (ret)
		return ret;

	return count;
}
static DEVICE_ATTR_WO(decrement_counter);

static ssize_t page_read_common(struct device *dev, char *buf, size_t count,
				loff_t off, unsigned char page)
{
	struct w1_slave *sl = dev_to_w1_slave(dev);
	struct ds28e16 *priv = sl->family_data;
	u8 data[DS28E16_PAGE_SIZE];
	int ret;

	if (off >= DS28E16_PAGE_SIZE)
		return 0;
	if (count > DS28E16_PAGE_SIZE - off)
		count = DS28E16_PAGE_SIZE - off;

	ret = ds28e16_read_page(priv, page, data);
	if (ret)
		return ret;

	memcpy(buf, data + off, count);
	return count;
}

static ssize_t page_write_common(struct device *dev, const char *buf,
				 size_t count, loff_t off, unsigned char page)
{
	struct w1_slave *sl = dev_to_w1_slave(dev);
	struct ds28e16 *priv = sl->family_data;
	u8 data[DS28E16_PAGE_SIZE];

	if (off != 0 || count != DS28E16_PAGE_SIZE)
		return -EINVAL;

	memcpy(data, buf, DS28E16_PAGE_SIZE);
	return ds28e16_write_page(priv, page, data) ?: count;
}

static ssize_t page0_read(struct file *filp, struct kobject *kobj,
			  const struct bin_attribute *attr,
			  char *buf, loff_t off, size_t count)
{
	return page_read_common(kobj_to_dev(kobj), buf, count, off, 0);
}

static ssize_t page0_write(struct file *filp, struct kobject *kobj,
			   const struct bin_attribute *attr,
			   char *buf, loff_t off, size_t count)
{
	return page_write_common(kobj_to_dev(kobj), buf, count, off, 0);
}
static const BIN_ATTR_ADMIN_RW(page0, DS28E16_PAGE_SIZE);

static ssize_t page1_read(struct file *filp, struct kobject *kobj,
			  const struct bin_attribute *attr,
			  char *buf, loff_t off, size_t count)
{
	return page_read_common(kobj_to_dev(kobj), buf, count, off, 1);
}

static ssize_t page1_write(struct file *filp, struct kobject *kobj,
			   const struct bin_attribute *attr,
			   char *buf, loff_t off, size_t count)
{
	return page_write_common(kobj_to_dev(kobj), buf, count, off, 1);
}
static const BIN_ATTR_ADMIN_RW(page1, DS28E16_PAGE_SIZE);

static ssize_t counter_read(struct file *filp, struct kobject *kobj,
			    const struct bin_attribute *attr,
			    char *buf, loff_t off, size_t count)
{
	return page_read_common(kobj_to_dev(kobj), buf, count, off, 2);
}
static const BIN_ATTR_ADMIN_RO(counter, DS28E16_PAGE_SIZE);

static struct attribute *ds28e16_attrs[] = {
	&dev_attr_rom_id.attr,
	&dev_attr_status.attr,
	&dev_attr_auth_result.attr,
	&dev_attr_challenge.attr,
	&dev_attr_session_seed.attr,
	&dev_attr_secret.attr,
	&dev_attr_decrement_counter.attr,
	NULL,
};

static const struct bin_attribute *const ds28e16_bin_attrs[] = {
	&bin_attr_page0,
	&bin_attr_page1,
	&bin_attr_counter,
	NULL,
};

static const struct attribute_group ds28e16_group = {
	.attrs = ds28e16_attrs,
	.bin_attrs = ds28e16_bin_attrs,
};

static const struct attribute_group *ds28e16_groups[] = {
	&ds28e16_group,
	NULL,
};

static int w1_ds28e16_add_slave(struct w1_slave *sl)
{
	struct ds28e16 *priv;

	priv = kzalloc_obj(*priv);
	if (!priv)
		return -ENOMEM;

	priv->sl = sl;
	mutex_init(&priv->lock);
	priv->hmac = crypto_alloc_shash("hmac(sha3-256)", 0, 0);
	if (IS_ERR(priv->hmac)) {
		int ret = PTR_ERR(priv->hmac);

		mutex_destroy(&priv->lock);
		kfree(priv);
		return ret;
	}
	memset(priv->session_seed, 0xaa, sizeof(priv->session_seed));
	sl->family_data = priv;
	return 0;
}

static void w1_ds28e16_remove_slave(struct w1_slave *sl)
{
	struct ds28e16 *priv = sl->family_data;

	crypto_free_shash(priv->hmac);
	mutex_destroy(&priv->lock);
	kfree_sensitive(priv);
	sl->family_data = NULL;
}

static const struct w1_family_ops w1_ds28e16_fops = {
	.add_slave = w1_ds28e16_add_slave,
	.remove_slave = w1_ds28e16_remove_slave,
	.groups = ds28e16_groups,
};

static struct w1_family w1_ds28e16_family = {
	.fid = DS28E16_FAMILY,
	.fops = &w1_ds28e16_fops,
};

module_w1_family(w1_ds28e16_family);

MODULE_AUTHOR("Maxim Integrated / Xiaomi");
MODULE_DESCRIPTION("Maxim Integrated DS28E16 secure authenticator driver");
MODULE_LICENSE("GPL");
