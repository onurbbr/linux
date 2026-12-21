/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Manager for the Qualcomm SEE "keymaster64" application.
 *
 * Consumers obtain a reference from the manager and exchange request/response
 * buffers through it; the manager services the listener callbacks the
 * application issues on the way.  It knows nothing about the payload format,
 * which is application and vendor specific, and owns no buffers: those must be
 * TZ memory allocated by the consumer.
 */

#ifndef __QCOM_QSEECOM_KEYMASTER64_H
#define __QCOM_QSEECOM_KEYMASTER64_H

#include <linux/err.h>
#include <linux/types.h>

struct qcom_qseecom_keymaster64;

struct qcom_qseecom_keymaster64 *qcom_qseecom_keymaster64_get(void);
void qcom_qseecom_keymaster64_put(struct qcom_qseecom_keymaster64 *km);

int qcom_qseecom_keymaster64_send(struct qcom_qseecom_keymaster64 *km,
				  void *req, size_t req_len, void *rsp,
				  size_t rsp_len);

#endif /* __QCOM_QSEECOM_KEYMASTER64_H */
