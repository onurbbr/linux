/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Listener service framework for QSEECOM based TEEs.
 *
 * A QSEE application can ask the non-secure world to perform work for it while
 * it runs.  Such a request is delivered through a listener: a shared buffer
 * identified by a listener ID, which the application fills with a request and
 * the non-secure side answers in place.
 *
 * This framework owns the listener registration, the shared buffer and the
 * thread servicing it.  It knows nothing about any particular service; a
 * service only provides an ID, a buffer size and a handler.
 */

#ifndef __QCOM_QSEECOM_LISTENER_H
#define __QCOM_QSEECOM_LISTENER_H

#include <linux/types.h>

struct qcom_qseecom_listener;

/**
 * struct qcom_qseecom_listener_ops - Service operations.
 * @handle: Service one request. The request is in @sbuf, and the response
 *          must be written to @sbuf as well. Return 0 on success.
 */
struct qcom_qseecom_listener_ops {
	int (*handle)(struct qcom_qseecom_listener *l, void *sbuf,
		      size_t sbuf_len);
};

/**
 * struct qcom_qseecom_listener_desc - Service description.
 * @name:     Service name, used for diagnostics.
 * @id:       Listener ID as used by QSEE OS.
 * @sbuf_len: Size of the shared buffer backing the listener.
 * @ops:      Service operations.
 * @priv:     Service private data.
 */
struct qcom_qseecom_listener_desc {
	const char *name;
	u32 id;
	size_t sbuf_len;
	const struct qcom_qseecom_listener_ops *ops;
	void *priv;
};

int qcom_qseecom_listener_add(const struct qcom_qseecom_listener_desc *desc);
void qcom_qseecom_listener_del(u32 id);
int qcom_qseecom_listener_start_all(void);
int qcom_qseecom_listener_run(u32 id, u32 *status);

#endif /* __QCOM_QSEECOM_LISTENER_H */
