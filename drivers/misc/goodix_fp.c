// SPDX-License-Identifier: GPL-2.0-only
/*
 * Goodix fingerprint sensor glue driver for TEE-backed sensors.
 */

#define pr_fmt(fmt) "goodix_fp: " fmt

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regulator/consumer.h>
#include <linux/slab.h>
#include <linux/types.h>
#include <linux/uaccess.h>
#include <linux/firmware/qcom/qcom_scm.h>
#include <net/net_namespace.h>
#include <net/netlink.h>
#include <net/sock.h>

#define GF_IOC_MAGIC			'g'
#define GF_IOC_INIT			_IOR(GF_IOC_MAGIC, 0, u8)
#define GF_IOC_EXIT			_IO(GF_IOC_MAGIC, 1)
#define GF_IOC_RESET			_IO(GF_IOC_MAGIC, 2)
#define GF_IOC_ENABLE_IRQ		_IO(GF_IOC_MAGIC, 3)
#define GF_IOC_DISABLE_IRQ		_IO(GF_IOC_MAGIC, 4)
#define GF_IOC_ENABLE_SPI_CLK		_IOW(GF_IOC_MAGIC, 5, u32)
#define GF_IOC_DISABLE_SPI_CLK		_IO(GF_IOC_MAGIC, 6)
#define GF_IOC_ENABLE_POWER		_IO(GF_IOC_MAGIC, 7)
#define GF_IOC_DISABLE_POWER		_IO(GF_IOC_MAGIC, 8)
#define GF_IOC_ENTER_SLEEP_MODE		_IO(GF_IOC_MAGIC, 10)
#define GF_IOC_GET_FW_INFO		_IOR(GF_IOC_MAGIC, 11, u8)
#define GF_IOC_REMOVE			_IO(GF_IOC_MAGIC, 12)
#define GF_IOC_CHIP_INFO		_IOW(GF_IOC_MAGIC, 13, struct gf_ioc_chip_info)
#define GF_IOC_NAV_EVENT		_IOW(GF_IOC_MAGIC, 14, u32)

#define GF_NET_EVENT_IRQ		1
#define GF_NETLINK_PROTO		25
#define GF_NET_EVENT_MAX		4

struct gf_ioc_chip_info {
	u8 vendor_id;
	u8 mode;
	u8 operation;
	u8 reserved[5];
};

struct goodix_fp {
	struct device *dev;
	struct miscdevice misc;
	struct regulator_bulk_data supplies[3];
	struct gpio_desc *reset_gpio;
	struct gpio_desc *enable_gpio;
	int irq;
	struct mutex lock;
	unsigned int open_count;
	bool powered;
	bool irq_requested;
	bool irq_enabled;
};

static DEFINE_MUTEX(gf_netlink_lock);
static struct sock *gf_netlink_sock;
static u32 gf_netlink_pid;

static void gf_netlink_recv(struct sk_buff *skb)
{
	struct nlmsghdr *nlh;

	if (skb->len < NLMSG_SPACE(0))
		return;
	nlh = nlmsg_hdr(skb);
	mutex_lock(&gf_netlink_lock);
	gf_netlink_pid = nlh->nlmsg_pid;
	mutex_unlock(&gf_netlink_lock);
}

static int gf_netlink_init(void)
{
	struct netlink_kernel_cfg cfg = {
		.input = gf_netlink_recv,
	};

	gf_netlink_sock = netlink_kernel_create(&init_net, GF_NETLINK_PROTO,
						&cfg);
	return gf_netlink_sock ? 0 : -ENOMEM;
}

static void gf_netlink_exit(void)
{
	if (gf_netlink_sock) {
		netlink_kernel_release(gf_netlink_sock);
		gf_netlink_sock = NULL;
	}
	gf_netlink_pid = 0;
}

static void gf_netlink_send_event(u8 event)
{
	struct sk_buff *skb;
	struct nlmsghdr *nlh;
	u32 pid;

	if (!gf_netlink_sock)
		return;

	mutex_lock(&gf_netlink_lock);
	pid = gf_netlink_pid;
	mutex_unlock(&gf_netlink_lock);
	if (!pid)
		return;

	skb = alloc_skb(NLMSG_SPACE(sizeof(u8)), GFP_ATOMIC);
	if (!skb)
		return;
	nlh = nlmsg_put(skb, 0, 0, 0, sizeof(u8), 0);
	if (!nlh) {
		kfree_skb(skb);
		return;
	}
	*(u8 *)NLMSG_DATA(nlh) = event;
	NETLINK_CB(skb).portid = 0;
	NETLINK_CB(skb).dst_group = 0;
	netlink_unicast(gf_netlink_sock, skb, pid, MSG_DONTWAIT);
}

