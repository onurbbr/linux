// SPDX-License-Identifier: GPL-2.0-only
/*
 * Generic driver for a QSEECOM trusted application.
 *
 * Exposes /dev/qseecom-<app> for exchanging arbitrary request/response blobs
 * with a trusted application running in the secure world.
 */

#define pr_fmt(fmt) "qseecom-app: " fmt

#include <linux/device.h>
#include <linux/err.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/types.h>
#include <linux/uaccess.h>

#include <linux/firmware/qcom/qcom_qseecom_listener.h>
#include <linux/firmware/qcom/qcom_scm.h>
#include <linux/firmware/qcom/qcom_tzmem.h>

#include <uapi/linux/qseecom-app.h>

#define QSEECOM_APP_NAME_LEN		64
#define QSEECOM_APP_DEFAULT_SHM_SIZE	SZ_64K
#define QSEECOM_APP_MAX_SHM_SIZE	SZ_16M
#define QSEECOM_APP_MAX_RETRIES		32

/**
 * struct qseecom_app_dev - A QSEECOM application exposed to userspace.
 * @dev:       Device backing the char device.
 * @app_id:    ID of the application in the secure world.
 * @shm:       Shared buffer, reached by the application and userspace.
 * @shm_size:  Size of @shm.
 * @pool:      TZ memory pool holding @shm.
 * @misc:      Misc device, exposed as /dev/qseecom-<name>.
 * @name:      Application name.
 * @dev_name:  Char device name.
 */
struct qseecom_app_dev {
	struct device *dev;
	u32 app_id;
	void *shm;
	size_t shm_size;
	struct qcom_tzmem_pool *pool;
	struct miscdevice misc;
	char name[QSEECOM_APP_NAME_LEN];
	char dev_name[QSEECOM_APP_NAME_LEN + sizeof("qseecom-")];
};

static int qseecom_app_exchange(struct qseecom_app_dev *app,
				void *req, size_t req_len,
				void *rsp, size_t rsp_len)
{
	u32 listener_id, session_id, status;
	int i, ret;

	(void)qcom_qseecom_listener_start_all();

	ret = qcom_scm_qseecom_app_send_ex(app->app_id, req, req_len,
					   rsp, rsp_len, &listener_id,
					   &session_id);
	if (!ret)
		return 0;

	if (ret != -EAGAIN && ret != -EBUSY)
		return ret;

	for (i = 0; i < QSEECOM_APP_MAX_RETRIES; i++) {
		if (ret == -EBUSY) {
			ret = qcom_scm_qseecom_continue_blocked_request_ex(
				session_id, &listener_id, &session_id);
		} else {
			ret = qcom_qseecom_listener_run(listener_id, &status);
			if (ret)
				return ret;

			ret = qcom_scm_qseecom_send_listener_response_ex(
				listener_id, status, &listener_id, &session_id);
		}

		if (!ret)
			return 0;

		if (ret != -EAGAIN && ret != -EBUSY)
			return ret;
	}

	return -EIO;
}

static int qseecom_app_open(struct inode *inode, struct file *filp)
{
	return 0;
}

static long qseecom_app_ioctl(struct file *filp, unsigned int cmd,
			      unsigned long arg)
{
	struct miscdevice *misc = filp->private_data;
	struct qseecom_app_dev *app = container_of(misc, struct qseecom_app_dev,
						   misc);
	struct qseecom_app_io op;
	size_t rsp_off;
	int ret;

	if (cmd != QSEECOM_APP_IOC_SEND)
		return -ENOTTY;

	if (copy_from_user(&op, (void __user *)arg, sizeof(op)))
		return -EFAULT;

	if (op.req_len > app->shm_size || op.rsp_len > app->shm_size)
		return -ENOMEM;

	/* Request at the start, response from the next page boundary. */
	rsp_off = ALIGN((size_t)op.req_len, PAGE_SIZE);
	if (rsp_off < op.req_len || rsp_off > app->shm_size ||
	    op.rsp_len > app->shm_size - rsp_off)
		return -EINVAL;

	if (op.req_len &&
	    copy_from_user(app->shm, (void __user *)(uintptr_t)op.req_ptr,
			   op.req_len))
		return -EFAULT;

	if (!qcom_scm_is_available())
		return -ENODEV;

	ret = qseecom_app_exchange(app, app->shm, op.req_len,
				   app->shm + rsp_off, op.rsp_len);
	if (ret)
		return ret;

	if (op.rsp_len &&
	    copy_to_user((void __user *)(uintptr_t)op.rsp_ptr,
			 app->shm + rsp_off, op.rsp_len))
		return -EFAULT;

	return 0;
}

