// SPDX-License-Identifier: GPL-2.0-only
/*
 * Loader for QSEECOM trusted applications described in the device tree.
 *
 * A child node describes one trusted application to load before its device
 * may probe.  The child device is created immediately, so its driver can
 * report -EPROBE_DEFER until the application is actually running; the image
 * is loaded asynchronously and the child is re-probed once it is up.
 */

#define pr_fmt(fmt) "qseecom-loader: " fmt

#include <linux/device.h>
#include <linux/elf.h>
#include <linux/err.h>
#include <linux/firmware.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/types.h>
#include <linux/workqueue.h>

#include <linux/firmware/qcom/qcom_scm.h>
#include <linux/firmware/qcom/qcom_tzmem.h>
#include <linux/soc/qcom/mdt_loader.h>

#define QSEECOM_MAX_APP_NAME_LEN	64
#define QSEECOM_MAX_FW_NAME_LEN		128

/* How long to wait for SCM before trying again, in milliseconds. */
#define QSEECOM_SCM_RETRY_MS		100

/**
 * struct qseecom_loaded_app - A trusted application described by a child node.
 * @dev:      Parent loader device.
 * @pdev:     Platform device created for the child node.
 * @np:       Child device tree node.
 * @work:     Firmware loading work.
 * @fw_name:  Firmware image to load.
 * @app_name: Name the application is registered under in the TEE.
 */
struct qseecom_loaded_app {
	struct device *dev;
	struct platform_device *pdev;
	struct device_node *np;
	struct delayed_work work;
	struct list_head list;
	char fw_name[QSEECOM_MAX_FW_NAME_LEN];
	char app_name[QSEECOM_MAX_APP_NAME_LEN];
};

struct qseecom_loader {
	struct list_head apps;
};

static void qseecom_app_name_default(const char *fw_name, char *app_name,
				     size_t len)
{
	const char *base = strrchr(fw_name, '/');
	const char *end;

	base = base ? base + 1 : fw_name;
	end = strchrnul(base, '.');

	strscpy(app_name, base, clamp_t(size_t, end - base + 1, 1, len));
}

static int qseecom_app_segment_name(const char *fw_name, unsigned int segment,
				    char *buf, size_t len)
{
	const char *dot = strrchr(fw_name, '.');
	int n;

	if (!dot)
		return -EINVAL;

	n = snprintf(buf, len, "%.*s.b%02u", (int)(dot - fw_name), fw_name,
		     segment);
	return n < 0 || n >= len ? -ENAMETOOLONG : 0;
}

/*
 * Build the image the application manager expects and start it.
 *
 * The trusted OS takes the ELF header and hash segment first (the metadata,
 * @mdt_len bytes) followed by every program segment in program header order,
 * with @img_len being the length of the whole buffer.  A squashed image has
 * the segments at their program header offsets; a split one keeps them in
 * .bNN files next to the .mdt.
 */
static int qseecom_app_start_image(struct qseecom_loaded_app *app,
				   const struct firmware *fw)
{
	const struct elf32_hdr *ehdr = (const void *)fw->data;
	const struct elf32_phdr *phdrs;
	struct qcom_tzmem_pool_config pool_cfg = {};
	struct qcom_tzmem_pool *pool;
	size_t mdt_len, total, off;
	void *metadata;
	void *image;
	bool split = false;
	int i, ret;

	if (fw->size < sizeof(*ehdr) ||
	    memcmp(ehdr->e_ident, ELFMAG, SELFMAG) ||
	    ehdr->e_ident[EI_CLASS] != ELFCLASS32 ||
	    ehdr->e_phentsize != sizeof(*phdrs))
		return -EINVAL;

	if (ehdr->e_phoff > fw->size ||
	    ehdr->e_phnum > (fw->size - ehdr->e_phoff) / sizeof(*phdrs))
		return -EINVAL;

	phdrs = (const void *)fw->data + ehdr->e_phoff;

	metadata = qcom_mdt_read_metadata(fw, &mdt_len, app->fw_name, app->dev);
	if (IS_ERR(metadata))
		return PTR_ERR(metadata);

	for (i = 0; i < ehdr->e_phnum; i++) {
		if (!phdrs[i].p_filesz)
			continue;
		if (phdrs[i].p_offset > fw->size ||
		    phdrs[i].p_filesz > fw->size - phdrs[i].p_offset)
			split = true;
	}

	total = mdt_len;
	for (i = 0; i < ehdr->e_phnum; i++) {
		if (total + phdrs[i].p_filesz < total) {
			ret = -EINVAL;
			goto out_metadata;
		}
		total += phdrs[i].p_filesz;
	}

	pool_cfg.initial_size = PAGE_ALIGN(total);
	pool_cfg.policy = QCOM_TZMEM_POLICY_STATIC;
	pool_cfg.max_size = pool_cfg.initial_size;

	pool = qcom_tzmem_pool_new(&pool_cfg);
	if (IS_ERR(pool)) {
		ret = PTR_ERR(pool);
		goto out_metadata;
	}

	image = qcom_tzmem_alloc(pool, total, GFP_KERNEL);
	if (!image) {
		ret = -ENOMEM;
		goto out_pool;
	}

	memcpy(image, metadata, mdt_len);
	off = mdt_len;

	for (i = 0; i < ehdr->e_phnum; i++) {
		unsigned int size = phdrs[i].p_filesz;

		if (!size)
			continue;

		if (!split) {
			memcpy(image + off, fw->data + phdrs[i].p_offset, size);
		} else {
			const struct firmware *seg;
			char seg_name[QSEECOM_MAX_FW_NAME_LEN];

			ret = qseecom_app_segment_name(app->fw_name, i,
						       seg_name,
						       sizeof(seg_name));
			if (ret)
				goto out_free;

			ret = request_firmware(&seg, seg_name, app->dev);
			if (ret) {
				dev_err(app->dev, "cannot load %s: %d\n",
					seg_name, ret);
				goto out_free;
			}

			if (seg->size != size) {
				release_firmware(seg);
				ret = -EINVAL;
				goto out_free;
			}

			memcpy(image + off, seg->data, size);
			release_firmware(seg);
		}

		off += size;
	}

	if (off != total) {
		ret = -EINVAL;
		goto out_free;
	}

	ret = qcom_scm_qseecom_app_start(mdt_len, total, image);

out_free:
	qcom_tzmem_free(image);
out_pool:
	qcom_tzmem_pool_free(pool);
out_metadata:
	kfree(metadata);
	return ret;
}