static int gf_power_on(struct goodix_fp *gf)
{
	int ret;

	ret = regulator_bulk_enable(ARRAY_SIZE(gf->supplies), gf->supplies);
	if (ret)
		return ret;

	gpiod_set_value_cansleep(gf->enable_gpio, 1);
	usleep_range(10000, 11000);
	gf->powered = true;
	return 0;
}

static int gf_power_off(struct goodix_fp *gf)
{
	gpiod_set_value_cansleep(gf->enable_gpio, 0);
	regulator_bulk_disable(ARRAY_SIZE(gf->supplies), gf->supplies);
	gf->powered = false;
	return 0;
}

static void gf_hw_reset(struct goodix_fp *gf, unsigned int delay_ms)
{
	if (!gf->reset_gpio)
		return;

	/* Active-low reset line: assert low, then release high. */
	gpiod_set_value_cansleep(gf->reset_gpio, 1);
	usleep_range(3000, 4000);
	gpiod_set_value_cansleep(gf->reset_gpio, 0);
	usleep_range(delay_ms * 1000, delay_ms * 1000 + 1000);
}

static irqreturn_t gf_irq_handler(int irq, void *data)
{
	gf_netlink_send_event(GF_NET_EVENT_IRQ);
	return IRQ_HANDLED;
}

static int gf_check_ta(struct goodix_fp *gf)
{
	const char *name;
	u32 app_id;
	int ret;

	ret = of_property_read_string(gf->dev->of_node, "qcom,app-name",
				      &name);
	if (ret)
		return ret;

	if (!qcom_scm_is_available())
		return -EPROBE_DEFER;

	ret = qcom_scm_qseecom_app_get_id(name, &app_id);
	if (ret == -ENOENT)
		return -EPROBE_DEFER;
	return ret;
}

static int gf_open(struct inode *inode, struct file *filp)
{
	struct miscdevice *misc = filp->private_data;
	struct goodix_fp *gf = container_of(misc, struct goodix_fp, misc);
	int ret;

	mutex_lock(&gf->lock);
	if (gf->open_count++) {
		mutex_unlock(&gf->lock);
		return 0;
	}

	ret = gf_power_on(gf);
	if (ret)
		goto err_count;

	ret = request_threaded_irq(gf->irq, NULL, gf_irq_handler,
				   IRQF_ONESHOT, dev_name(gf->dev), gf);
	if (ret)
		goto err_power;

	gf->irq_requested = true;
	gf->irq_enabled = false;
	disable_irq(gf->irq);
	gf_hw_reset(gf, 3);
	mutex_unlock(&gf->lock);
	return 0;

err_power:
	gf_power_off(gf);
err_count:
	gf->open_count--;
	mutex_unlock(&gf->lock);
	return ret;
}

static int gf_release(struct inode *inode, struct file *filp)
{
	struct miscdevice *misc = filp->private_data;
	struct goodix_fp *gf = container_of(misc, struct goodix_fp, misc);

	mutex_lock(&gf->lock);
	if (--gf->open_count) {
		mutex_unlock(&gf->lock);
		return 0;
	}
	if (gf->irq_requested) {
		free_irq(gf->irq, gf);
		gf->irq_requested = false;
		gf->irq_enabled = false;
	}
	gf_power_off(gf);
	mutex_unlock(&gf->lock);
	return 0;
}

