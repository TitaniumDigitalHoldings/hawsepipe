/* SPDX-License-Identifier: Apache-2.0 */
/*
 * So that a program written for Linux, which says #include <linux/vm_sockets.h>,
 * compiles unchanged on QNX OS 8.0: add -Iinclude/compat and link with libvsock.
 */
#ifndef VSOCK_COMPAT_LINUX_VM_SOCKETS_H
#define VSOCK_COMPAT_LINUX_VM_SOCKETS_H
#include <vsock/vm_sockets.h>
#endif