static const struct file_operations qseecom_app_fops = {
	.owner		= THIS_MODULE,
	.open		= qseecom_app_open,
	.unlocked_ioctl	= qseecom_app_ioctl,
	.llseek		= noop_llseek,
};

static void qseecom_app_name_default(const char *fw_name, char *name,
				     size_t len)
{
	const char *base = strrchr(fw_name, '/');
	const char *end;

	base = base ? base + 1 : fw_name;
	end = strchrnul(base, '.');

	strscpy(name, base, clamp_t(size_t, end - base + 1, 1, len));
}

static int qseecom_app_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct qseecom_app_dev *app;
	const char *fw_name, *app_name;
	u32 shm_size = QSEECOM_APP_DEFAULT_SHM_SIZE;
	struct qcom_tzmem_pool_config pool_cfg = {};
	int ret;

	app = devm_kzalloc(dev, sizeof(*app), GFP_KERNEL);
	if (!app)
		return -ENOMEM;

	ret = of_property_read_string(dev->of_node, "qcom,app-name", &app_name);
	if (!ret) {
		if (strlen(app_name) >= QSEECOM_APP_NAME_LEN)
			return -EINVAL;
		strscpy(app->name, app_name);
	} else {
		ret = of_property_read_string(dev->of_node, "firmware-name",
					      &fw_name);
		if (ret)
			return ret;
		qseecom_app_name_default(fw_name, app->name, sizeof(app->name));
	}

	ret = of_property_read_u32(dev->of_node, "qcom,shm-size", &shm_size);
	if (ret)
		shm_size = QSEECOM_APP_DEFAULT_SHM_SIZE;

	if (shm_size < 2 * PAGE_SIZE || shm_size > QSEECOM_APP_MAX_SHM_SIZE)
		return -EINVAL;

	if (!qcom_scm_is_available())
		return -EPROBE_DEFER;

	ret = qcom_scm_qseecom_app_get_id(app->name, &app->app_id);
	if (ret == -ENOENT || ret == -ENODEV)
		return -EPROBE_DEFER;
	if (ret)
		return ret;

	app->dev = dev;
	app->shm_size = shm_size;

	pool_cfg.initial_size = PAGE_ALIGN(shm_size);
	pool_cfg.policy = QCOM_TZMEM_POLICY_STATIC;
	pool_cfg.max_size = pool_cfg.initial_size;

	app->pool = qcom_tzmem_pool_new(&pool_cfg);
	if (IS_ERR(app->pool))
		return PTR_ERR(app->pool);

	app->shm = qcom_tzmem_alloc(app->pool, shm_size, GFP_KERNEL);
	if (!app->shm) {
		qcom_tzmem_pool_free(app->pool);
		return -ENOMEM;
	}

	snprintf(app->dev_name, sizeof(app->dev_name), "qseecom-%s",
		 app->name);
	app->misc.minor = MISC_DYNAMIC_MINOR;
	app->misc.name = app->dev_name;
	app->misc.fops = &qseecom_app_fops;

	ret = misc_register(&app->misc);
	if (ret)
		goto err_free_shm;

	platform_set_drvdata(pdev, app);

	dev_info(dev, "application %s (id %u), %u byte shared buffer\n",
		 app->name, app->app_id, shm_size);

	return 0;

err_free_shm:
	qcom_tzmem_free(app->shm);
	qcom_tzmem_pool_free(app->pool);
	return ret;
}

static void qseecom_app_remove(struct platform_device *pdev)
{
	struct qseecom_app_dev *app = platform_get_drvdata(pdev);

	misc_deregister(&app->misc);
	qcom_tzmem_free(app->shm);
	qcom_tzmem_pool_free(app->pool);
}

static const struct of_device_id qseecom_app_of_match[] = {
	{ .compatible = "qcom,qseecom-app" },
	{}
};
MODULE_DEVICE_TABLE(of, qseecom_app_of_match);

static struct platform_driver qseecom_app_driver = {
	.driver = {
		.name		= "qcom_qseecom_app",
		.of_match_table	= qseecom_app_of_match,
	},
	.probe	= qseecom_app_probe,
	.remove	= qseecom_app_remove,
};

module_platform_driver(qseecom_app_driver);

MODULE_DESCRIPTION("Generic Qualcomm QSEECOM trusted application driver");
MODULE_LICENSE("GPL");
