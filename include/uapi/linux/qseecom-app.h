/* SPDX-License-Identifier: GPL-2.0-only WITH Linux-syscall-note */
#ifndef _UAPI_LINUX_QSEECOM_APP_H
#define _UAPI_LINUX_QSEECOM_APP_H

#include <linux/ioctl.h>
#include <linux/types.h>

/**
 * struct qseecom_app_io - Exchange one request/response pair with an app.
 * @req_ptr: User pointer to the request bytes.
 * @rsp_ptr: User pointer to the response buffer.
 * @req_len: Request length.
 * @rsp_len: Response buffer capacity.
 *
 * The request is placed at the start of the application's shared buffer and
 * the response starts on the next page boundary after it; their total must
 * fit within the shared buffer.
 */
struct qseecom_app_io {
	__u64 req_ptr;
	__u64 rsp_ptr;
	__u32 req_len;
	__u32 rsp_len;
};

#define QSEECOM_APP_IOC_SEND	_IOWR('q', 0x20, struct qseecom_app_io)

#endif /* _UAPI_LINUX_QSEECOM_APP_H */