static long gf_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct miscdevice *misc = filp->private_data;
	struct goodix_fp *gf = container_of(misc, struct goodix_fp, misc);
	struct gf_ioc_chip_info info;
	u8 route = GF_NETLINK_PROTO;
	u8 fw = 0;
	u32 value;

	if (_IOC_TYPE(cmd) != GF_IOC_MAGIC)
		return -ENOTTY;

	switch (cmd) {
	case GF_IOC_INIT:
		if (copy_to_user((void __user *)arg, &route, sizeof(route)))
			return -EFAULT;
		return 0;
	case GF_IOC_EXIT:
	case GF_IOC_ENTER_SLEEP_MODE:
	case GF_IOC_DISABLE_SPI_CLK:
		return 0;
	case GF_IOC_ENABLE_SPI_CLK:
		if (copy_from_user(&value, (void __user *)arg, sizeof(value)))
			return -EFAULT;
		return 0;
	case GF_IOC_RESET:
		mutex_lock(&gf->lock);
		gf_hw_reset(gf, 3);
		mutex_unlock(&gf->lock);
		return 0;
	case GF_IOC_ENABLE_IRQ:
		mutex_lock(&gf->lock);
		if (gf->irq_requested && !gf->irq_enabled) {
			enable_irq(gf->irq);
			gf->irq_enabled = true;
		}
		mutex_unlock(&gf->lock);
		return 0;
	case GF_IOC_DISABLE_IRQ:
		mutex_lock(&gf->lock);
		if (gf->irq_requested && gf->irq_enabled) {
			disable_irq(gf->irq);
			gf->irq_enabled = false;
		}
		mutex_unlock(&gf->lock);
		return 0;
	case GF_IOC_ENABLE_POWER:
		mutex_lock(&gf->lock);
		if (!gf->powered)
			gf_power_on(gf);
		mutex_unlock(&gf->lock);
		return 0;
	case GF_IOC_DISABLE_POWER:
		mutex_lock(&gf->lock);
		if (gf->powered)
			gf_power_off(gf);
		mutex_unlock(&gf->lock);
		return 0;
	case GF_IOC_GET_FW_INFO:
		if (copy_to_user((void __user *)arg, &fw, sizeof(fw)))
			return -EFAULT;
		return 0;
	case GF_IOC_REMOVE:
		return 0;
	case GF_IOC_CHIP_INFO:
		if (copy_from_user(&info, (void __user *)arg, sizeof(info)))
			return -EFAULT;
		return 0;
	case GF_IOC_NAV_EVENT:
		return 0;
	default:
		return -ENOTTY;
	}
}

static const struct file_operations gf_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = gf_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
	.open = gf_open,
	.release = gf_release,
};

static int gf_probe(struct platform_device *pdev)
{
	static const char *const supply_names[] = {
		"vcc-ana", "vcc-spi", "vdd-io",
	};
	struct device *dev = &pdev->dev;
	struct goodix_fp *gf;
	int i, ret;

	gf = devm_kzalloc(dev, sizeof(*gf), GFP_KERNEL);
	if (!gf)
		return -ENOMEM;

	gf->dev = dev;
	mutex_init(&gf->lock);

	for (i = 0; i < ARRAY_SIZE(gf->supplies); i++)
		gf->supplies[i].supply = supply_names[i];
	ret = devm_regulator_bulk_get(dev, ARRAY_SIZE(gf->supplies),
				      gf->supplies);
	if (ret)
		return dev_err_probe(dev, ret, "failed to get supplies\n");

	gf->reset_gpio = devm_gpiod_get_optional(dev, "reset",
						 GPIOD_OUT_LOW);
	if (IS_ERR(gf->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(gf->reset_gpio),
				     "failed to get reset GPIO\n");

	gf->enable_gpio = devm_gpiod_get_optional(dev, "enable",
						  GPIOD_OUT_LOW);
	if (IS_ERR(gf->enable_gpio))
		return dev_err_probe(dev, PTR_ERR(gf->enable_gpio),
				     "failed to get enable GPIO\n");

	gf->irq = platform_get_irq(pdev, 0);
	if (gf->irq < 0)
		return gf->irq;

	ret = gf_check_ta(gf);
	if (ret)
		return ret;

	platform_set_drvdata(pdev, gf);
	gf->misc.minor = MISC_DYNAMIC_MINOR;
	gf->misc.name = "goodix_fp";
	gf->misc.fops = &gf_fops;
	gf->misc.parent = dev;
	ret = misc_register(&gf->misc);
	if (ret)
		return dev_err_probe(dev, ret, "failed to register misc device\n");

	return 0;
}

static void gf_remove(struct platform_device *pdev)
{
	struct goodix_fp *gf = platform_get_drvdata(pdev);

	misc_deregister(&gf->misc);
}

static const struct of_device_id gf_of_match[] = {
	{ .compatible = "goodix,tz-fingerprint" },
	{ }
};
MODULE_DEVICE_TABLE(of, gf_of_match);

static struct platform_driver gf_driver = {
	.driver = {
		.name = "goodix_fp",
		.of_match_table = gf_of_match,
	},
	.probe = gf_probe,
	.remove = gf_remove,
};

static int __init gf_init(void)
{
	int ret;

	ret = gf_netlink_init();
	if (ret)
		return ret;

	ret = platform_driver_register(&gf_driver);
	if (ret)
		gf_netlink_exit();
	return ret;
}

static void __exit gf_exit(void)
{
	platform_driver_unregister(&gf_driver);
	gf_netlink_exit();
}

module_init(gf_init);
module_exit(gf_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Goodix TEE-backed fingerprint sensor driver");
