// SPDX-License-Identifier: GPL-2.0-only
/*
 * Manager for the Qualcomm SEE "keymaster64" application.
 *
 * This binds the QSEECOM client device for the Keymaster application and
 * exchanges request/response buffers with it, servicing the listener callbacks
 * the TrustZone issues while the application runs.  It deliberately knows
 * nothing about the payload format: that is application and vendor specific
 * and belongs to the consumer.
 *
 * Consumers obtain a reference with qcom_qseecom_keymaster64_get(), which fails
 * with -ENODEV when no client is bound, i.e. when the application is not loaded
 * or the bootloader did not start it.  Nothing else in the system should try to
 * reach Keymaster without going through here, so an unusable Keymaster layer
 * stays a single, explicit failure.
 */

#define pr_fmt(fmt) "qseecom-keymaster64: " fmt

#include <linux/auxiliary_bus.h>
#include <linux/err.h>
#include <linux/firmware/qcom/qcom_qseecom.h>
#include <linux/firmware/qcom/qcom_qseecom_keymaster64.h>
#include <linux/firmware/qcom/qcom_qseecom_listener.h>
#include <linux/firmware/qcom/qcom_scm.h>
#include <linux/kref.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/types.h>

#define QSEECOM_KM_MAX_RETRIES	32

/**
 * struct qcom_qseecom_keymaster64 - Bound Keymaster client.
 * @client:   The QSEECOM client device.
 * @lock:     Serialises exchanges, which the TEE cannot overlap anyway.
 * @ref:      Reference count.
 */
struct qcom_qseecom_keymaster64 {
	struct qseecom_client *client;
	struct mutex lock;
	struct kref ref;
};

static DEFINE_MUTEX(km_instance_lock);
static struct qcom_qseecom_keymaster64 *km_instance;

static void qcom_qseecom_keymaster64_release(struct kref *ref)
{
	struct qcom_qseecom_keymaster64 *km;

	km = container_of(ref, struct qcom_qseecom_keymaster64, ref);
	kfree(km);
}

static int qseecom_km_exchange(struct qcom_qseecom_keymaster64 *km, void *req,
			       size_t req_len, void *rsp, size_t rsp_len)
{
	u32 listener_id = 0, session_id = 0, status = 0;
	int i, ret;

	/*
	 * Services the application consults only when a listener is already
	 * registered (time, prng) fail immediately otherwise, so make sure
	 * every known listener exists before the first call.  This is
	 * idempotent.
	 */
	(void)qcom_qseecom_listener_start_all();

	ret = qcom_scm_qseecom_app_send_ex(km->client->app_id, req, req_len,
					   rsp, rsp_len, &listener_id,
					   &session_id);
	if (!ret)
		return 0;

	if (ret != -EAGAIN && ret != -EBUSY)
		return ret;

	/*
	 * The application blocked on a listener. Service it and submit the
	 * response; the result of that SMC reports whether the application
	 * still needs anything. The original command is deliberately not
	 * re-sent: doing so would restart it from the beginning.
	 */
	for (i = 0; i < QSEECOM_KM_MAX_RETRIES; i++) {
		if (ret == -EBUSY) {
			ret = qcom_scm_qseecom_continue_blocked_request_ex(
					session_id, &listener_id, &session_id);
		} else {
			ret = qcom_qseecom_listener_run(listener_id, &status);
			if (ret)
				return ret;

			ret = qcom_scm_qseecom_send_listener_response_ex(
					listener_id, status, &listener_id,
					&session_id);
		}

		if (!ret)
			return 0;

		if (ret != -EAGAIN && ret != -EBUSY)
			return ret;

		pr_debug("round %d, listener 0x%x, session 0x%x, ret %d\n", i,
			 listener_id, session_id, ret);
	}

	return -EIO;
}

/**
 * qcom_qseecom_keymaster64_get() - Obtain a reference to the Keymaster client.
 *
 * Return: A reference on success, which must be released with
 *         qcom_qseecom_keymaster64_put(), or an ERR_PTR() value.  -ENODEV
 *         means the application is not loaded, so nothing that needs it can
 *         work.
 */
