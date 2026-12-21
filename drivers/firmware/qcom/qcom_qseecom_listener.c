// SPDX-License-Identifier: GPL-2.0-only
/*
 * Listener services for QSEECOM based TEEs.
 *
 * A QSEE application can ask the non-secure world to perform work for it while
 * it runs, through a listener identified by an ID: a shared buffer the
 * application fills with a request and the non-secure side answers in place.
 * This file owns both the framework (registration, shared buffer, servicing
 * thread) and the services themselves.
 *
 * Registration with the TrustZone and the servicing thread are started lazily
 * on the first request for a listener ID: the services are added from initcall
 * context, which on some platforms runs before the SCM device has probed and
 * TZ memory can be allocated.
 */

#define pr_fmt(fmt) "qseecom-listener: " fmt

#include <linux/completion.h>
#include <linux/err.h>
#include <linux/fs.h>
#include <linux/firmware/qcom/qcom_qseecom_listener.h>
#include <linux/firmware/qcom/qcom_scm.h>
#include <linux/firmware/qcom/qcom_tzmem.h>
#include <linux/kthread.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/random.h>
#include <linux/slab.h>
#include <linux/timekeeping.h>
#include <linux/unaligned.h>
#include <linux/wait.h>

/* Status reported to the application for a listener request. */
#define QSEECOM_LISTENER_STATUS_OK	0
#define QSEECOM_LISTENER_STATUS_FAILURE	0xffffffff

#define QSEECOM_LISTENER_MAX		8

/* How long a caller waits for the listener thread to answer. */
#define QSEECOM_LISTENER_TIMEOUT_MS	5000

/**
 * struct qcom_qseecom_listener - Registered listener.
 * @desc:       Service description.
 * @pool:       TZ memory pool backing @sbuf.
 * @sbuf:       Shared buffer. The request arrives here and the response is
 *              written here as well.
 * @thread:     Thread servicing the listener.
 * @wq:         Wait queue waking @thread.
 * @done:       Signalled once the response has been submitted.
 * @lock:       Serialises callers driving this listener.
 * @pending:    A request is waiting to be serviced.
 * @started:    The listener has been registered and @thread is running.
 */
struct qcom_qseecom_listener {
	const struct qcom_qseecom_listener_desc *desc;
	struct qcom_tzmem_pool *pool;
	void *sbuf;
	struct task_struct *thread;
	wait_queue_head_t wq;
	struct completion done;
	struct mutex lock;
	u32 status;		/* status to report for the last request */
	bool pending;
	bool started;
	bool disabled;		/* TrustZone refused to register this listener */
};

static struct qcom_qseecom_listener *qseecom_listeners[QSEECOM_LISTENER_MAX];
static DEFINE_MUTEX(qseecom_listeners_lock);

static struct qcom_qseecom_listener *
qseecom_listener_find_locked(u32 id)
{
	int i;

	for (i = 0; i < QSEECOM_LISTENER_MAX; i++) {
		if (qseecom_listeners[i] && qseecom_listeners[i]->desc->id == id)
			return qseecom_listeners[i];
	}

	return NULL;
}

static int qseecom_listener_thread(void *data)
{
	struct qcom_qseecom_listener *l = data;

	while (!kthread_should_stop()) {
		int ret;

		if (wait_event_interruptible(l->wq,
					     l->pending || kthread_should_stop()))
			continue;

		if (kthread_should_stop())
			break;

		ret = l->desc->ops->handle(l, l->sbuf, l->desc->sbuf_len);
		if (ret)
			pr_warn("%s: request failed: %d\n", l->desc->name, ret);

		/*
		 * The caller submits the response: the result of that SMC is
		 * what tells whether the application still needs us.
		 */
		l->status = ret ? QSEECOM_LISTENER_STATUS_FAILURE :
				  QSEECOM_LISTENER_STATUS_OK;

		l->pending = false;
		complete(&l->done);
	}

	return 0;
}