static void qseecom_app_load_work(struct work_struct *work)
{
	struct qseecom_loaded_app *app = container_of(to_delayed_work(work),
						      struct qseecom_loaded_app,
						      work);
	const struct firmware *fw;
	int ret;

	/*
	 * SCM may still be waiting for its own providers; keep the child
	 * deferred and try again rather than failing the loader.
	 */
	if (!qcom_scm_is_available()) {
		schedule_delayed_work(&app->work,
				      msecs_to_jiffies(QSEECOM_SCM_RETRY_MS));
		return;
	}

	ret = request_firmware(&fw, app->fw_name, app->dev);
	if (ret) {
		dev_warn(app->dev, "cannot load firmware %s: %d\n",
			 app->fw_name, ret);
		return;
	}

	ret = qseecom_app_start_image(app, fw);
	release_firmware(fw);
	if (ret) {
		dev_err(app->dev, "cannot start %s: %d\n", app->app_name, ret);
		return;
	}

	/* Let the child's driver, which has been deferring, try again. */
	ret = device_attach(&app->pdev->dev);
	if (ret < 0)
		dev_dbg(app->dev, "child %s still deferred: %d\n",
			app->app_name, ret);
}

static int qseecom_loader_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct qseecom_loader *loader;

	loader = devm_kzalloc(dev, sizeof(*loader), GFP_KERNEL);
	if (!loader)
		return -ENOMEM;
	INIT_LIST_HEAD(&loader->apps);
	platform_set_drvdata(pdev, loader);

	for_each_available_child_of_node_scoped(dev->of_node, child) {
		struct qseecom_loaded_app *app;
		const char *fw_name, *app_name;
		int ret;

		ret = of_property_read_string(child, "firmware-name", &fw_name);
		if (ret) {
			dev_err(dev, "%pOF: missing firmware-name\n", child);
			continue;
		}

		if (strlen(fw_name) >= QSEECOM_MAX_FW_NAME_LEN) {
			dev_err(dev, "%pOF: firmware-name too long\n", child);
			continue;
		}

		app = kzalloc_obj(*app);
		if (!app)
			return -ENOMEM;

		app->dev = dev;
		app->np = of_node_get(child);
		strscpy(app->fw_name, fw_name);

		ret = of_property_read_string(child, "qcom,app-name", &app_name);
		if (!ret) {
			if (strlen(app_name) >= QSEECOM_MAX_APP_NAME_LEN) {
				dev_err(dev, "%pOF: qcom,app-name too long\n",
					child);
				goto skip;
			}
			strscpy(app->app_name, app_name);
		} else {
			qseecom_app_name_default(fw_name, app->app_name,
						 sizeof(app->app_name));
		}

		/* The child exists from the start, so a failure is visible. */
		app->pdev = of_platform_device_create(child, NULL, dev);
		if (!app->pdev) {
			dev_err(dev, "%pOF: cannot create device\n", child);
			goto skip;
		}

		INIT_DELAYED_WORK(&app->work, qseecom_app_load_work);
		list_add_tail(&app->list, &loader->apps);
		schedule_delayed_work(&app->work, 0);
		continue;

skip:
		of_node_put(app->np);
		kfree(app);
	}

	return 0;
}

static void qseecom_loader_remove(struct platform_device *pdev)
{
	struct qseecom_loader *loader = platform_get_drvdata(pdev);
	struct qseecom_loaded_app *app, *tmp;

	list_for_each_entry_safe(app, tmp, &loader->apps, list) {
		cancel_delayed_work_sync(&app->work);
		list_del(&app->list);
		of_node_put(app->np);
		kfree(app);
	}
}

static const struct of_device_id qseecom_loader_of_match[] = {
	{ .compatible = "qcom,qseecom-loader" },
	{}
};
MODULE_DEVICE_TABLE(of, qseecom_loader_of_match);

static struct platform_driver qseecom_loader_driver = {
	.driver = {
		.name		= "qcom_qseecom_loader",
		.of_match_table	= qseecom_loader_of_match,
	},
	.probe	= qseecom_loader_probe,
	.remove	= qseecom_loader_remove,
};

module_platform_driver(qseecom_loader_driver);

MODULE_DESCRIPTION("Qualcomm QSEECOM trusted application loader");
MODULE_LICENSE("GPL");