struct qcom_qseecom_keymaster64 *qcom_qseecom_keymaster64_get(void)
{
	struct qcom_qseecom_keymaster64 *km;

	guard(mutex)(&km_instance_lock);
	km = km_instance;
	if (!km)
		return ERR_PTR(-ENODEV);

	kref_get(&km->ref);
	return km;
}
EXPORT_SYMBOL_GPL(qcom_qseecom_keymaster64_get);

/**
 * qcom_qseecom_keymaster64_put() - Drop a reference.
 * @km: Reference obtained from qcom_qseecom_keymaster64_get().
 */
void qcom_qseecom_keymaster64_put(struct qcom_qseecom_keymaster64 *km)
{
	if (!IS_ERR_OR_NULL(km))
		kref_put(&km->ref, qcom_qseecom_keymaster64_release);
}
EXPORT_SYMBOL_GPL(qcom_qseecom_keymaster64_put);

/**
 * qcom_qseecom_keymaster64_send() - Exchange a request/response pair.
 * @km:      Reference obtained from qcom_qseecom_keymaster64_get().
 * @req:     Request buffer, must be TZ memory.
 * @req_len: Length of the request.
 * @rsp:     Response buffer, must be TZ memory.
 * @rsp_len: Length of the response buffer.
 *
 * Return: Zero on success, negative error code otherwise.
 */
int qcom_qseecom_keymaster64_send(struct qcom_qseecom_keymaster64 *km,
				  void *req, size_t req_len, void *rsp,
				  size_t rsp_len)
{
	int ret;

	if (IS_ERR_OR_NULL(km))
		return -ENODEV;

	mutex_lock(&km->lock);
	ret = qseecom_km_exchange(km, req, req_len, rsp, rsp_len);
	mutex_unlock(&km->lock);

	return ret;
}
EXPORT_SYMBOL_GPL(qcom_qseecom_keymaster64_send);

static int qcom_qseecom_keymaster64_probe(struct auxiliary_device *aux_dev,
					  const struct auxiliary_device_id *id)
{
	struct qcom_qseecom_keymaster64 *km;
	int ret;

	km = kzalloc_obj(*km);
	if (!km)
		return -ENOMEM;

	km->client = container_of(aux_dev, struct qseecom_client, aux_dev);
	mutex_init(&km->lock);
	kref_init(&km->ref);

	guard(mutex)(&km_instance_lock);
	if (km_instance) {
		ret = -EEXIST;
		goto err_free;
	}

	km_instance = km;
	return 0;

err_free:
	kfree(km);
	return ret;
}

static void qcom_qseecom_keymaster64_remove(struct auxiliary_device *aux_dev)
{
	struct qcom_qseecom_keymaster64 *km;

	scoped_guard(mutex, &km_instance_lock) {
		km = km_instance;
		km_instance = NULL;
	}

	if (km)
		kref_put(&km->ref, qcom_qseecom_keymaster64_release);
}

static const struct auxiliary_device_id qcom_qseecom_keymaster64_id_table[] = {
	{ .name = "qcom_qseecom.keymaster64" },
	{}
};
MODULE_DEVICE_TABLE(auxiliary, qcom_qseecom_keymaster64_id_table);

static struct auxiliary_driver qcom_qseecom_keymaster64_driver = {
	.probe = qcom_qseecom_keymaster64_probe,
	.remove = qcom_qseecom_keymaster64_remove,
	.id_table = qcom_qseecom_keymaster64_id_table,
	.driver = {
		.name = "qcom_qseecom_keymaster64",
	},
};

static int __init qcom_qseecom_keymaster64_init(void)
{
	return auxiliary_driver_register(&qcom_qseecom_keymaster64_driver);
}

static void __exit qcom_qseecom_keymaster64_exit(void)
{
	auxiliary_driver_unregister(&qcom_qseecom_keymaster64_driver);
}

module_init(qcom_qseecom_keymaster64_init);
module_exit(qcom_qseecom_keymaster64_exit);

MODULE_DESCRIPTION("Qualcomm QSEECOM Keymaster manager");
MODULE_LICENSE("GPL");