static void qseecom_listener_stop(struct qcom_qseecom_listener *l)
{
	if (!l->started)
		return;

	l->started = false;
	kthread_stop(l->thread);
	l->thread = NULL;

	(void)qcom_scm_qseecom_deregister_listener(l->desc->id);

	if (l->sbuf) {
		qcom_tzmem_free(l->sbuf);
		l->sbuf = NULL;
	}

	qcom_tzmem_pool_free(l->pool);
	l->pool = NULL;
}

static int qseecom_listener_start(struct qcom_qseecom_listener *l)
{
	/*
	 * Size the pool from the listener buffer: qcom_tzmem_alloc() rounds
	 * every request up to PAGE_SIZE while the pool books its areas by the
	 * raw size they were added with, so a fixed size silently fails for
	 * anything larger than one page.
	 */
	size_t buf_size = PAGE_ALIGN(l->desc->sbuf_len);
	struct qcom_tzmem_pool_config pool_config = {
		.initial_size = buf_size,
		.policy = QCOM_TZMEM_POLICY_STATIC,
		.max_size = buf_size,
	};
	int ret;

	if (l->started)
		return 0;

	if (l->disabled)
		return -ENODEV;

	pr_debug("starting %s (0x%x)\n", l->desc->name, l->desc->id);

	l->pool = qcom_tzmem_pool_new(&pool_config);
	if (IS_ERR(l->pool)) {
		ret = PTR_ERR(l->pool);
		l->pool = NULL;
		pr_err("%s: cannot create TZ memory pool: %d\n",
		       l->desc->name, ret);
		return ret;
	}

	l->sbuf = qcom_tzmem_alloc(l->pool, l->desc->sbuf_len, GFP_KERNEL);
	if (!l->sbuf) {
		qcom_tzmem_pool_free(l->pool);
		l->pool = NULL;
		pr_err("%s: cannot allocate %zu byte shared buffer\n",
		       l->desc->name, l->desc->sbuf_len);
		return -ENOMEM;
	}

	init_waitqueue_head(&l->wq);
	init_completion(&l->done);
	mutex_init(&l->lock);

	ret = qcom_scm_qseecom_register_listener(l->desc->id,
						 qcom_tzmem_to_phys(l->sbuf),
						 l->desc->sbuf_len);
	if (ret) {
		pr_warn("%s: registration failed: %d, disabling it\n",
			l->desc->name, ret);
		l->disabled = true;
		goto err_free;
	}

	l->thread = kthread_run(qseecom_listener_thread, l, "qseecom-%s",
				l->desc->name);
	if (IS_ERR(l->thread)) {
		ret = PTR_ERR(l->thread);
		l->thread = NULL;
		(void)qcom_scm_qseecom_deregister_listener(l->desc->id);
		pr_err("%s: cannot start listener thread: %d\n",
		       l->desc->name, ret);
		goto err_free;
	}

	l->started = true;
	pr_info("%s: listener 0x%x registered\n", l->desc->name, l->desc->id);

	return 0;

err_free:
	if (l->sbuf) {
		qcom_tzmem_free(l->sbuf);
		l->sbuf = NULL;
	}

	qcom_tzmem_pool_free(l->pool);
	l->pool = NULL;
	return ret;
}

/**
 * qcom_qseecom_listener_add() - Add a listener service.
 * @desc: Service description, must stay valid.
 *
 * Only records the service. Registration with the TrustZone and the servicing
 * thread are started on the first request, see qcom_qseecom_listener_run().
 *
 * Return: Zero on success, negative error code otherwise.
 */
int qcom_qseecom_listener_add(const struct qcom_qseecom_listener_desc *desc)
{
	struct qcom_qseecom_listener *l;
	int i;

	if (!desc || !desc->ops || !desc->ops->handle || !desc->sbuf_len) {
		pr_err("invalid listener description %p\n", desc);
		return -EINVAL;
	}

	l = kzalloc_obj(*l);
	if (!l)
		return -ENOMEM;

	l->desc = desc;

	mutex_lock(&qseecom_listeners_lock);

	if (qseecom_listener_find_locked(desc->id)) {
		mutex_unlock(&qseecom_listeners_lock);
		kfree(l);
		pr_err("%s: duplicate listener 0x%x\n", desc->name, desc->id);
		return -EEXIST;
	}

	for (i = 0; i < QSEECOM_LISTENER_MAX; i++) {
		if (!qseecom_listeners[i]) {
			qseecom_listeners[i] = l;
			mutex_unlock(&qseecom_listeners_lock);
			pr_debug("%s: added listener 0x%x\n", desc->name,
				 desc->id);
			return 0;
		}
	}

	mutex_unlock(&qseecom_listeners_lock);
	kfree(l);
	pr_err("%s: listener table full\n", desc->name);
	return -ENOSPC;
}
EXPORT_SYMBOL_GPL(qcom_qseecom_listener_add);

/**
 * qcom_qseecom_listener_del() - Remove a listener service.
 * @id: Listener ID of the service to remove.
 */
void qcom_qseecom_listener_del(u32 id)
{
	struct qcom_qseecom_listener *l = NULL;
	int i;

	mutex_lock(&qseecom_listeners_lock);
	for (i = 0; i < QSEECOM_LISTENER_MAX; i++) {
		if (qseecom_listeners[i] && qseecom_listeners[i]->desc->id == id) {
			l = qseecom_listeners[i];
			qseecom_listeners[i] = NULL;
			break;
		}
	}
	mutex_unlock(&qseecom_listeners_lock);

	if (!l)
		return;

	qseecom_listener_stop(l);
	kfree(l);
}
EXPORT_SYMBOL_GPL(qcom_qseecom_listener_del);

/**
 * qcom_qseecom_listener_start_all() - Register every known listener.
 *
 * Registers all services and starts their threads.  Needed for services the
 * TrustZone only consults once it already has a listener to talk to: it
 * returns an error instead of blocking when none is registered, so lazily
 * starting on first request would never happen.
 *
 * Return: Zero on success, negative error code of the first failure.
 */
int qcom_qseecom_listener_start_all(void)
{
	int i, ret, first_err = 0;

	mutex_lock(&qseecom_listeners_lock);
	for (i = 0; i < QSEECOM_LISTENER_MAX; i++) {
		if (!qseecom_listeners[i] || qseecom_listeners[i]->disabled)
			continue;

		ret = qseecom_listener_start(qseecom_listeners[i]);
		if (ret && !first_err)
			first_err = ret;
	}
	mutex_unlock(&qseecom_listeners_lock);

	return first_err;
}
EXPORT_SYMBOL_GPL(qcom_qseecom_listener_start_all);

/**
 * qcom_qseecom_listener_run() - Service one pending request of a listener.
 * @id: Listener ID reported by the TrustZone.
 *
 * Starts the listener if needed, wakes its thread and waits until the response
 * has been submitted.
 *
 * Return: Zero on success, -ENODEV if no service handles @id.
 */
int qcom_qseecom_listener_run(u32 id, u32 *status)
{
	struct qcom_qseecom_listener *l;
	int ret;

	mutex_lock(&qseecom_listeners_lock);
	l = qseecom_listener_find_locked(id);
	mutex_unlock(&qseecom_listeners_lock);

	if (!l) {
		pr_warn_once("no service for listener 0x%x\n", id);
		return -ENODEV;
	}

	mutex_lock(&qseecom_listeners_lock);
	ret = qseecom_listener_start(l);
	mutex_unlock(&qseecom_listeners_lock);
	if (ret)
		return ret;

	mutex_lock(&l->lock);
	reinit_completion(&l->done);
	l->pending = true;
	wake_up_interruptible(&l->wq);
	ret = wait_for_completion_timeout(&l->done,
					  msecs_to_jiffies(QSEECOM_LISTENER_TIMEOUT_MS));
	mutex_unlock(&l->lock);

	if (!ret) {
		pr_err("%s: listener timed out\n", l->desc->name);
		return -ETIMEDOUT;
	}

	if (status)
		*status = l->status;

	return 0;
}
EXPORT_SYMBOL_GPL(qcom_qseecom_listener_run);

#if IS_ENABLED(CONFIG_QCOM_QSEECOM_LISTENER_SSD)

/*
 * "ssd": a single block of a raw partition, used by secure applications for
 * their own storage.  On the vendor platform this is libssd.so.
 */
#define QSEECOM_SSD_LISTENER_ID	0x3000
#define QSEECOM_SSD_SBUF_LEN	0x5000

#define SSD_BLOCK_SIZE		0x2000
#define SSD_WRITE_OFFSET	8	/* request payload */
#define SSD_READ_OFFSET		12	/* response payload */

#define SSD_STATUS_OK		0
#define SSD_STATUS_ERROR	2

#define SSD_CMD_READ		0x202
#define SSD_CMD_WRITE		0x203

static char qseecom_ssd_path[96] = "/dev/disk/by-partlabel/ssd";
module_param_string(ssd_path, qseecom_ssd_path, sizeof(qseecom_ssd_path), 0444);
MODULE_PARM_DESC(ssd_path, "Block device backing the QSEE 'ssd' listener");

/*
 * Only the listener thread touches this, and only one listener of this type
 * exists, so no locking is needed.
 */
static struct file *ssd_file;

static int qseecom_ssd_handle(struct qcom_qseecom_listener *l, void *sbuf,
			      size_t sbuf_len)
{
	__le32 *req = sbuf;
	__le32 *rsp = sbuf;
	u32 cmd = le32_to_cpu(req[0]);
	loff_t pos = 0;
	ssize_t n;

	if (!ssd_file) {
		ssd_file = filp_open(qseecom_ssd_path, O_RDWR | O_LARGEFILE, 0);
		if (IS_ERR(ssd_file)) {
			int ret = PTR_ERR(ssd_file);

			pr_warn("cannot open %s: %d\n", qseecom_ssd_path, ret);
			ssd_file = NULL;
			return ret;
		}
	}

	switch (cmd) {
	case SSD_CMD_READ:
		n = kernel_read(ssd_file, sbuf + SSD_READ_OFFSET,
				SSD_BLOCK_SIZE, &pos);
		memset(sbuf, 0, SSD_READ_OFFSET);
		rsp[0] = cpu_to_le32(cmd);
		rsp[1] = cpu_to_le32(n == SSD_BLOCK_SIZE ? SSD_STATUS_OK :
							  SSD_STATUS_ERROR);
		rsp[2] = cpu_to_le32(n > 0 ? n : 0);
		return n == SSD_BLOCK_SIZE ? 0 : -EIO;

	case SSD_CMD_WRITE:
		n = kernel_write(ssd_file, sbuf + SSD_WRITE_OFFSET,
				 SSD_BLOCK_SIZE, &pos);
		memset(sbuf, 0, SSD_READ_OFFSET);
		rsp[0] = cpu_to_le32(cmd);
		rsp[1] = cpu_to_le32(n == SSD_BLOCK_SIZE ? SSD_STATUS_OK :
							  SSD_STATUS_ERROR);
		rsp[2] = 0;
		return n == SSD_BLOCK_SIZE ? 0 : -EIO;

	default:
		pr_warn("unknown command 0x%x\n", cmd);
		memset(sbuf, 0, SSD_READ_OFFSET);
		rsp[0] = cpu_to_le32(cmd);
		rsp[1] = cpu_to_le32(SSD_STATUS_ERROR);
		return -EINVAL;
	}
}

static const struct qcom_qseecom_listener_ops qseecom_ssd_ops = {
	.handle = qseecom_ssd_handle,
};

static const struct qcom_qseecom_listener_desc qseecom_ssd_desc = {
	.name = "ssd",
	.id = QSEECOM_SSD_LISTENER_ID,
	.sbuf_len = QSEECOM_SSD_SBUF_LEN,
	.ops = &qseecom_ssd_ops,
};

#endif /* CONFIG_QCOM_QSEECOM_LISTENER_SSD */

#if IS_ENABLED(CONFIG_QCOM_QSEECOM_LISTENER_RPMB)

/*
 * "rpmb": authenticated RPMB frames for secure applications.  Not implemented:
 * RPMB holds data owned by the boot chain and the TrustZone, writes are
 * authenticated and irreversible, and a wrong block can damage boot state
 * rather than merely fail.  The listener is registered so that the application
 * gets a clean refusal instead of hanging, and no I/O is performed.
 */
#define QSEECOM_RPMB_LISTENER_ID	0x2000
#define QSEECOM_RPMB_SBUF_LEN		0x6400

static int qseecom_rpmb_handle(struct qcom_qseecom_listener *l, void *sbuf,
			       size_t sbuf_len)
{
	pr_warn_once("RPMB access not implemented, request refused\n");
	return -EOPNOTSUPP;
}

static const struct qcom_qseecom_listener_ops qseecom_rpmb_ops = {
	.handle = qseecom_rpmb_handle,
};

static const struct qcom_qseecom_listener_desc qseecom_rpmb_desc = {
	.name = "rpmb",
	.id = QSEECOM_RPMB_LISTENER_ID,
	.sbuf_len = QSEECOM_RPMB_SBUF_LEN,
	.ops = &qseecom_rpmb_ops,
};

#endif /* CONFIG_QCOM_QSEECOM_LISTENER_RPMB */

#if IS_ENABLED(CONFIG_QCOM_QSEECOM_LISTENER_SFS)

/*
 * "sfs": a POSIX file API for secure applications, rooted in a directory
 * controlled by the non-secure world.  Not implemented; the request format is
 * the libdrmfs.so opcode set and the kernel is the wrong place for it, so this
 * belongs to a userspace service.
 */
#define QSEECOM_SFS_LISTENER_ID		0x000a
#define QSEECOM_SFS_SBUF_LEN		0x5000

static int qseecom_sfs_handle(struct qcom_qseecom_listener *l, void *sbuf,
			      size_t sbuf_len)
{
	pr_warn_once("secure file system requests are not supported\n");
	return -EOPNOTSUPP;
}

static const struct qcom_qseecom_listener_ops qseecom_sfs_ops = {
	.handle = qseecom_sfs_handle,
};

static const struct qcom_qseecom_listener_desc qseecom_sfs_desc = {
	.name = "sfs",
	.id = QSEECOM_SFS_LISTENER_ID,
	.sbuf_len = QSEECOM_SFS_SBUF_LEN,
	.ops = &qseecom_sfs_ops,
};

#endif /* CONFIG_QCOM_QSEECOM_LISTENER_SFS */

#if IS_ENABLED(CONFIG_QCOM_QSEECOM_LISTENER_PRNG)

/*
 * "prng": random bytes for secure applications, which use it for key material.
 * The TrustZone reaches it through qsee_open(0x11) and qsee_prng_getdata().
 */
#define QSEECOM_PRNG_LISTENER_ID	0x11
#define QSEECOM_PRNG_SBUF_LEN		0x5000

/*
 * Request:  { u32 cmd; u32 len; ... }
 * Response: random bytes, with a zero status word at the end of the requested
 *           range.
 */
static int qseecom_prng_handle(struct qcom_qseecom_listener *l, void *sbuf,
			       size_t sbuf_len)
{
	const __le32 *req = sbuf;
	u32 len = le32_to_cpu(req[1]);
	size_t n;

	if (!len || len > sbuf_len)
		len = sbuf_len;

	n = min_t(size_t, len, sbuf_len);
	get_random_bytes(sbuf, n);

	if (n >= sizeof(u32))
		put_unaligned_le32(0, sbuf + n - sizeof(u32));

	return 0;
}

static const struct qcom_qseecom_listener_ops qseecom_prng_ops = {
	.handle = qseecom_prng_handle,
};

static const struct qcom_qseecom_listener_desc qseecom_prng_desc = {
	.name = "prng",
	.id = QSEECOM_PRNG_LISTENER_ID,
	.sbuf_len = QSEECOM_PRNG_SBUF_LEN,
	.ops = &qseecom_prng_ops,
};

#endif /* CONFIG_QCOM_QSEECOM_LISTENER_PRNG */

#if IS_ENABLED(CONFIG_QCOM_QSEECOM_LISTENER_TIME)

/*
 * "time": wall-clock time.  Secure applications need it to stamp keys with
 * KM_TAG_CREATION_DATETIME.  On the vendor platform this is libdrmtime.so.
 */
#define QSEECOM_TIME_LISTENER_ID	0x0b
#define QSEECOM_TIME_SBUF_LEN		0x5000

/*
 * A request is a bare command word; the response is
 *
 *	{ u32 unused; u32 seconds; u32 milliseconds; u32 status; }
 *
 * which is what cmnlib64's time_getutcsec() consumes: it copies the
 * seconds/milliseconds pair into the caller's TEE_Time and uses the trailing
 * status word as its return value.
 */
#define QSEECOM_TIME_CMD_GET_UTC	0x302

static int qseecom_time_handle(struct qcom_qseecom_listener *l, void *sbuf,
			       size_t sbuf_len)
{
	__le32 *req = sbuf;
	__le32 *rsp = sbuf;
	struct timespec64 ts;
	u32 cmd = le32_to_cpu(req[0]);

	if (cmd != QSEECOM_TIME_CMD_GET_UTC) {
		pr_warn("unknown command 0x%x\n", cmd);
		return -EINVAL;
	}

	ktime_get_real_ts64(&ts);

	rsp[0] = 0;
	rsp[1] = cpu_to_le32((u32)ts.tv_sec);
	rsp[2] = cpu_to_le32((u32)div_u64(ts.tv_nsec, NSEC_PER_MSEC));
	rsp[3] = 0;

	return 0;
}

static const struct qcom_qseecom_listener_ops qseecom_time_ops = {
	.handle = qseecom_time_handle,
};

static const struct qcom_qseecom_listener_desc qseecom_time_desc = {
	.name = "time",
	.id = QSEECOM_TIME_LISTENER_ID,
	.sbuf_len = QSEECOM_TIME_SBUF_LEN,
	.ops = &qseecom_time_ops,
};

#endif /* CONFIG_QCOM_QSEECOM_LISTENER_TIME */

static const struct qcom_qseecom_listener_desc *const qseecom_listener_descs[] = {
#if IS_ENABLED(CONFIG_QCOM_QSEECOM_LISTENER_SSD)
	&qseecom_ssd_desc,
#endif
#if IS_ENABLED(CONFIG_QCOM_QSEECOM_LISTENER_RPMB)
	&qseecom_rpmb_desc,
#endif
#if IS_ENABLED(CONFIG_QCOM_QSEECOM_LISTENER_SFS)
	&qseecom_sfs_desc,
#endif
#if IS_ENABLED(CONFIG_QCOM_QSEECOM_LISTENER_PRNG)
	&qseecom_prng_desc,
#endif
#if IS_ENABLED(CONFIG_QCOM_QSEECOM_LISTENER_TIME)
	&qseecom_time_desc,
#endif
};

static int __init qseecom_listeners_init(void)
{
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(qseecom_listener_descs); i++) {
		ret = qcom_qseecom_listener_add(qseecom_listener_descs[i]);
		if (ret)
			return ret;
	}

	return 0;
}
subsys_initcall(qseecom_listeners_init);

MODULE_DESCRIPTION("QSEECOM listener framework and services");
MODULE_LICENSE("GPL");
